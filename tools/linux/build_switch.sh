#!/usr/bin/env bash
# The Switch NRO on Linux: the Linux side of tools/win/build_switch.ps1 (devkitA64 GCC + libnx in the devkitPro Docker
# image, Mesa's static NVK from NVK_SDK). Same options and build folders:
#
#   tools/linux/build_switch.sh [--reconfigure] [--pgo none|generate|use] [--lto] [--build-dir out/nx]
#                               [--no-nvk|--nvk] [--release-shaders|--built-in-shaders] [--no-game-data|--game-data]
#                               [--jobs N] [--lto-jobs N]
#   --no-game-data: the NRO to hand out (DS2_RENUT_NO_GAME_DATA): no game shader in it, the console makes them at the
#   first start (shader_install/ds2_install.cpp)
#
#   out/nx      the everyday build (no LTO, no PGO)      out/nx_pgo  the instrumented one (--pgo generate)
#   out/nx_rel  the optimised one (--lto and/or --pgo use)
# Switching the flags of one folder recompiles the whole game: each kind of build keeps its own folder. Unlike
# build_switch.ps1, every option stays as the folder had it when it is not given (out/nx_dk: --no-nvk once).
# The generated code must already exist (tools/linux/codegen.sh): a cross build cannot run rexglue. Renut's shader
# cache comes from the PC build (tools/linux/build_pc.sh, then tools/ds2_deko3d_shaders.sh).
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
cd "$ROOT"
RECONF=""; PGO="-"; LTO=""; BUILD=out/nx; NONVK=""; RELSH=""; NODATA=""; LTOJOBS="$JOBS"
while [ $# -gt 0 ]; do
  case "$1" in
    --reconfigure) RECONF=1;;
    --pgo) PGO="$2"; shift;;
    --lto) LTO=1;;
    --build-dir) BUILD="$2"; shift;;
    --no-nvk) NONVK=ON;;
    --nvk) NONVK=OFF;;
    --release-shaders) RELSH=ON;;
    --built-in-shaders) RELSH=OFF;;
    --no-game-data) NODATA=ON;;
    --game-data) NODATA=OFF;;
    --jobs) JOBS="$2"; shift;;
    --lto-jobs) LTOJOBS="$2"; shift;;
    *) echo "unknown option $1"; exit 2;;
  esac
  shift
done
case "$BUILD" in /*) ;; *) BUILD="$ROOT/$BUILD";; esac
[ -f app/generated/rexglue.cmake ] || { echo "no app/generated: run tools/linux/codegen.sh first"; exit 1; }
[ -f "$NVK_SDK/include/vulkan/vulkan.h" ] || { echo "no NVK SDK in $NVK_SDK (the headers are needed with --no-nvk too)"; exit 1; }
TOOLS="$ROOT/out/deko3d_tools_container"
[ -x "$TOOLS/uam-build/uam.exe" ] || { echo "no container tools: run tools/linux/setup_tools.sh"; exit 1; }

CONF=""
if [ -n "$RECONF" ] || [ ! -f "$BUILD/CMakeCache.txt" ]; then
  CONF="cmake -S '$ROOT/app' -B '$BUILD' -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE='$ROOT/tools/switch/cmake/switch-devkitA64.cmake' \
    -DREXGLUE_SWITCH_NVK_SDK='$NVK_SDK' -DDEVKITPRO=/opt/devkitpro -DGIT_EXECUTABLE=/bin/false \
    -DDS2_GLSLANG_VALIDATOR='$ROOT/out/glslang_container/StandAlone/glslangValidator' \
    -DBANJO_DEKO3D_SPIRV_CROSS='$TOOLS/spirv-cross-build/spirv-cross.exe' \
    -DBANJO_DEKO3D_UAM='$TOOLS/uam-build/uam.exe' && "
fi
OPTS="-DDS2_SWITCH_LTO_JOBS=$LTOJOBS"
[ -n "$NONVK" ] && OPTS="$OPTS -DREXGLUE_SWITCH_NO_NVK=$NONVK"
[ -n "$RELSH" ] && OPTS="$OPTS -DDS2_RENUT_RELEASE_SHADERS=$RELSH"
[ -n "$NODATA" ] && OPTS="$OPTS -DDS2_RENUT_NO_GAME_DATA=$NODATA"
[ "$PGO" != "-" ] && OPTS="$OPTS -DDS2_PGO=$([ "$PGO" = none ] || echo "$PGO")"
[ -n "$LTO" ] && OPTS="$OPTS -DDS2_SWITCH_LTO=ON"
# ds2-nx (2026-11-20): DS2_CMAKE_EXTRA="-DX=Y ..." in the environment for a measurement build's own options.
[ -n "${DS2_CMAKE_EXTRA:-}" ] && OPTS="$OPTS $DS2_CMAKE_EXTRA"
mkdir -p "$BUILD"
ds2_in_container "set -e; $CONF cmake '$BUILD' $OPTS > /dev/null && cmake --build '$BUILD' -j $JOBS"
# ds2-nx (2026-12-04): the builder's home folder (the account's name) taken out of the NRO: __FILE__ puts it there ~200 times, for the
# log lines. Replaced by as many characters, so nothing moves (no -ffile-prefix-map: it would rebuild everything).
python3 - "$HOME" "$BUILD"/*.nro <<'PYEOF'
import os, sys
home = os.fsencode(sys.argv[1].rstrip('/'))
user = os.path.basename(home)
blank = os.path.dirname(home) + b'/' + (b'builder' + b'_' * len(user))[:len(user)]
for path in sys.argv[2:]:
    data = open(path, 'rb').read()
    n = data.count(home + b'/')
    if n:
        data = data.replace(home + b'/', blank + b'/')
        with open(path + '.tmp', 'wb') as f:
            f.write(data)
        os.replace(path + '.tmp', path)
    print(f"{os.path.basename(path)}: the home folder replaced {n} times, {data.count(user)} left")
PYEOF
ls -la "$BUILD"/*.nro
