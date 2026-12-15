#!/usr/bin/env node
// Build-time extractor: exports static lookup tables from webroot/js/*.js
// into pure JSON files in native/data/ so the C++ SDL2/OpenGL engine has
// 100% parity with ZERO JavaScript runtime!

const fs = require('fs');
const path = require('path');
const vm = require('vm');

const rootDir = path.resolve(__dirname, '..', '..');
const webrootJs = path.join(rootDir, 'webroot', 'js');
const outDir = path.join(rootDir, 'native', 'data');
fs.mkdirSync(outDir, { recursive: true });

function evalBlock(filePath, varNames) {
    const src = fs.readFileSync(filePath, 'utf8');
    const sandbox = { window: {}, console: { log() {}, warn() {}, error() {} } };
    // Extract only the requested declarations safely by evaluating in a stubbed VM context
    // or slicing from declaration start to matching closing brace/bracket.
    const result = {};
    for (const name of varNames) {
        const re = new RegExp(`(?:var|const|let)\\s+${name}\\s*=\\s*`);
        const m = re.exec(src);
        if (!m) {
            console.warn(`[extract] Could not find ${name} in ${filePath}`);
            continue;
        }
        let i = m.index + m[0].length;
        const openCh = src[i];
        const closeCh = openCh === '[' ? ']' : openCh === '{' ? '}' : null;
        if (!closeCh) {
            console.warn(`[extract] Unexpected opener '${openCh}' for ${name}`);
            continue;
        }
        let depth = 0;
        let inStr = null;
        let inLineComment = false;
        let inBlockComment = false;
        let inRegex = false;
        let end = -1;
        for (let p = i; p < src.length; p++) {
            const c = src[p];
            const next = src[p + 1];
            if (inLineComment) {
                if (c === '\n') inLineComment = false;
                continue;
            }
            if (inBlockComment) {
                if (c === '*' && next === '/') { inBlockComment = false; p++; }
                continue;
            }
            if (inStr) {
                if (c === '\\') { p++; continue; }
                if (c === inStr) inStr = null;
                continue;
            }
            if (inRegex) {
                if (c === '\\') { p++; continue; }
                if (c === '/') inRegex = false;
                continue;
            }
            if (c === '/' && next === '/') { inLineComment = true; p++; continue; }
            if (c === '/' && next === '*') { inBlockComment = true; p++; continue; }
            if (c === '"' || c === "'" || c === '`') { inStr = c; continue; }
            // Check regex literal (only after [ , : ( =)
            if (c === '/') {
                let prev = p - 1;
                while (prev >= i && /\s/.test(src[prev])) prev--;
                const pc = src[prev];
                if (pc === '[' || pc === ',' || pc === ':' || pc === '(' || pc === '=') {
                    inRegex = true;
                    continue;
                }
            }
            if (c === openCh) depth++;
            else if (c === closeCh) {
                depth--;
                if (depth === 0) { end = p + 1; break; }
            }
        }
        if (end < 0) {
            console.warn(`[extract] Unterminated block for ${name}`);
            continue;
        }
        const expr = src.slice(i, end);
        result[name] = vm.runInNewContext(`(${expr})`, sandbox);
    }
    return result;
}

// 1. extras.js: codeToCurrent, codetoFcst, warningSettings
const extras = evalBlock(path.join(webrootJs, 'extras.js'), [
    'codeToCurrent', 'codetoFcst', 'warningSettings'
]);

// 2. weather.js: ECCC_STATION_INDEX, ALERT_NAME_FR_MAP, ALERT_TYPE_ALIASES, QUEBEC_ALERT_TYPES, RAW_WEATHER_PHRASES
const weather = evalBlock(path.join(webrootJs, 'weather.js'), [
    'ECCC_STATION_INDEX', 'ALERT_NAME_FR_MAP', 'ALERT_TYPE_ALIASES', 'QUEBEC_ALERT_TYPES', 'RAW_WEATHER_PHRASES'
]);

// 3. vocallocaldata.js: longform, highlow, precip, shortcast
const vocal = evalBlock(path.join(webrootJs, 'utils', 'vocallocaldata.js'), [
    'longform', 'highlow', 'precip', 'shortcast'
]);

// 4. quebec-boundary.js: QUEBEC_BOUNDARY
const qb = evalBlock(path.join(webrootJs, 'quebec-boundary.js'), [
    'QUEBEC_BOUNDARY'
]);

// Normalize RAW_WEATHER_PHRASES (convert RegExp entries to { regex: true, pattern, flags, replacement } vs { regex: false, from, to })
const phrases = [];
for (const entry of (weather.RAW_WEATHER_PHRASES || [])) {
    if (!Array.isArray(entry) || entry.length < 2) continue;
    if (entry[0] instanceof RegExp) {
        phrases.push({ regex: true, pattern: entry[0].source, flags: entry[0].flags, to: String(entry[1]) });
    } else {
        phrases.push({ regex: false, from: String(entry[0]), to: String(entry[1]) });
    }
}
// Sort plain phrases longest-first so C++ can iterate directly
const plainPhrases = phrases.filter(p => !p.regex).sort((a, b) => b.from.length - a.from.length);
const regexPhrases = phrases.filter(p => p.regex);

function writeJson(filename, obj) {
    const p = path.join(outDir, filename);
    fs.writeFileSync(p, JSON.stringify(obj), 'utf8');
    console.log(`[extract] Wrote ${filename} (${(fs.statSync(p).size / 1024).toFixed(1)} KB)`);
}

writeJson('icon_maps.json', {
    codeToCurrent: extras.codeToCurrent || {},
    codetoFcst: extras.codetoFcst || {}
});
writeJson('warning_settings.json', {
    warningSettings: extras.warningSettings || {},
    alertNameFr: weather.ALERT_NAME_FR_MAP || {},
    alertAliases: weather.ALERT_TYPE_ALIASES || {},
    quebecAlertTypes: weather.QUEBEC_ALERT_TYPES || []
});
writeJson('eccc_stations.json', weather.ECCC_STATION_INDEX || []);
writeJson('vocallocal_data.json', {
    longform: vocal.longform || {},
    highlow: vocal.highlow || {},
    precip: vocal.precip || {},
    shortcast: vocal.shortcast || {}
});
writeJson('quebec_boundary.json', qb.QUEBEC_BOUNDARY || []);
writeJson('weather_phrases_fr.json', {
    plain: plainPhrases,
    regex: regexPhrases
});
console.log('[extract] Done! Counts:', {
    codeToCurrent: Object.keys(extras.codeToCurrent || {}).length,
    codetoFcst: Object.keys(extras.codetoFcst || {}).length,
    warningSettings: Object.keys(extras.warningSettings || {}).length,
    ecccStations: (weather.ECCC_STATION_INDEX || []).length,
    longform: Object.keys(vocal.longform || {}).length,
    highlow: Object.keys(vocal.highlow || {}).length,
    precip: Object.keys(vocal.precip || {}).length,
    shortcast: Object.keys(vocal.shortcast || {}).length,
    quebecRings: (qb.QUEBEC_BOUNDARY || []).length,
    plainPhrases: plainPhrases.length,
    regexPhrases: regexPhrases.length
});
