#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MPV_DIR="${MPV_CONFIG_DIR:-$HOME/.config/mpv}"

echo "Building fastthumb..."
cmake -S "$ROOT" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$ROOT/build" --config Release

mkdir -p "$MPV_DIR/fastthumb" "$MPV_DIR/scripts" "$MPV_DIR/script-opts" "$HOME/.local/bin"
cp "$ROOT/build/fastthumb" "$MPV_DIR/fastthumb/fastthumb"
cp "$ROOT/build/fastthumb" "$HOME/.local/bin/fastthumb"
cp "$ROOT/mpv/scripts/thumbfast.lua" "$MPV_DIR/scripts/thumbfast.lua"
cp "$ROOT/mpv/scripts/mpv_opt.lua" "$MPV_DIR/scripts/mpv_opt.lua"
[ -f "$MPV_DIR/script-opts/thumbfast.conf" ] || cp "$ROOT/mpv/script-opts/thumbfast.conf" "$MPV_DIR/script-opts/thumbfast.conf"
[ -f "$MPV_DIR/script-opts/mpv_opt.conf" ] || cp "$ROOT/mpv/script-opts/mpv_opt.conf" "$MPV_DIR/script-opts/mpv_opt.conf"

echo "Installed fastthumb + mpv scripts into $MPV_DIR"
