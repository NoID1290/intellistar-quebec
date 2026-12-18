#!/usr/bin/env node
'use strict';

const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const http = require('node:http');
const { spawn, execSync } = require('node:child_process');
const express = require('express');
const compression = require('compression');

const { probeApp } = require('./stream-obs');
const { cppOptions, resolveCppDesktopEnv } = require('./stream-cpp');
const { controlRequest } = require('./obs-control');
const { startBackground, logPath, tailLog, getEncodingPreset, setEncodingPreset, formatEncodingText } = require('./launcher');
const { getSystemStats } = require('./system-stats');
const { sleepMonitors, wakeMonitors, getDisplayStatus } = require('./display-control');
const logger = require('./console-view');
const { installSecurityHardening } = require('./security-guard');

const app = express();
const port = parseInt(process.env.LAUNCHER_PORT || '7080', 10);
const obsPort = parseInt(process.env.PORT || '7070', 10);

installSecurityHardening(app);
app.use(compression());
app.use((req, res, next) => {
  res.setHeader('Access-Control-Allow-Origin', '*');
  res.setHeader('Access-Control-Allow-Methods', 'GET, POST, OPTIONS');
  res.setHeader('Access-Control-Allow-Headers', 'Content-Type');
  if (req.method === 'OPTIONS') return res.sendStatus(204);
  next();
});
app.use(express.json({ limit: '1mb' }));
app.use(express.urlencoded({ extended: true, limit: '1mb' }));

// Helper: fetch JSON from local server
function fetchLocal(urlPath) {
  return new Promise((resolve) => {
    const req = http.get(`http://127.0.0.1:${obsPort}${urlPath}`, { timeout: 1500 }, (res) => {
      let data = '';
      res.on('data', chunk => { data += chunk; });
      res.on('end', () => {
        try { resolve(JSON.parse(data)); }
        catch { resolve(null); }
      });
    });
    req.on('error', () => resolve(null));
    req.on('timeout', () => { req.destroy(); resolve(null); });
  });
}

// Helper: run a node CLI script in app directory
function runNodeScript(scriptArgs, env = process.env) {
  return new Promise((resolve, reject) => {
    const child = spawn(process.execPath, scriptArgs, { cwd: __dirname, env, stdio: 'pipe' });
    let stdout = '';
    let stderr = '';
    child.stdout.on('data', d => { stdout += d; });
    child.stderr.on('data', d => { stderr += d; });
    child.once('error', reject);
    child.once('exit', (code, signal) => {
      if (code === 0) resolve({ stdout, stderr });
      else reject(new Error(stderr.trim() || stdout.trim() || `Script exited with code ${code || signal}`));
    });
  });
}

// Helper: get IPv4 LAN addresses
function getLanIps() {
  const ips = [];
  try {
    const nets = os.networkInterfaces();
    for (const name of Object.keys(nets)) {
      for (const net of nets[name]) {
        if (net.family === 'IPv4' && !net.internal) {
          ips.push(net.address);
        }
      }
    }
  } catch (e) {}
  return ips;
}

// Helper: find PIDs for running app.js on targetPort
function findAppPids(targetPort = obsPort) {
  try {
    let pids = [];
    try {
      const portOut = execSync(`lsof -ti :${targetPort} 2>/dev/null || true`, { encoding: 'utf8' }).trim();
      if (portOut) {
        pids = portOut.split(/\s+/).map(s => parseInt(s.trim(), 10)).filter(p => !isNaN(p) && p !== process.pid);
      }
    } catch {}

    if (pids.length > 0) {
      const filtered = pids.filter(pid => {
        try {
          const cmd = fs.readFileSync(`/proc/${pid}/cmdline`, 'utf8');
          return cmd.includes('app.js') && !cmd.includes('start-obs') && !cmd.includes('stream-obs') && !cmd.includes('launcher');
        } catch { return false; }
      });
      if (filtered.length > 0) return filtered;
    }

    const stdout = execSync("pgrep -f 'app\\.js' || true", { encoding: 'utf8' }).trim();
    if (!stdout) return [];
    return stdout.split('\n').map(s => parseInt(s.trim(), 10)).filter(pid => {
      if (isNaN(pid) || pid === process.pid) return false;
      try {
        const cmd = fs.readFileSync(`/proc/${pid}/cmdline`, 'utf8');
        if (!cmd.includes('app.js') || cmd.includes('start-obs') || cmd.includes('stream-obs') || cmd.includes('launcher')) {
          return false;
        }
        const environ = fs.readFileSync(`/proc/${pid}/environ`, 'utf8');
        if (environ.includes(`PORT=${targetPort}`)) return true;
        // If targetPort is 7070 (default), allow processes that don't have PORT set in environ
        if (Number(targetPort) === 7070 && !environ.includes('PORT=')) return true;
        return false;
      } catch {
        return false;
      }
    });
  } catch (e) {
    return [];
  }
}

// Helper: start app.js
async function startAppProcess(targetPort = obsPort) {
  let isAlive = false;
  try { isAlive = await probeApp(targetPort); } catch (e) {}
  if (isAlive) return { success: true, message: 'IntelliSTAR app server is already running.' };

  // Yield standby server if present
  try {
    const probe = await fetch(`http://127.0.0.1:${targetPort}/api/health`, { signal: AbortSignal.timeout(400) });
    if (probe.ok) {
      const data = await probe.json();
      if (data && data.standby) {
        await fetch(`http://127.0.0.1:${targetPort}/api/standby/yield`, { signal: AbortSignal.timeout(800) });
        await new Promise(r => setTimeout(r, 200));
      }
    }
  } catch (e) {}

  const child = spawn(process.execPath, [path.join(__dirname, 'app.js')], {
    cwd: __dirname,
    env: { ...process.env, PORT: String(targetPort), INTELLISTAR_IPTV_RUNNER: '1' },
    detached: true,
    stdio: 'ignore',
  });
  child.unref();

  const deadline = Date.now() + 8000;
  while (Date.now() < deadline) {
    try {
      if (await probeApp(targetPort)) {
        return { success: true, message: 'IntelliSTAR app server started successfully.' };
      }
    } catch (e) {}
    await new Promise(r => setTimeout(r, 200));
  }
  return { success: true, message: 'IntelliSTAR app server launch initiated.' };
}

// Helper: stop app.js process without touching OBS
async function stopAppProcess(targetPort = obsPort) {
  // 1. First trigger forecast stop to silence audio/presentation
  try {
    await fetch(`http://127.0.0.1:${targetPort}/api/forecast/stop`, { method: 'POST', signal: AbortSignal.timeout(400) });
  } catch (e) {}

  // 2. Try graceful HTTP shutdown request to app.js
  try {
    const probe = await fetch(`http://127.0.0.1:${targetPort}/api/health`, { signal: AbortSignal.timeout(400) });
    if (probe.ok) {
      const data = await probe.json().catch(() => null);
      if (data && !data.standby && data.service === 'intellistar') {
        await fetch(`http://127.0.0.1:${targetPort}/api/app/stop`, { method: 'POST', signal: AbortSignal.timeout(800) });
        await new Promise(r => setTimeout(r, 350));
      }
    }
  } catch (e) {}

  // 3. Locate and terminate any remaining app.js processes
  const pids = findAppPids(targetPort);
  for (const pid of pids) {
    try { process.kill(pid, 'SIGTERM'); } catch (e) {}
  }
  if (pids.length > 0) {
    await new Promise(r => setTimeout(r, 500));
    const remaining = findAppPids(targetPort);
    for (const pid of remaining) {
      try { process.kill(pid, 'SIGKILL'); } catch (e) {}
    }
  }

  // 4. Terminate any stray iptv or node processes running start-iptv
  try {
    execSync("pkill -9 -f 'node.*start-iptv\\.js' 2>/dev/null || true");
  } catch (e) {}

  // 5. Confirm app has shut down
  const alive = await probeApp(targetPort);
  if (!alive) {
    return { success: true, message: 'IntelliSTAR core API server stopped. C++ broadcast continues in standby.' };
  }
  return { success: false, message: 'Could not stop IntelliSTAR app server.' };
}

// Helper: restart app.js
async function restartAppProcess(targetPort = obsPort) {
  await stopAppProcess();
  await new Promise(r => setTimeout(r, 500));
  return await startAppProcess(targetPort);
}

// Helper: get saved interpolation setting across presets, config, and encoding presets
function getSavedInterpolation(appDir = __dirname) {
  // 1. Check presets/presets.json (active/applied preset in Studio Editor overrides base config)
  try {
    const presetsPath = path.join(appDir, 'presets', 'presets.json');
    if (fs.existsSync(presetsPath)) {
      const data = JSON.parse(fs.readFileSync(presetsPath, 'utf8'));
      if (data.applied?.config?.appearanceSettings?.smoothRadar !== undefined) {
        return !!data.applied.config.appearanceSettings.smoothRadar;
      }
      if (data.activeId && Array.isArray(data.presets)) {
        const active = data.presets.find(p => p.id === data.activeId);
        if (active?.config?.appearanceSettings?.smoothRadar !== undefined) {
          return !!active.config.appearanceSettings.smoothRadar;
        }
      }
    }
  } catch (e) {}

  // 2. Check MYCONFIG.json / myConfig.json
  try {
    for (const fname of ['MYCONFIG.json', 'myConfig.json']) {
      const cfgPath = path.join(appDir, fname);
      if (fs.existsSync(cfgPath)) {
        const raw = JSON.parse(fs.readFileSync(cfgPath, 'utf8'));
        if (raw.appearanceSettings?.smoothRadar !== undefined) return !!raw.appearanceSettings.smoothRadar;
        if (raw.smoothRadar !== undefined) return !!raw.smoothRadar;
      }
    }
  } catch (e) {}

  // 3. Check encoding-preset.json
  try {
    const encFile = path.join(appDir, 'encoding-preset.json');
    if (fs.existsSync(encFile)) {
      const enc = JSON.parse(fs.readFileSync(encFile, 'utf8'));
      if (enc.interpolation !== undefined) return !!enc.interpolation;
    }
  } catch (e) {}

  return true;
}

// Helper: save interpolation setting across all persistent configuration files
function setSavedInterpolation(isEnabled, appDir = __dirname) {
  // 1. Update MYCONFIG.json and myConfig.json
  let updatedConfig = false;
  for (const fname of ['MYCONFIG.json', 'myConfig.json']) {
    const cfgPath = path.join(appDir, fname);
    try {
      if (fs.existsSync(cfgPath)) {
        const raw = JSON.parse(fs.readFileSync(cfgPath, 'utf8'));
        raw.smoothRadar = isEnabled;
        if (!raw.appearanceSettings) raw.appearanceSettings = {};
        raw.appearanceSettings.smoothRadar = isEnabled;
        fs.writeFileSync(cfgPath, JSON.stringify(raw, null, '\t'), 'utf8');
        updatedConfig = true;
      }
    } catch (e) {}
  }
  if (!updatedConfig) {
    try {
      const cfgPath = path.join(appDir, 'MYCONFIG.json');
      const raw = { appearanceSettings: { smoothRadar: isEnabled }, smoothRadar: isEnabled };
      fs.writeFileSync(cfgPath, JSON.stringify(raw, null, '\t'), 'utf8');
    } catch (e) {}
  }

  // 2. Update presets/presets.json (active applied preset and presets list)
  try {
    const presetsPath = path.join(appDir, 'presets', 'presets.json');
    let data;
    if (fs.existsSync(presetsPath)) {
      data = JSON.parse(fs.readFileSync(presetsPath, 'utf8'));
      if (!data.applied) data.applied = { config: {} };
      if (!data.applied.config) data.applied.config = {};
      if (!data.applied.config.appearanceSettings) data.applied.config.appearanceSettings = {};
      data.applied.config.appearanceSettings.smoothRadar = isEnabled;
      if (data.activeId && Array.isArray(data.presets)) {
        const active = data.presets.find(p => p.id === data.activeId);
        if (active?.config?.appearanceSettings) {
          active.config.appearanceSettings.smoothRadar = isEnabled;
        }
      }
    } else {
      data = { applied: { config: { appearanceSettings: { smoothRadar: isEnabled } } } };
    }
    fs.writeFileSync(presetsPath, JSON.stringify(data, null, 2), 'utf8');
  } catch (e) {}

  // 3. Update encoding-preset.json
  try {
    const encFile = path.join(appDir, 'encoding-preset.json');
    if (fs.existsSync(encFile)) {
      const enc = JSON.parse(fs.readFileSync(encFile, 'utf8'));
      enc.interpolation = isEnabled;
      fs.writeFileSync(encFile, JSON.stringify(enc, null, 2), 'utf8');
    }
  } catch (e) {}

  return isEnabled;
}

// -----------------------------------------------------------------------------
// API Router
// -----------------------------------------------------------------------------
function createLauncherRouter(targetObsPort = obsPort) {
  const router = express.Router();

  // Comprehensive Status
  router.get('/status', async (req, res) => {
    res.setHeader('Cache-Control', 'no-store');
    const options = cppOptions(process.env, __dirname);
    let broadcast = null;
    try {
      broadcast = await controlRequest(options.socketPath, 'status', __dirname);
    } catch (e) {}

    let isAppAlive = false;
    try {
      isAppAlive = await probeApp(targetObsPort);
    } catch (e) {}

    const [forecast, alert, message, activeAlerts] = await Promise.all([
      fetchLocal('/api/forecast'),
      fetchLocal('/api/alert'),
      fetchLocal('/api/message'),
      fetchLocal('/api/alerts/active'),
    ]);

    const interpolation = getSavedInterpolation(__dirname);
    const engineStatus = broadcast || { engine: 'cpp', renderer: 'intellistar-gl (C++ SDL2/OpenGL)', phase: 'stopped', error: null, processAlive: false };

    res.json({
      engine: 'cpp',
      cpp: engineStatus,
      obs: engineStatus,
      app: { health: isAppAlive ? 'ready' : (engineStatus.app?.standby ? 'standby' : 'unavailable'), port: targetObsPort },
      forecast: forecast || { state: 'idle' },
      alert: alert || { action: 'none' },
      activeAlerts: activeAlerts || { alerts: [], rules: [] },
      message: message || { action: 'none' },
      system: getSystemStats(__dirname),
      encoding: getEncodingPreset(__dirname),
      interpolation,
      displays: getDisplayStatus(),
      ips: getLanIps(),
      launcherPort: port,
    });
  });

  // Action Dispatcher
  router.post('/action', async (req, res) => {
    const { action, output, text, type, duration, script, resolution, fps, gpuBackend, enabled } = req.body || {};
    const options = cppOptions(process.env, __dirname);

    try {
      switch (action) {
        case 'set-encoding': {
          const result = setEncodingPreset({ resolution, fps, gpuBackend }, __dirname);
          return res.json({
            success: true,
            message: `Encoding set to ${formatEncodingText(result)} (${result.gpuBackend === 'vulkan' ? 'Vulkan RADV' : 'OpenGL'}).`,
            encoding: result,
          });
        }

        case 'set-interpolation': {
          const isEnabled = enabled === true || enabled === 'true';
          setSavedInterpolation(isEnabled, __dirname);

          try {
            await fetchLocal(`/api/interpolation?enabled=${isEnabled}`);
          } catch (e) {}

          return res.json({
            success: true,
            message: `Radar/satellite interpolation ${isEnabled ? 'enabled' : 'disabled'}.`,
            interpolation: isEnabled,
          });
        }

        case 'close-instance': {
          try {
            await controlRequest(options.socketPath, 'stop', __dirname);
          } catch (e) {}
          try {
            execSync("pkill -f 'launcher\\.html' || true");
          } catch (e) {}
          res.json({ success: true, message: 'IntelliSTAR C++ instance is closing completely...' });
          setTimeout(() => {
            console.log('Shutting down IntelliSTAR C++ Touch UI instance completely...');
            if (process.env.NODE_ENV !== 'test') {
              process.exit(0);
            }
          }, 500);
          return;
        }

        case 'sleep-monitors': {
          const fn = options.sleepMonitors || (process.env.NODE_ENV === 'test' ? () => ({ success: true, action: 'sleep', method: 'test-stub', outputs: [] }) : sleepMonitors);
          const result = fn();
          return res.json({
            success: result.success,
            message: result.success
              ? 'All Steam Deck monitors put to sleep. Tap screen or press any key to wake.'
              : `Failed to sleep monitors: ${result.error}`,
            displays: result,
          });
        }

        case 'wake-monitors': {
          const fn = options.wakeMonitors || (process.env.NODE_ENV === 'test' ? () => ({ success: true, action: 'wake', method: 'test-stub', outputs: [] }) : wakeMonitors);
          const result = fn();
          return res.json({
            success: result.success,
            message: 'Steam Deck monitors woken up.',
            displays: result,
          });
        }

        case 'start-cpp':
        case 'start-obs': {
          const selectedOutput = ['ndi', 'youtube', 'dual'].includes(output) ? output : 'hls';
          const result = await startBackground(selectedOutput, { ...process.env, CPP_NO_APP: '1', OBS_NO_APP: '1' });
          return res.json({
            success: true,
            message: `Native C++ OpenGL (${selectedOutput.toUpperCase()}) broadcast started.`,
            status: result.status,
          });
        }

        case 'stop-cpp':
        case 'stop-obs': {
          const response = await controlRequest(options.socketPath, 'stop', __dirname);
          if (!response) {
            return res.json({ success: true, message: 'C++ broadcast was not running.' });
          }
          const deadline = Date.now() + 8000;
          while (Date.now() < deadline) {
            const stillRunning = await controlRequest(options.socketPath, 'status', __dirname).catch(() => null);
            if (!stillRunning) break;
            await new Promise(r => setTimeout(r, 150));
          }
          return res.json({ success: true, message: 'Native C++ broadcast stopped cleanly.' });
        }

        case 'start-app':
        case 'start-intellistar': {
          const result = await startAppProcess(targetObsPort);
          return res.json(result);
        }

        case 'stop-app':
        case 'stop-intellistar': {
          const result = await stopAppProcess(targetObsPort);
          return res.json(result);
        }

        case 'restart-app':
        case 'restart-intellistar': {
          const result = await restartAppProcess(targetObsPort);
          return res.json(result);
        }

        case 'forecast-start': {
          const resp = await fetchLocal('/api/forecast/start');
          return res.json({ success: true, message: resp?.message || 'Forecast presentation started.' });
        }

        case 'forecast-stop': {
          const resp = await fetchLocal('/api/forecast/stop');
          return res.json({ success: true, message: resp?.message || 'Returned to standby color bars.' });
        }

        case 'refresh': {
          const resp = await fetchLocal('/api/refresh?trigger=1');
          return res.json({ success: true, message: resp?.message || 'C++ config & weather hot-reloaded.' });
        }

        case 'alert': {
          let endpoint = '';
          const durParam = (Number(duration) > 0) ? `duration=${duration}` : '';
          if (req.body.action === 'quebec' || type === 'quebec') {
            endpoint = `/api/alert/quebec${durParam ? '?' + durParam : ''}`;
          } else if (req.body.action === 'all' || type === 'all') {
            endpoint = `/api/alert/all${durParam ? '?' + durParam : ''}`;
          } else {
            endpoint = `/api/alert/trigger?type=${encodeURIComponent(type || 'tornado')}${durParam ? '&' + durParam : ''}`;
          }
          const resp = await fetchLocal(endpoint);
          return res.json({ success: true, message: resp?.message || `Alert triggered: ${type}` });
        }

        case 'alert-clear': {
          const resp = await fetchLocal('/api/alert/clear');
          return res.json({ success: true, message: resp?.message || 'Alert test cleared.' });
        }

        case 'message': {
          if (!text) return res.status(400).json({ error: 'Message text is required' });
          const resp = await fetchLocal(`/api/message/send?text=${encodeURIComponent(text)}`);
          return res.json({ success: true, message: resp?.message || 'LDL crawl message sent.' });
        }

        case 'message-clear': {
          const resp = await fetchLocal('/api/message/clear');
          return res.json({ success: true, message: resp?.message || 'LDL crawl message cleared.' });
        }

        case 'open-editor': {
          const url = `http://127.0.0.1:${targetObsPort}/editor.html`;
          const desktop = resolveCppDesktopEnv();
          spawn('xdg-open', [url], { env: desktop, detached: true, stdio: 'ignore' }).unref();
          return res.json({ success: true, message: 'Studio editor opened.' });
        }

        case 'open-vlc': {
          const active = await controlRequest(options.socketPath, 'status', __dirname);
          if (!active?.hls?.url) {
            throw new Error('Start a C++ HLS broadcast first. NDI is not directly playable in VLC.');
          }
          const desktop = resolveCppDesktopEnv();
          spawn(process.execPath, [path.join(__dirname, 'vlc.js'), active.hls.url], {
            env: desktop,
            detached: true,
            stdio: 'ignore',
          }).unref();
          return res.json({ success: true, message: 'VLC Player launched.' });
        }

        case 'build-cpp':
        case 'setup-hls': {
          await new Promise((resolve, reject) => {
            const child = spawn('bash', [path.join(__dirname, 'native', 'build.sh')], { cwd: __dirname, env: process.env, stdio: 'pipe' });
            let out = '';
            let err = '';
            child.stdout.on('data', d => { out += d; });
            child.stderr.on('data', d => { err += d; });
            child.once('error', reject);
            child.once('exit', code => code === 0 ? resolve() : reject(new Error(err.trim() || out.trim() || `C++ build failed (${code})`)));
          });
          return res.json({ success: true, message: 'Native C++ OpenGL engine rebuilt successfully.' });
        }

        case 'setup-youtube': {
          const { stdout } = await runNodeScript([path.join(__dirname, 'start-cpp-broadcast.js'), 'check', 'youtube']);
          return res.json({ success: true, message: stdout.trim() || 'C++ YouTube RTMP preflight passed.' });
        }

        case 'check-cpp':
        case 'check-setup': {
          const checkOutput = ['ndi', 'youtube', 'dual'].includes(output) ? output : 'hls';
          const { stdout } = await runNodeScript([path.join(__dirname, 'start-cpp-broadcast.js'), 'check', checkOutput]);
          return res.json({ success: true, message: stdout.trim() || 'Native C++ engine preflight passed.' });
        }

        case 'run-script': {
          if (!script || typeof script !== 'string') {
            return res.status(400).json({ error: 'Script name is required' });
          }
          const pkg = JSON.parse(fs.readFileSync(path.join(__dirname, 'package.json'), 'utf8'));
          const allowedScripts = Object.keys(pkg.scripts || {}).filter(
            name => !['launcher', 'launcher:ui', 'ui'].includes(name)
          );
          if (!allowedScripts.includes(script)) {
            return res.status(400).json({ error: `Disallowed or unknown script: ${script}` });
          }
          const child = spawn('npm', ['run', script], { cwd: __dirname, detached: true, stdio: 'ignore' });
          child.unref();
          return res.json({ success: true, message: `Started npm run ${script} in background.` });
        }

        default:
          return res.status(400).json({ error: `Unknown action: ${action}` });
      }
    } catch (error) {
      return res.status(500).json({ error: error.message || 'Operation failed' });
    }
  });

  // Logs Endpoint
  router.get('/logs', (req, res) => {
    res.setHeader('Content-Type', 'text/plain; charset=utf-8');
    res.setHeader('Cache-Control', 'no-store');
    try {
      const file = logPath();
      if (!fs.existsSync(file)) return res.send('No broadcast log file found.');
      res.send(tailLog(file, 24000));
    } catch (e) {
      res.send(`Could not read log file: ${e.message}`);
    }
  });

  // Available scripts from package.json
  router.get('/scripts', (req, res) => {
    try {
      const pkg = JSON.parse(fs.readFileSync(path.join(__dirname, 'package.json'), 'utf8'));
      const scripts = Object.keys(pkg.scripts || {}).filter(name => !['launcher', 'launcher:ui', 'ui'].includes(name));
      res.json({ scripts });
    } catch (e) {
      res.status(500).json({ error: e.message });
    }
  });

  // Dedicated Remote C++ Broadcast Endpoints (with /obs/* compatibility aliases)
  const handleStartBroadcast = async (req, res) => {
    const output = req.query.output || req.body?.output || 'ndi';
    const selectedOutput = ['ndi', 'youtube', 'dual'].includes(output) ? output : 'hls';
    try {
      const result = await startBackground(selectedOutput, { ...process.env, CPP_NO_APP: '1', OBS_NO_APP: '1' });
      res.json({ success: true, message: `Native C++ OpenGL (${selectedOutput.toUpperCase()}) started.`, status: result.status });
    } catch (err) {
      res.status(500).json({ error: err.message });
    }
  };
  const handleStopBroadcast = async (req, res) => {
    try {
      const options = cppOptions(process.env, __dirname);
      const response = await controlRequest(options.socketPath, 'stop', __dirname);
      if (response) {
        const deadline = Date.now() + 8000;
        while (Date.now() < deadline) {
          const stillRunning = await controlRequest(options.socketPath, 'status', __dirname).catch(() => null);
          if (!stillRunning) break;
          await new Promise(r => setTimeout(r, 150));
        }
      }
      res.json({ success: true, message: response ? 'Native C++ broadcast stopped cleanly.' : 'C++ broadcast was not running.' });
    } catch (err) {
      res.status(500).json({ error: err.message });
    }
  };
  const handleStatusBroadcast = async (req, res) => {
    try {
      const options = cppOptions(process.env, __dirname);
      const broadcast = await controlRequest(options.socketPath, 'status', __dirname);
      const status = broadcast || { engine: 'cpp', phase: 'stopped', processAlive: false };
      res.json({ engine: 'cpp', cpp: status, obs: status });
    } catch (err) {
      res.status(500).json({ error: err.message });
    }
  };

  router.all('/cpp/start', handleStartBroadcast);
  router.all('/cpp/stop', handleStopBroadcast);
  router.get('/cpp/status', handleStatusBroadcast);
  router.all('/obs/start', handleStartBroadcast);
  router.all('/obs/stop', handleStopBroadcast);
  router.get('/obs/status', handleStatusBroadcast);

  // Dedicated Remote IntelliSTAR App Endpoints
  router.all('/app/start', async (req, res) => {
    try {
      const result = await startAppProcess(targetObsPort);
      res.json(result);
    } catch (err) {
      res.status(500).json({ error: err.message });
    }
  });

  router.all('/app/stop', async (req, res) => {
    try {
      const result = await stopAppProcess(targetObsPort);
      res.json(result);
    } catch (err) {
      res.status(500).json({ error: err.message });
    }
  });

  router.all('/app/restart', async (req, res) => {
    try {
      const result = await restartAppProcess(targetObsPort);
      res.json(result);
    } catch (err) {
      res.status(500).json({ error: err.message });
    }
  });

  router.get('/app/status', async (req, res) => {
    try {
      const isAppAlive = await probeApp(targetObsPort);
      res.json({ health: isAppAlive ? 'ready' : 'unavailable', port: targetObsPort });
    } catch (err) {
      res.status(500).json({ error: err.message });
    }
  });

  return router;
}

app.use('/api/launcher', createLauncherRouter(obsPort));

// French TTS for the bulletin slide (works even if the main app is down).
require('./tts').installTTSAPI(app);

// Forward every other /api/* call (config, refresh, interpolation, alert...)
// to the main app so display pages opened through port 7080 work fully.
app.use('/api', async (req, res) => {
  try {
    const targetUrl = new URL(`/api${req.url}`, `http://127.0.0.1:${obsPort}`);
    if (targetUrl.hostname !== '127.0.0.1' || !targetUrl.pathname.startsWith('/api/')) {
      return res.status(400).json({ error: 'Invalid API proxy path' });
    }
    const hasBody = !['GET', 'HEAD'].includes(req.method);
    const headers = { 'Accept-Encoding': 'gzip, deflate' };
    if (hasBody) headers['Content-Type'] = 'application/json';
    const upstream = await fetch(targetUrl.toString(), {
      method: req.method,
      headers,
      body: hasBody ? JSON.stringify(req.body || {}) : undefined,
    });
    res.status(upstream.status);
    const type = upstream.headers.get('content-type');
    if (type) res.type(type);
    res.setHeader('Cache-Control', upstream.headers.get('cache-control') || 'no-store');
    res.send(Buffer.from(await upstream.arrayBuffer()));
  } catch (e) {
    res.status(502).json({ error: `Main app (port ${obsPort}) is not reachable` });
  }
});

// Root route redirect to launcher UI
app.get('/', (req, res) => {
  res.redirect('/launcher.html');
});

// Serve webroot static files (CSS, JS, images, etc.)
app.use(express.static(path.join(__dirname, 'webroot')));

// -----------------------------------------------------------------------------
// Desktop App Window Launcher for Steam Deck
// -----------------------------------------------------------------------------
function launchTouchWindow(targetUrl) {
  try {
    let env = resolveCppDesktopEnv();
    const uid = process.getuid ? process.getuid() : 1000;
    env.XDG_RUNTIME_DIR = env.XDG_RUNTIME_DIR || `/run/user/${uid}`;
    if (!env.DBUS_SESSION_BUS_ADDRESS && fs.existsSync(`${env.XDG_RUNTIME_DIR}/bus`)) {
      env.DBUS_SESSION_BUS_ADDRESS = `unix:path=${env.XDG_RUNTIME_DIR}/bus`;
    }

    if (!env || (!env.DISPLAY && !env.WAYLAND_DISPLAY)) {
      env.WAYLAND_DISPLAY = process.env.WAYLAND_DISPLAY || 'wayland-0';
      env.DISPLAY = process.env.DISPLAY || ':0';
      env.XDG_RUNTIME_DIR = process.env.XDG_RUNTIME_DIR || `/run/user/${process.getuid ? process.getuid() : 1000}`;
    }

    // Check if flatpak Google Chrome exists (common on Steam Deck)
    let hasChrome = false;
    try {
      execSync('flatpak info com.google.Chrome', { stdio: 'ignore', env });
      hasChrome = true;
    } catch (e) {}

    if (hasChrome) {
      // Launch Chrome in standalone web app mode with Steam Deck resolution
      const chrome = spawn('flatpak', [
        'run', 'com.google.Chrome',
        `--app=${targetUrl}`,
        '--window-size=1280,800',
        '--no-first-run',
        '--disable-default-apps',
      ], { env, detached: true, stdio: 'ignore' });
      chrome.unref();
      return;
    }

    // Check if flatpak Firefox exists
    let hasFirefox = false;
    try {
      execSync('flatpak info org.mozilla.firefox', { stdio: 'ignore', env });
      hasFirefox = true;
    } catch (e) {}

    if (hasFirefox) {
      const ff = spawn('flatpak', ['run', 'org.mozilla.firefox', '--new-window', targetUrl], {
        env, detached: true, stdio: 'ignore',
      });
      ff.unref();
      return;
    }

    // Default fallback
    spawn('xdg-open', [targetUrl], { env, detached: true, stdio: 'ignore' }).unref();
  } catch (e) {
    console.error('Could not launch touch window:', e.message);
  }
}

// Helper: Check if launcher service is already active on port
function checkIfRunning(checkPort) {
  return new Promise((resolve) => {
    const req = http.get(`http://127.0.0.1:${checkPort}/api/launcher/status`, { timeout: 800 }, (res) => {
      res.resume();
      resolve(res.statusCode === 200);
    });
    req.on('error', () => resolve(false));
    req.on('timeout', () => { req.destroy(); resolve(false); });
  });
}

// -----------------------------------------------------------------------------
// Start Server
// -----------------------------------------------------------------------------
async function startServer() {
  const url = `http://127.0.0.1:${port}/launcher.html`;
  const shouldOpen = !process.argv.includes('--no-open') && !process.argv.includes('--headless');

  // If launcher server is already running, simply focus/open the UI window!
  const alreadyRunning = await checkIfRunning(port);
  if (alreadyRunning) {
    console.log(`IntelliSTAR Touch UI Launcher is already active on port ${port}.`);
    if (shouldOpen) {
      console.log('Focusing UI window on Steam Deck...');
      launchTouchWindow(url);
    }
    return;
  }

  const server = app.listen(port, '0.0.0.0', () => {
    const ips = getLanIps();

    console.log('\n=================================================================');
    console.log('  INTELLISTAR TOUCH UI LAUNCHER');
    console.log('=================================================================');
    console.log(`  Local Steam Deck: ${url}`);
    if (ips.length) {
      console.log(`  Network (Mobile): http://${ips[0]}:${port}/launcher.html`);
    }
    console.log('=================================================================\n');

    if (shouldOpen) {
      setTimeout(() => launchTouchWindow(url), 400);
    }
  });

  server.on('error', (err) => {
    if (err.code === 'EADDRINUSE') {
      console.log(`Port ${port} in use. Opening UI window...`);
      if (shouldOpen) {
        launchTouchWindow(url);
      }
    } else {
      console.error(`Launcher server error: ${err.message}`);
      process.exit(1);
    }
  });
}

if (require.main === module) {
  startServer();
}

module.exports = { app, startServer, launchTouchWindow, createLauncherRouter, getSavedInterpolation, setSavedInterpolation };
