#!/usr/bin/env bash
set -euo pipefail

# Ultra-low-CPU native C++ OpenGL -> FFmpeg VAAPI (AMD VCN /dev/dri/renderD128) HLS Streamer
# Zero Chromium, zero Puppeteer, zero OBS Browser Source overhead!

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT="${PORT:-7070}"
WIDTH="${WIDTH:-1920}"
HEIGHT="${HEIGHT:-1080}"
FPS="${FPS:-60}"
BITRATE="${BITRATE:-8000k}"
HLS_DIR="${HLS_DIR:-/dev/shm/intelli-stream}"
BIN="${DIR}/native/build/intellistar-gl"

if [[ ! -x "$BIN" ]]; then
    bash "${DIR}/native/build.sh"
fi

mkdir -p "$HLS_DIR"

# Start API/TTS backend if needed
APP_PID=""
if ! curl -sf "http://127.0.0.1:${PORT}/api/health" >/dev/null 2>&1; then
    PORT="$PORT" node "${DIR}/app.js" &
    APP_PID=$!
    trap '[[ -n "$APP_PID" ]] && kill "$APP_PID" 2>/dev/null || true' EXIT
    sleep 1
fi

echo "[start-cpp-stream] Streaming ${WIDTH}x${HEIGHT}@${FPS}fps via VAAPI -> ${HLS_DIR}/index.m3u8"
"$BIN" --app-dir "$DIR" --api-url "http://127.0.0.1:${PORT}" \
    --width "$WIDTH" --height "$HEIGHT" --fps "$FPS" --pipe-raw-rgba | \
ffmpeg -y -hide_banner -loglevel warning \
    -f rawvideo -pixel_format rgba -video_size "${WIDTH}x${HEIGHT}" -framerate "$FPS" -i - \
    -vaapi_device /dev/dri/renderD128 \
    -vf "format=nv12,hwupload" \
    -c:v h264_vaapi -b:v "$BITRATE" -maxrate "$BITRATE" -bufsize "$BITRATE" -g "$((FPS * 2))" \
    -f hls -hls_time 4 -hls_list_size 8 -hls_flags delete_segments+temp_file+independent_segments \
    "${HLS_DIR}/index.m3u8"
