#!/usr/bin/env bash
# The game's shader containers for Renut, before the first PC build (gpu.cmake reads out/renut_shader_dump; without it
# the build falls back to reNut's generic dump, which this game does not use):
#   1. tools/extract_shaders.py   shader/*.bnd, shader/Simple, font/ -> out/shaders_game ({vs,ps}_<xxh3>.bin)
#   2. tools/ds2_dump_shaders.py  those plus Direct3D's own containers in out/default_image.bin -> out/renut_shader_dump
# Needs assets/game_root (tools/extract_iso.py) and out/default_image.bin (tools/linux/codegen.sh).
#   tools/linux/dump_shaders.sh [--again]     --again: delete both folders first
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
cd "$ROOT"
[ -f out/default_image.bin ] || { echo "no out/default_image.bin: run tools/linux/codegen.sh first"; exit 1; }
[ "${1:-}" = "--again" ] && rm -rf out/shaders_game out/renut_shader_dump
export CXX="$DS2_CXX"   # tools/xxh3sum.cpp, built into out/tools on first use
"$PY" tools/extract_shaders.py --game assets/game_root --out out/shaders_game
"$PY" tools/ds2_dump_shaders.py --image out/default_image.bin --game-shaders out/shaders_game --out out/renut_shader_dump
echo "$(ls out/renut_shader_dump/*.bin | wc -l) containers in out/renut_shader_dump"
