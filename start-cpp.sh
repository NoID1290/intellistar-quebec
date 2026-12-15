#!/usr/bin/env bash
set -euo pipefail

# Launch IntelliSTAR Native C++ SDL2/OpenGL Renderer + Node REST API/TTS Backend
# Keeps 100% of APIs (/api/config, /api/tts, /api/alert, /api/message, /api/forecast, launcher)
# while replacing Chromium/JS rendering with native C++ SDL2 + OpenGL 3.3 Core.

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT="${PORT:-7070}"
BIN="${DIR}/native/build/intellistar-gl"

if [[ ! -x "$BIN" ]]; then
    echo "[start-cpp] Building native C++ renderer first..."
    bash "${DIR}/native/build.sh"
fi

# Start Node API + TTS server if not already listening on $PORT
APP_PID=""
if ! curl -sf "http://127.0.0.1:${PORT}/api/health" >/dev/null 2>&1; then
    echo "[start-cpp] Starting IntelliSTAR API & TTS server on port ${PORT}..."
    PORT="$PORT" node "${DIR}/app.js" &
    APP_PID=$!
    trap '[[ -n "$APP_PID" ]] && kill "$APP_PID" 2>/dev/null || true' EXIT
    for _ in $(seq 1 30); do
        if curl -sf "http://127.0.0.1:${PORT}/api/health" >/dev/null 2>&1; then
            break
        fi
        sleep 0.2
    done
else
    echo "[start-cpp] Reusing existing IntelliSTAR API server on port ${PORT}"
fi

echo "[start-cpp] Launching native C++ OpenGL renderer..."
exec "$BIN" --app-dir "$DIR" --api-url "http://127.0.0.1:${PORT}" "$@"
