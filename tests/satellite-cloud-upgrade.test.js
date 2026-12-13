'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const path = require('node:path');

const { radarEngine } = require(path.join(__dirname, '..', 'webroot', 'js', 'radar.js'));

test('satellite cloud upgrade: layer selection, timestamps, GOES IR fusion, and pixel shader', async (t) => {
  await t.test('uses 2.5km HRDPS with INTERPOLATION=TRUE and DIM_REFERENCE_TIME for Couverture Nuageuse & regional views, and RDPS for Canada national views', async () => {
    radarEngine.useEcccWms = true;
    await radarEngine.fetchAllTimestamps(12);

    assert.equal(radarEngine.satTimestamps.length, 6);
    const nowSec = Math.floor(Date.now() / 1000);
    // Past-to-now hourly loop ending at current hour
    assert.ok(radarEngine.satTimestamps[5] <= nowSec);
    assert.ok(radarEngine.satTimestamps[0] < radarEngine.satTimestamps[5]);
    for (let i = 1; i < radarEngine.satTimestamps.length; i++) {
      assert.equal(radarEngine.satTimestamps[i] - radarEngine.satTimestamps[i - 1], 3600);
    }

    // Reference time on 6-hour boundary strictly before first sat timestamp
    assert.ok(Number.isFinite(radarEngine.satRefTimestamp));
    assert.equal(radarEngine.satRefTimestamp % 21600, 0);
    assert.ok(radarEngine.satRefTimestamp < radarEngine.satTimestamps[0]);

    const ts = radarEngine.satTimestamps[2];

    // 1. Default Couverture Nuageuse (key: 'satellite', zoom: 7.0) must use HRDPS 2.5km
    const satLoc = { key: 'satellite', name: 'Couverture Nuageuse', lon: -73.573, lat: 45.503, zoom: 7.0 };
    const satTiles = radarEngine.getTileDescriptors(satLoc, ts, 'satellite');
    assert.equal(satTiles.length, 1);
    assert.equal(satTiles[0].isEcccCloud, true);
    assert.ok(satTiles[0].url.includes('LAYERS=HRDPS.CONTINENTAL_NT&STYLES=CLOUD'));
    assert.ok(satTiles[0].url.includes('INTERPOLATION=TRUE'));
    assert.ok(satTiles[0].url.includes('DIM_REFERENCE_TIME='));
    assert.ok(satTiles[0].url.includes('WIDTH=1620&HEIGHT=1080'));

    // 2. Regional Maritimes view must use HRDPS 2.5km + GOES-East
    const maritimesLoc = { key: 'local_8', name: 'Provinces Maritimes', lon: -63.5, lat: 45.5, zoom: 7.2 };
    const marTiles = radarEngine.getTileDescriptors(maritimesLoc, ts, 'HRDPS.CONTINENTAL_NT');
    assert.ok(marTiles[0].url.includes('LAYERS=HRDPS.CONTINENTAL_NT&STYLES=CLOUD'));
    assert.ok(marTiles[0].goesUrl.includes('LAYERS=GOES-East_2km_NightIR'));
    assert.ok(marTiles[0].goesUrl.includes('INTERPOLATION=TRUE'));
    assert.ok(marTiles[0].goesUrl.includes('WIDTH=810&HEIGHT=540'));
    assert.ok(marTiles[0].goesUrl.includes(`&ts=${ts}`));

    // 3. Western Canada view must select GOES-West_2km_NightIR
    const westLoc = { key: 'local_9', name: 'Vancouver', lon: -123.12, lat: 49.28, zoom: 7.0 };
    const westTiles = radarEngine.getTileDescriptors(westLoc, ts, 'satellite');
    assert.ok(westTiles[0].goesUrl.includes('LAYERS=GOES-West_2km_NightIR'));

    // 4. National Canada view must use RDPS 10km
    const canadaLoc = { key: 'national', name: 'Radar National Canada', lon: -85, lat: 51, zoom: 5.0 };
    const canTiles = radarEngine.getTileDescriptors(canadaLoc, ts, 'satellite');
    assert.ok(canTiles[0].url.includes('LAYERS=RDPS_10km_TotalCloudCover&STYLES=CLOUD'));
    assert.ok(canTiles[0].url.includes('INTERPOLATION=TRUE'));
    assert.ok(canTiles[0].url.includes('DIM_REFERENCE_TIME='));
  });

  await t.test('processSatelliteCloudPixels turns dark charcoal ECCC blobs into luminous white clouds, preserves clear sky, and fuses GOES texture', () => {
    const w = 48;
    const h = 48;
    const cloudData = new Uint8ClampedArray(w * h * 4);
    const goesData = new Uint8ClampedArray(w * h * 4);

    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        const i = (y * w + x) * 4;
        // Bright cold winter land in GOES IR across the entire tile, with high-frequency texture on right half
        const goesVal = ((x + y) % 2 === 0) ? 215 : 155;
        goesData[i] = goesVal;
        goesData[i + 1] = goesVal;
        goesData[i + 2] = goesVal;
        goesData[i + 3] = 255;

        if (x < 16) {
          // Clear sky (alpha = 0)
          cloudData[i] = 0;
          cloudData[i + 1] = 0;
          cloudData[i + 2] = 0;
          cloudData[i + 3] = 0;
        } else if (x < 32) {
          // Thin charcoal cloud from ECCC STYLES=CLOUD (rgb(45,45,45), alpha=255)
          cloudData[i] = 45;
          cloudData[i + 1] = 45;
          cloudData[i + 2] = 45;
          cloudData[i + 3] = 255;
        } else {
          // Thick overcast (rgb(255,255,255), alpha=255)
          cloudData[i] = 255;
          cloudData[i + 1] = 255;
          cloudData[i + 2] = 255;
          cloudData[i + 3] = 255;
        }
      }
    }

    const out = radarEngine.processSatelliteCloudPixels(cloudData, goesData, w, h);

    // Clear sky far from boundary remains fully transparent even with bright GOES IR ground
    const clearIdx = (24 * w + 4) * 4;
    assert.equal(out[clearIdx + 3], 0, 'Clear sky must remain transparent');

    // Thin ECCC charcoal cloud becomes luminous cool-white and translucent (no dark black blob)
    const thinIdx = (24 * w + 22) * 4;
    assert.ok(out[thinIdx] >= 200, `Expected luminous R >= 200, got ${out[thinIdx]}`);
    assert.ok(out[thinIdx + 1] >= 210, `Expected luminous G >= 210, got ${out[thinIdx + 1]}`);
    assert.ok(out[thinIdx + 2] >= 225, `Expected luminous B >= 225, got ${out[thinIdx + 2]}`);
    assert.ok(out[thinIdx + 3] > 0 && out[thinIdx + 3] < 180, `Expected translucent alpha, got ${out[thinIdx + 3]}`);

    // Thick overcast becomes crisp opaque white
    const thickIdx = (24 * w + 42) * 4;
    assert.ok(out[thickIdx] >= 245, `Expected bright white R >= 245, got ${out[thickIdx]}`);
    assert.ok(out[thickIdx + 3] >= 210, `Expected high opacity A >= 210, got ${out[thickIdx + 3]}`);

    // Verify GOES IR texture modulates internal cloud shading when comparing uniform vs textured GOES
    const uniformGoes = new Uint8ClampedArray(w * h * 4);
    for (let k = 0; k < uniformGoes.length; k += 4) {
      uniformGoes[k] = 185;
      uniformGoes[k + 1] = 185;
      uniformGoes[k + 2] = 185;
      uniformGoes[k + 3] = 255;
    }
    const waveGoes = new Uint8ClampedArray(w * h * 4);
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        const k = (y * w + x) * 4;
        const v = Math.round(185 + 60 * Math.sin(x * 0.7) * Math.cos(y * 0.7));
        waveGoes[k] = v;
        waveGoes[k + 1] = v;
        waveGoes[k + 2] = v;
        waveGoes[k + 3] = 255;
      }
    }
    const midCloud = new Uint8ClampedArray(w * h * 4);
    for (let k = 0; k < midCloud.length; k += 4) {
      midCloud[k] = 140;
      midCloud[k + 1] = 140;
      midCloud[k + 2] = 140;
      midCloud[k + 3] = 255;
    }
    const outUniform = radarEngine.processSatelliteCloudPixels(midCloud, uniformGoes, w, h);
    const outWave = radarEngine.processSatelliteCloudPixels(midCloud, waveGoes, w, h);
    let diffCount = 0;
    for (let k = 3; k < outUniform.length; k += 4) {
      if (Math.abs(outUniform[k] - outWave[k]) > 5) diffCount++;
    }
    assert.ok(diffCount > 100, `Expected GOES IR texture to modulate cloud alpha, diffCount=${diffCount}`);
  });

  await t.test('processedCloudCache enforces LRU cap and pruneImageCache destroys expired canvases', () => {
    const destroyed = [];
    const origDoc = global.document;
    const origMax = radarEngine.maxProcessedClouds;
    const origCache = radarEngine.processedCloudCache;

    const makeMockCanvas = () => ({
      width: 10,
      height: 10,
      getContext() {
        return {
          imageSmoothingEnabled: true,
          drawImage() {},
          clearRect() {},
          getImageData() { return { data: new Uint8ClampedArray(10 * 10 * 4) }; },
          createImageData(cw, ch) { return { data: new Uint8ClampedArray(cw * ch * 4) }; },
          putImageData() {}
        };
      }
    });

    global.document = {
      createElement() {
        const c = makeMockCanvas();
        const origGetContext = c.getContext.bind(c);
        c.getContext = () => origGetContext();
        Object.defineProperty(c, '_tracked', { value: true });
        return c;
      }
    };

    radarEngine.processedCloudCache = new Map();
    radarEngine.maxProcessedClouds = 4;

    // Wrap buildProcessedCloudCanvas to track created canvases
    const origBuild = radarEngine.buildProcessedCloudCanvas;
    radarEngine.buildProcessedCloudCanvas = function () {
      const c = makeMockCanvas();
      c._id = destroyed.length + Math.random();
      const origDesc = Object.getOwnPropertyDescriptor(c, 'width');
      let _w = 10;
      Object.defineProperty(c, 'width', {
        get() { return _w; },
        set(val) {
          if (val === 0) destroyed.push(c._id);
          _w = val;
        }
      });
      return c;
    };

    try {
      const mockImg = { complete: true, naturalWidth: 100, naturalHeight: 100 };
      for (let i = 0; i < 6; i++) {
        radarEngine.getProcessedSatelliteCanvas(`https://example.com/tile?ts=${1000 + i}`, mockImg, null, null, 1000 + i);
      }
      assert.equal(radarEngine.processedCloudCache.size, 4);
      assert.equal(destroyed.length, 2, 'LRU eviction must destroy evicted canvases');

      // Prune all except ts=1005
      radarEngine.pruneImageCache([], [1005], []);
      assert.equal(radarEngine.processedCloudCache.size, 1);
      assert.ok(radarEngine.processedCloudCache.has('https://example.com/tile?ts=1005'));
      assert.equal(destroyed.length, 5, 'pruneImageCache must destroy expired canvases');
    } finally {
      radarEngine.buildProcessedCloudCanvas = origBuild;
      radarEngine.maxProcessedClouds = origMax;
      radarEngine.processedCloudCache = origCache;
      if (origDoc === undefined) delete global.document;
      else global.document = origDoc;
    }
  });
});

