#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"

# Ensure extracted JSON tables exist
if [[ ! -f "${SCRIPT_DIR}/data/icon_maps.json" ]]; then
    echo "[build] Extracting static lookup tables..."
    node "${SCRIPT_DIR}/scripts/extract-data.js"
fi

if command -v cmake >/dev/null 2>&1 && command -v g++ >/dev/null 2>&1; then
    echo "[build] Building with host C++ toolchain..."
    cmake -S "${SCRIPT_DIR}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release
    cmake --build "${BUILD_DIR}" -j"$(nproc)"
elif command -v flatpak >/dev/null 2>&1 && flatpak info org.freedesktop.Sdk//25.08 >/dev/null 2>&1; then
    echo "[build] Building inside Freedesktop SDK 25.08 (host-compatible native binary)..."
    flatpak run --filesystem=host --command=sh org.freedesktop.Sdk//25.08 -c "
        set -e
        cmake -S '${SCRIPT_DIR}' -B '${BUILD_DIR}' -DCMAKE_BUILD_TYPE=Release
        cmake --build '${BUILD_DIR}' -j\$(nproc)
    "
else
    echo "[build] ERROR: Neither host g++/cmake nor org.freedesktop.Sdk//25.08 found." >&2
    exit 1
fi

echo "[build] Verifying host dynamic library linkage..."
if ldd "${BUILD_DIR}/intellistar-gl" | grep -q "not found"; then
    echo "[build] WARNING: Missing host shared libraries:" >&2
    ldd "${BUILD_DIR}/intellistar-gl" | grep "not found" >&2
    exit 1
fi
echo "[build] SUCCESS: ${BUILD_DIR}/intellistar-gl"
ls -lh "${BUILD_DIR}/intellistar-gl"
