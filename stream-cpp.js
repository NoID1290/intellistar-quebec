'use strict';

const path = require('node:path');
const os = require('node:os');
const fs = require('node:fs');
const http = require('node:http');
const { spawn, spawnSync } = require('node:child_process');
const { randomUUID } = require('node:crypto');
const { hlsOptions, hlsReady } = require('./stream-hls');
const { resolveDesktopEnvironment, probeApp, stopChild } = require('./stream-obs');
const { getEncodingPreset } = require('./encoding-presets');
const { getResolvedStreamKey, YOUTUBE_DEFAULT_SERVER } = require('./obs-hls-profile');
const { createStandbyServer } = require('./standby-server');

function resolveCppDesktopEnv(env = process.env) {
  const result = { ...env };
  const uid = process.getuid ? process.getuid() : 1000;
  result.XDG_RUNTIME_DIR = result.XDG_RUNTIME_DIR || `/run/user/${uid}`;

  try {
    const resolved = resolveDesktopEnvironment(result);
    Object.assign(result, resolved);
  } catch {
    // Fallback auto-detection for SteamOS Wayland / X11 when running headless or over SSH
    if (!result.WAYLAND_DISPLAY && !result.DISPLAY) {
      try {
        const entries = fs.readdirSync(result.XDG_RUNTIME_DIR);
        const waylandSock = entries.find(e => e.startsWith('wayland-') && !e.endsWith('.lock'));
        if (waylandSock) {
          result.WAYLAND_DISPLAY = waylandSock;
        } else if (fs.existsSync('/tmp/.X11-unix/X0')) {
          result.DISPLAY = ':0';
        }
      } catch {}
    }
  }

  if (result.WAYLAND_DISPLAY && !result.SDL_VIDEODRIVER) {
    result.SDL_VIDEODRIVER = 'wayland';
  }
  return result;
}

function cppOptions(env = process.env, appDir = __dirname) {
  const output = env.CPP_OUTPUT || env.OBS_OUTPUT || 'ndi';
  if (!['ndi', 'hls', 'youtube', 'dual'].includes(output)) {
    throw new Error('Broadcast output must be ndi, hls, youtube, or dual.');
  }
  const port = Number(env.PORT || 7070);
  if (!Number.isInteger(port) || port < 1 || port > 65535) {
    throw new Error('PORT must be between 1 and 65535.');
  }
  const audioPort = Number(env.CPP_AUDIO_PORT || env.NDI_AUDIO_PORT || 18890);
  const runtimeDir = env.XDG_RUNTIME_DIR || `/run/user/${process.getuid ? process.getuid() : 1000}`;
  const encoding = getEncodingPreset(appDir, env);
  const gpuBackend = (env.CPP_GPU_BACKEND || encoding.gpuBackend || 'opengl').toLowerCase() === 'vulkan' ? 'vulkan' : 'opengl';

  return {
    engine: 'cpp',
    output,
    port,
    audioPort,
    gpuBackend,
    ndiName: env.STREAM_NDI_NAME || 'IntelliSTAR',
    vaapiDevice: env.STREAM_VAAPI_DEVICE || '/dev/dri/renderD128',
    ffmpegPath: env.STREAM_FFMPEG_PATH || 'ffmpeg',
    binPath: path.join(appDir, 'native', 'build', 'intellistar-gl'),
    ndiBridgePath: path.join(appDir, 'bin', 'ndi-bridge'),
    appDir,
    encoding,
    url: `http://127.0.0.1:${port}/`,
    socketPath: path.join(runtimeDir, 'intellistar-cpp', 'control.sock'),
  };
}

function checkPreflight(options, env = process.env) {
  const issues = [];
  if (!fs.existsSync(options.binPath)) {
    issues.push(`Native C++ binary missing: ${options.binPath} (run npm run build:cpp)`);
  } else {
    try {
      fs.accessSync(options.binPath, fs.constants.X_OK);
    } catch {
      issues.push(`Native C++ binary is not executable: ${options.binPath}`);
    }
  }

  if (options.output === 'ndi') {
    if (!fs.existsSync(options.ndiBridgePath)) {
      issues.push(`NDI bridge missing: ${options.ndiBridgePath} (run bash scripts/setup-ndi.sh)`);
    }
  } else {
    const ffCheck = spawnSync(options.ffmpegPath, ['-version'], { encoding: 'utf8' });
    if (ffCheck.status !== 0) {
      issues.push(`FFmpeg unavailable (${options.ffmpegPath}).`);
    }
    if (!fs.existsSync(options.vaapiDevice)) {
      issues.push(`VAAPI render device missing: ${options.vaapiDevice}`);
    }
    if (options.output === 'youtube' || options.output === 'dual') {
      const key = getResolvedStreamKey(env);
      if (!key) {
        issues.push('YouTube stream key is not configured.');
      }
    }
  }

  const desktop = resolveCppDesktopEnv(env);
  if (!desktop.WAYLAND_DISPLAY && !desktop.DISPLAY) {
    issues.push('No Wayland or X11 display session detected for hardware OpenGL rendering.');
  }

  if (issues.length > 0) {
    throw new Error(issues.join(' | '));
  }

  return {
    ok: true,
    engine: 'cpp',
    output: options.output,
    binary: options.binPath,
    resolution: `${options.encoding.width}x${options.encoding.height}@${options.encoding.fps}fps`,
    bitrate: options.encoding.bitrate,
    display: desktop.WAYLAND_DISPLAY || desktop.DISPLAY,
    vaapiDevice: options.vaapiDevice,
  };
}

function fetchForecastState(port) {
  return new Promise((resolve) => {
    const req = http.get(`http://127.0.0.1:${port}/api/forecast`, { timeout: 1000 }, (res) => {
      let body = '';
      res.on('data', chunk => { body += chunk; });
      res.on('end', () => {
        try { resolve(JSON.parse(body)); } catch { resolve(null); }
      });
    });
    req.on('error', () => resolve(null));
    req.on('timeout', () => { req.destroy(); resolve(null); });
  });
}

function buildFfmpegArgs(options, hls, session, youtubeRtmpUrl) {
  const { width, height, fps, bitrateKbps, bitrate } = options.encoding;
  const gop = String(fps * 2);
  const bufsize = `${bitrateKbps * 2}k`;
  const audioInput = `udp://127.0.0.1:${options.audioPort}?fifo_size=1048576&overrun_nonfatal=1`;

  const common = [
    '-hide_banner', '-loglevel', 'warning', '-nostdin', '-y',
    '-thread_queue_size', '64',
    '-f', 'rawvideo', '-pixel_format', 'rgba',
    '-video_size', `${width}x${height}`, '-framerate', String(fps),
    '-i', 'pipe:0',
    '-thread_queue_size', '256',
    '-f', 's16le', '-ar', '48000', '-ac', '2',
    '-i', audioInput,
    '-vaapi_device', options.vaapiDevice,
    '-vf', 'format=nv12,hwupload',
    '-map', '0:v:0', '-map', '1:a:0',
    '-c:v', 'h264_vaapi',
    '-b:v', bitrate, '-maxrate', bitrate, '-bufsize', bufsize,
    '-g', gop,
    '-c:a', 'aac', '-b:a', '192k', '-ar', '48000', '-ac', '2',
  ];

  const hlsFlags = 'delete_segments+temp_file+independent_segments';
  const hlsSegmentPattern = path.join(hls.directory, `obs-${session}-%06d.ts`);
  const hlsPlaylist = path.join(hls.directory, hls.playlistName);

  if (options.output === 'hls') {
    return [
      ...common,
      '-f', 'hls',
      '-hls_time', String(hls.segmentTime),
      '-hls_list_size', String(hls.listSize),
      '-hls_flags', hlsFlags,
      '-hls_segment_filename', hlsSegmentPattern,
      hlsPlaylist,
    ];
  }

  if (options.output === 'youtube') {
    return [
      ...common,
      '-f', 'flv',
      '-flvflags', 'no_duration_filesize',
      youtubeRtmpUrl,
    ];
  }

  // Dual: single VAAPI encode pass -> simultaneous HLS + YouTube RTMP
  const teeOutput =
    `[f=hls:hls_time=${hls.segmentTime}:hls_list_size=${hls.listSize}:hls_flags=${hlsFlags}:hls_segment_filename=${hlsSegmentPattern}]${hlsPlaylist}` +
    `|[f=flv:onfail=ignore:flvflags=no_duration_filesize]${youtubeRtmpUrl}`;

  return [
    ...common,
    '-flags', '+global_header',
    '-f', 'tee',
    teeOutput,
  ];
}

function cleanOldHlsFiles(directory, playlistName) {
  try {
    if (!fs.existsSync(directory)) return;
    for (const entry of fs.readdirSync(directory)) {
      if (entry === playlistName || /^obs-[a-zA-Z0-9-]+-\d+\.ts$/.test(entry) || /^index\d+\.ts$/.test(entry)) {
        try { fs.unlinkSync(path.join(directory, entry)); } catch {}
      }
    }
  } catch {}
}

function createCppBackend(options, dependencies = {}) {
  const env = resolveCppDesktopEnv(dependencies.env || process.env);
  const log = dependencies.log || (() => {});
  const onExit = dependencies.onExit || (() => {});
  const noApp = env.CPP_NO_APP === '1' || env.CPP_NO_APP === 'true' || env.OBS_NO_APP === '1' || env.OBS_NO_APP === 'true';

  const hls = ['hls', 'dual'].includes(options.output) ? hlsOptions(env) : null;
  const session = randomUUID().replace(/-/g, '').slice(0, 12);
  const streamKey = ['youtube', 'dual'].includes(options.output) ? getResolvedStreamKey(env) : null;
  const youtubeServer = env.YOUTUBE_RTMP_URL || YOUTUBE_DEFAULT_SERVER;
  const youtubeRtmpUrl = streamKey ? `${youtubeServer.replace(/\/+$/, '')}/${streamKey}` : null;

  let phase = 'starting';
  let error = null;
  let glChild = null;
  let sinkChild = null;
  let appChild = null;
  let standbyServer = null;
  let appHealthTimer = null;
  let appOwned = false;
  let appHealthy = false;
  let stopping = false;
  let startedAt = null;

  function status() {
    const alive = Boolean(
      glChild && glChild.exitCode === null && !glChild.signalCode &&
      sinkChild && sinkChild.exitCode === null && !sinkChild.signalCode
    );
    return {
      engine: 'cpp',
      renderer: options.gpuBackend === 'vulkan'
        ? 'intellistar-gl (C++ Vulkan/RADV)'
        : 'intellistar-gl (C++ OpenGL/RadeonSI)',
      gpuBackend: options.gpuBackend || 'opengl',
      phase,
      error,
      output: options.output,
      url: options.url,
      encoding: options.encoding,
      startedAt,
      processAlive: alive,
      glPid: glChild?.pid || null,
      sinkPid: sinkChild?.pid || null,
      ndi: options.output === 'ndi' ? { name: options.ndiName, audioPort: options.audioPort } : null,
      hls: hls ? {
        url: `http://127.0.0.1:${options.port}/stream/${hls.playlistName}`,
        directory: hls.directory,
        playlistName: hls.playlistName,
      } : null,
      youtube: youtubeRtmpUrl ? { destination: youtubeServer } : null,
      app: {
        owned: appOwned,
        health: appHealthy ? 'ready' : (standbyServer?.isListening() ? 'standby' : 'unavailable'),
        standby: Boolean(standbyServer?.isListening()),
        port: options.port,
      },
    };
  }

  async function ensureStandbyActive() {
    if (!standbyServer) {
      standbyServer = createStandbyServer({ port: options.port, hlsDirectory: hls?.directory }, { log });
    }
    if (!standbyServer.isListening()) {
      try {
        await standbyServer.start();
      } catch (e) {
        if (e.code !== 'EADDRINUSE') {
          log(`Standby server warning: ${e.message}`);
        }
      }
    }
  }

  function startAppWatchdog() {
    if (appHealthTimer) return;
    appHealthTimer = setInterval(async () => {
      if (stopping) return;
      try {
        const alive = await probeApp(options.port);
        appHealthy = alive;
        if (!alive) {
          await ensureStandbyActive();
        } else if (standbyServer?.isListening()) {
          await standbyServer.stop();
        }
      } catch {}
    }, 1500);
    appHealthTimer.unref?.();
  }

  function attachLogs(child, prefix) {
    if (!child?.stderr) return;
    let buf = '';
    child.stderr.on('data', chunk => {
      buf += chunk.toString('utf8');
      const lines = buf.split(/\r?\n/);
      buf = lines.pop() || '';
      for (const line of lines) {
        if (line.trim()) log(`[${prefix}] ${line}`);
      }
    });
    child.stderr.on('end', () => {
      if (buf.trim()) log(`[${prefix}] ${buf.trim()}`);
    });
  }

  async function waitForApp(timeoutMs = 10000) {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      if (await probeApp(options.port)) return true;
      await new Promise(r => setTimeout(r, 200));
    }
    return false;
  }

  async function start() {
    checkPreflight(options, env);
    log(`Starting Native C++ OpenGL broadcast (${options.output.toUpperCase()} | ${options.encoding.width}x${options.encoding.height}@${options.encoding.fps}fps | ${options.encoding.bitrate})...`);

    // 1. Check or start app/standby server on port 7070
    appHealthy = await probeApp(options.port);
    if (!appHealthy) {
      if (noApp) {
        await ensureStandbyActive();
        log(`Core app server offline — Standby HTTP server active on port ${options.port}.`);
      } else {
        log(`Starting IntelliSTAR Core API server on port ${options.port}...`);
        appChild = spawn(process.execPath, [path.join(options.appDir, 'app.js')], {
          cwd: options.appDir,
          env: { ...env, PORT: String(options.port), INTELLISTAR_IPTV_RUNNER: '1' },
          stdio: ['ignore', 'ignore', 'pipe'],
        });
        attachLogs(appChild, 'app.js');
        appOwned = true;
        appHealthy = await waitForApp(10000);
        if (!appHealthy) {
          await ensureStandbyActive();
        }
      }
    } else {
      log(`Connected to running IntelliSTAR Core API server on port ${options.port}.`);
    }

    let forecastAlreadyRunning = false;
    if (appHealthy) {
      const fc = await fetchForecastState(options.port);
      forecastAlreadyRunning = fc?.state === 'running';
    }

    // 2. Prepare HLS directory if needed
    if (hls) {
      fs.mkdirSync(hls.directory, { recursive: true });
      cleanOldHlsFiles(hls.directory, hls.playlistName);
    }

    // 3. Spawn Native C++ OpenGL renderer (intellistar-gl) and attach its stdout
    //    directly to sinkChild's stdin via OS kernel pipe (zero Node.js userspace copying!).
    const gpuBackend = (env.CPP_GPU_BACKEND || options.gpuBackend || options.encoding.gpuBackend || 'opengl').toLowerCase() === 'vulkan' ? 'vulkan' : 'opengl';
    const glEnv = { ...env };
    if (gpuBackend === 'vulkan') {
      glEnv.MESA_LOADER_DRIVER_OVERRIDE = 'zink';
    } else {
      delete glEnv.MESA_LOADER_DRIVER_OVERRIDE;
    }

    const glArgs = [
      '--app-dir', options.appDir,
      '--api-url', `http://127.0.0.1:${options.port}`,
      '--width', String(options.encoding.width),
      '--height', String(options.encoding.height),
      '--fps', String(options.encoding.fps),
      '--backend', gpuBackend,
      options.output === 'ndi' ? '--pipe-raw-uyvy' : '--pipe-raw-rgba',
      '--audio-udp-port', String(options.audioPort),
    ];
    if (!forecastAlreadyRunning) {
      glArgs.push('--iptv');
    }

    log(`Spawning native C++ renderer: intellistar-gl (${options.encoding.width}x${options.encoding.height}@${options.encoding.fps}fps | ${gpuBackend === 'vulkan' ? 'Vulkan RADV' : 'OpenGL RadeonSI'})...`);
    glChild = spawn(options.binPath, glArgs, {
      cwd: options.appDir,
      env: glEnv,
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    attachLogs(glChild, 'intellistar-gl');

    // 4. Spawn sink process immediately inheriting glChild.stdout as FD 0 (zero-copy OS pipe)
    if (options.output === 'ndi') {
      const ndiArgs = [
        '--name', options.ndiName,
        '--width', String(options.encoding.width),
        '--height', String(options.encoding.height),
        '--fps', String(options.encoding.fps),
        '--pixfmt', 'uyvy422',
        '--audio-port', String(options.audioPort),
      ];
      log(`Spawning NDI bridge "${options.ndiName}" (UDP audio :${options.audioPort}, direct kernel pipe)...`);
      sinkChild = spawn(options.ndiBridgePath, ndiArgs, {
        cwd: options.appDir,
        env,
        stdio: [glChild.stdout, 'ignore', 'pipe'],
      });
      attachLogs(sinkChild, 'ndi-bridge');
    } else {
      const ffArgs = buildFfmpegArgs(options, hls, session, youtubeRtmpUrl);
      log(`Spawning FFmpeg VAAPI encoder (${options.output.toUpperCase()} | ${options.vaapiDevice}, direct kernel pipe)...`);
      sinkChild = spawn(options.ffmpegPath, ffArgs, {
        cwd: options.appDir,
        env,
        stdio: [glChild.stdout, 'ignore', 'pipe'],
      });
      attachLogs(sinkChild, 'ffmpeg');
    }

    glChild.stdout.on('error', () => {});

    const handleUnexpectedExit = (name, code, signal) => {
      if (stopping) return;
      error = `${name} exited unexpectedly (${signal || `code ${code}`}).`;
      log(`ERROR: ${error}`);
      void stop();
    };

    glChild.once('exit', (code, signal) => handleUnexpectedExit('intellistar-gl', code, signal));
    sinkChild.once('exit', (code, signal) => handleUnexpectedExit(options.output === 'ndi' ? 'ndi-bridge' : 'ffmpeg', code, signal));

    // 5. Wait for broadcast readiness
    if (hls) {
      const deadline = Date.now() + 25000;
      let ready = false;
      while (Date.now() < deadline) {
        if (stopping || error) break;
        if (glChild.exitCode !== null || sinkChild.exitCode !== null) break;
        if (hlsReady(hls, session)) {
          ready = true;
          break;
        }
        await new Promise(r => setTimeout(r, 250));
      }
      if (stopping || error) {
        throw new Error(error || 'C++ broadcast exited during startup.');
      }
      if (!ready) {
        log('HLS segments still warming up — pipeline active.');
      }
    } else {
      // Wait 1.5s to confirm stable NDI / YouTube startup
      const deadline = Date.now() + 1500;
      while (Date.now() < deadline) {
        if (stopping || error) break;
        if (glChild.exitCode !== null || sinkChild.exitCode !== null) break;
        await new Promise(r => setTimeout(r, 150));
      }
      if (stopping || error || glChild.exitCode !== null || sinkChild.exitCode !== null) {
        throw new Error(error || 'C++ broadcast failed during startup.');
      }
    }

    phase = 'running';
    startedAt = new Date().toISOString();
    startAppWatchdog();

    if (options.output === 'ndi') {
      log(`Native C++ NDI broadcast LIVE: "${options.ndiName}" (${options.encoding.width}x${options.encoding.height}@${options.encoding.fps}fps)`);
    } else if (options.output === 'hls') {
      log(`Native C++ HLS broadcast LIVE: http://127.0.0.1:${options.port}/stream/${hls.playlistName}`);
    } else if (options.output === 'youtube') {
      log(`Native C++ YouTube RTMP broadcast LIVE: ${youtubeServer}`);
    } else if (options.output === 'dual') {
      log(`Native C++ Dual broadcast LIVE: YouTube RTMP + http://127.0.0.1:${options.port}/stream/${hls.playlistName}`);
    }
  }

  async function stop() {
    if (stopping) return;
    stopping = true;
    phase = 'stopping';

    if (appHealthTimer) {
      clearInterval(appHealthTimer);
      appHealthTimer = null;
    }

    try { glChild?.stdout?.unpipe?.(sinkChild?.stdin); } catch {}
    try { sinkChild?.stdin?.end?.(); } catch {}

    await Promise.all([
      stopChild(glChild, { timeout: 4000 }),
      stopChild(sinkChild, { timeout: 4000 }),
    ]);

    if (appOwned && appChild) {
      await stopChild(appChild, { timeout: 4000 });
      appChild = null;
      appOwned = false;
    }

    if (standbyServer) {
      try { await standbyServer.stop(); } catch {}
      standbyServer = null;
    }

    if (hls) {
      cleanOldHlsFiles(hls.directory, hls.playlistName);
    }

    phase = 'stopped';
    log('Native C++ broadcast stopped cleanly.');
    onExit();
  }

  return { start, stop, status };
}

module.exports = {
  cppOptions,
  resolveCppDesktopEnv,
  checkPreflight,
  buildFfmpegArgs,
  createCppBackend,
};
