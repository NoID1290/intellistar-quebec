#!/usr/bin/env bash
set -euo pipefail

# Native C++ SDL2/OpenGL -> NDI Bridge Broadcast Pipeline
# Zero Chromium, zero OBS, zero FFmpeg!
# Streams 1920x1080 RGBA (hardware AMD Radeon OpenGL) + 48kHz stereo PCM audio
# straight into bin/ndi-bridge as NDI source "IntelliSTAR".

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT="${PORT:-7070}"
NDI_NAME="${STREAM_NDI_NAME:-IntelliSTAR}"
WIDTH="${WIDTH:-1920}"
HEIGHT="${HEIGHT:-1080}"
FPS="${FPS:-30}"
AUDIO_PORT="${NDI_AUDIO_PORT:-18890}"
BIN="${DIR}/native/build/intellistar-gl"
BRIDGE="${DIR}/bin/ndi-bridge"

if [[ ! -x "$BIN" ]]; then
    bash "${DIR}/native/build.sh"
fi

if [[ ! -x "$BRIDGE" ]]; then
    echo "[start-cpp-ndi] ERROR: Missing ${BRIDGE}. Run: bash scripts/setup-ndi.sh" >&2
    exit 1
fi

# Auto-detect SteamOS Wayland/X11 session so hardware Radeon GPU works even over SSH/headless
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
if [[ -z "${WAYLAND_DISPLAY:-}" && -z "${DISPLAY:-}" ]]; then
    WAYLAND_SOCK=$(ls "${XDG_RUNTIME_DIR}"/wayland-* 2>/dev/null | grep -v '\.lock$' | head -n 1 || true)
    if [[ -n "$WAYLAND_SOCK" ]]; then
        export WAYLAND_DISPLAY="$(basename "$WAYLAND_SOCK")"
        export SDL_VIDEODRIVER="wayland"
    elif [[ -S /tmp/.X11-unix/X0 ]]; then
        export DISPLAY=":0"
    fi
fi

# Start Node API + TTS backend if port $PORT is not serving the real app (or is in standby)
APP_PID=""
HEALTH=$(curl -sf "http://127.0.0.1:${PORT}/api/health" 2>/dev/null || true)
if [[ -z "$HEALTH" || "$HEALTH" == *'"standby":true'* ]]; then
    echo "[start-cpp-ndi] Starting IntelliSTAR API & TTS server on port ${PORT}..."
    PORT="$PORT" node "${DIR}/app.js" &
    APP_PID=$!
    for _ in $(seq 1 30); do
        if curl -sf "http://127.0.0.1:${PORT}/api/health" | grep -q '"service":"intellistar"'; then
            break
        fi
        sleep 0.2
    done
fi

cleanup() {
    [[ -n "${APP_PID:-}" ]] && kill "$APP_PID" 2>/dev/null || true
}
trap cleanup EXIT

echo "[start-cpp-ndi] Starting Native C++ OpenGL -> NDI Bridge '${NDI_NAME}' (${WIDTH}x${HEIGHT}@${FPS}fps, UDP audio :${AUDIO_PORT})..."
"$BIN" \
    --app-dir "$DIR" \
    --api-url "http://127.0.0.1:${PORT}" \
    --width "$WIDTH" \
    --height "$HEIGHT" \
    --fps "$FPS" \
    --pipe-raw-rgba \
    --audio-udp-port "$AUDIO_PORT" \
    "$@" \
| "$BRIDGE" \
    --name "$NDI_NAME" \
    --width "$WIDTH" \
    --height "$HEIGHT" \
    --fps "$FPS" \
    --pixfmt rgbx \
    --audio-port "$AUDIO_PORT"
