#!/usr/bin/env bash
# The PC build on Linux (preset linux-pc: clang-20, RelWithDebInfo, Vulkan): out/pc/ds2. It runs the code generator
# again by itself when an input changes, builds Renut's XenosRecomp (out/pc/xenos_recomp) and the shader cache the
# Switch build takes from it (tools/renut_switch_shader_cache.py --pc out/pc).
#   JOBS=12 tools/linux/build_pc.sh [--reconfigure] [extra cmake -D options...]
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
cd "$ROOT"
[ -f app/generated/rexglue.cmake ] || { echo "no app/generated: run tools/linux/codegen.sh first"; exit 1; }
if [ "${1:-}" = "--reconfigure" ] || [ ! -f out/pc/CMakeCache.txt ]; then
  [ "${1:-}" = "--reconfigure" ] && shift
  cmake --preset linux-pc -S app -DDS2_GLSLANG_VALIDATOR="$ROOT/out/glslang/StandAlone/glslangValidator" "$@"
fi
cmake --build out/pc -j "$JOBS"
ls -la out/pc/ds2
