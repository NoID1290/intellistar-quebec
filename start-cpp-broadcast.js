#!/usr/bin/env node
'use strict';

const { cppOptions, checkPreflight, createCppBackend } = require('./stream-cpp');
const { probeApp } = require('./stream-obs');
const { controlRequest, listenControl } = require('./obs-control');
const logger = require('./console-view');

async function main() {
  const action = process.argv[2] || 'start';
  if (['help', '--help', '-h'].includes(action)) {
    console.log('Usage: node start-cpp-broadcast.js <start|stop|status|check> [ndi|hls|youtube|dual] [--no-app]');
    console.log('Native C++ SDL2/OpenGL broadcast controller (zero OBS, zero Chromium).');
    return;
  }

  if (!['start', 'stop', 'status', 'check'].includes(action)) {
    throw new Error(`Unknown C++ broadcast command: ${action}`);
  }

  let launcherKey;
  try { launcherKey = require('./launcher').YOUTUBE_STREAM_KEY; } catch {}

  const noAppFlag = process.argv.includes('--no-app') ||
    process.env.CPP_NO_APP === '1' || process.env.CPP_NO_APP === 'true' ||
    process.env.OBS_NO_APP === '1' || process.env.OBS_NO_APP === 'true';

  const outputArg = process.argv.slice(3).find(a => !a.startsWith('--'));
  const selectedEnv = {
    ...process.env,
    ...(outputArg ? { CPP_OUTPUT: outputArg, OBS_OUTPUT: outputArg } : {}),
    ...(noAppFlag ? { CPP_NO_APP: '1', OBS_NO_APP: '1' } : {}),
    YOUTUBE_STREAM_KEY: process.env.YOUTUBE_STREAM_KEY || launcherKey,
  };

  const options = cppOptions(selectedEnv, __dirname);

  if (action === 'check') {
    const result = checkPreflight(options, selectedEnv);
    logger.stream(
      `C++ Broadcast preflight OK: ${result.output.toUpperCase()} | ${result.resolution} (${result.bitrate}) | Display: ${result.display} | Binary: ${result.binary}`
    );
    return;
  }

  if (action === 'status' || action === 'stop') {
    const response = await controlRequest(options.socketPath, action, __dirname);
    if (!response) {
      logger.stream('Native C++ broadcast is not running.');
      return;
    }
    if (action === 'status') {
      try {
        response.app.health = (await probeApp(options.port)) ? 'ready' : (response.app?.standby ? 'standby' : 'unavailable');
      } catch {
        response.app.health = 'unavailable';
      }
      console.log(JSON.stringify(response, null, 2));
      return;
    }
    const deadline = Date.now() + 12000;
    while (await controlRequest(options.socketPath, 'status', __dirname)) {
      if (Date.now() >= deadline) {
        throw new Error('C++ broadcast shutdown timed out.');
      }
      await new Promise(resolve => setTimeout(resolve, 100));
    }
    logger.stream('Native C++ broadcast stopped.');
    return;
  }

  let finish;
  const finished = new Promise(resolve => { finish = resolve; });
  const backend = createCppBackend(options, {
    env: selectedEnv,
    log: message => logger.stream(message),
    onExit: finish,
  });

  const control = await listenControl(options.socketPath, __dirname, backend.status, () => {
    void backend.stop();
  });

  const onSignal = () => { void backend.stop(); };
  process.once('SIGINT', onSignal);
  process.once('SIGTERM', onSignal);

  try {
    await backend.start();
    await finished;
    if (backend.status().error) {
      throw new Error(backend.status().error);
    }
  } finally {
    await backend.stop();
    await control.close();
    process.removeListener('SIGINT', onSignal);
    process.removeListener('SIGTERM', onSignal);
  }
}

main().catch(error => {
  logger.error(error.message);
  process.exitCode = 1;
});
