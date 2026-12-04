#!/usr/bin/env bash
# Builds the host tools of the port on Linux, once per machine (the Linux side of tools/win/build_glslang.ps1,
# tools/deko3d_build_tools.sh and the DXC copy the Windows tree gets from sa2-nx):
#
#   out/host/...                         rexglue, the code generator (sdk/out/linux-amd64/rexglue)
#   app/thirdparty/reblue-XenosRecomp/thirdparty/dxc-bin/{bin,lib}/x64
#                                        links to DXC's Linux release (gpu.cmake looks for dxc-linux there)
#   out/glslang                          glslangValidator for the host (PC build)
#   out/deko3d_tools                     SPIRV-Cross and uam for the host (tools/deko3d_*.py)
#   out/deko3d_tools_container           the same three tools built inside the devkitPro container (its glibc is older
#   out/glslang_container                than the host's): the Switch build runs them from its custom commands
#
# Tool names keep Windows' .exe as links, which the CMake files and the Python tools look for.
#   tools/linux/setup_tools.sh [--no-container]
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
cd "$ROOT"
mkdir -p out

[ -d sdk/thirdparty/glslang ] || "$PY" -I tools/fetch_thirdparty.py
[ -x "$DXC_DIR/bin/dxc" ] || { echo "no DXC in $DXC_DIR (Microsoft's Linux release of DXC 1.8.2505)"; exit 1; }
[ -d "$SPIRV_CROSS_SRC" ] || git clone -q --depth 1 -b vulkan-sdk-1.4.304.0 \
  https://github.com/KhronosGroup/SPIRV-Cross "$SPIRV_CROSS_SRC"

echo "== rexglue"
[ -f out/host/CMakeCache.txt ] || cmake -S sdk -B out/host -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$DS2_CC" -DCMAKE_CXX_COMPILER="$DS2_CXX" \
  -DCMAKE_C_FLAGS=-march=x86-64-v2 -DCMAKE_CXX_FLAGS=-march=x86-64-v2 > out/host_configure.log
ninja -C out/host rexglue -j "$JOBS" > out/host_build.log

echo "== DXC links"
D=app/thirdparty/reblue-XenosRecomp/thirdparty/dxc-bin
mkdir -p "$D/bin/x64" "$D/lib/x64"
ln -sfn "$DXC_DIR/bin/dxc" "$D/bin/x64/dxc-linux"
for l in libdxcompiler.so libdxil.so; do ln -sfn "$DXC_DIR/lib/$l" "$D/lib/x64/$l"; done
# Not part of the repository (the Windows tree has its own copy from sa2-nx).
grep -qs '^/app/thirdparty/reblue-XenosRecomp/thirdparty/dxc-bin/' .git/info/exclude ||
  printf '/app/thirdparty/reblue-XenosRecomp/thirdparty/dxc-bin/bin/\n/app/thirdparty/reblue-XenosRecomp/thirdparty/dxc-bin/lib/\n' \
    >> .git/info/exclude

# $1 out dir of SPIRV-Cross and uam, $2 out dir of glslang, $3 C compiler, $4 C++ compiler
build_tools() {
  local out="$1" gl="$2" cc="$3" cxx="$4"
  mkdir -p "$out/spirv-cross-build" "$out/uam-build" "$gl"
  cmake -S "$SPIRV_CROSS_SRC" -B "$out/spirv-cross-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" -DSPIRV_CROSS_ENABLE_TESTS=OFF \
    -DSPIRV_CROSS_SHARED=OFF -DSPIRV_CROSS_ENABLE_C_API=OFF > "$out/spirv-cross-build/configure.log"
  ninja -C "$out/spirv-cross-build" spirv-cross > "$out/spirv-cross-build/build.log"
  cmake -S app/thirdparty/uam -B "$out/uam-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" > "$out/uam-build/configure.log"
  ninja -C "$out/uam-build" uam_tool > "$out/uam-build/build.log"
  ln -sfn spirv-cross "$out/spirv-cross-build/spirv-cross.exe"
  local u; u="$(find "$out/uam-build" -maxdepth 2 -type f -name uam -perm -u+x | head -1)"
  ln -sfn "$(realpath --relative-to="$out/uam-build" "$u")" "$out/uam-build/uam.exe"
  # glslangValidator, as tools/win/build_glslang.ps1 builds it.
  cmake -S sdk/thirdparty/glslang -B "$gl" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" -DENABLE_OPT=OFF -DGLSLANG_TESTS=OFF \
    -DENABLE_GLSLANG_BINARIES=ON -DENABLE_HLSL=OFF -DGLSLANG_ENABLE_INSTALL=OFF \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 > "$gl/configure.log"
  ninja -C "$gl" glslangValidator > "$gl/build.log"
  "$out/uam-build/uam.exe" --version
}

echo "== host SPIRV-Cross, uam, glslangValidator"
build_tools "$ROOT/out/deko3d_tools" "$ROOT/out/glslang" "$DS2_CC" "$DS2_CXX"

if [ "${1:-}" != "--no-container" ]; then
  echo "== the same in the devkitPro container"
  ds2_in_container "set -e; source tools/linux/env.sh; $(declare -f build_tools); \
    SPIRV_CROSS_SRC='$SPIRV_CROSS_SRC' build_tools '$ROOT/out/deko3d_tools_container' '$ROOT/out/glslang_container' gcc g++; \
    env LD_LIBRARY_PATH='$D/lib/x64' '$D/bin/x64/dxc-linux' --version | head -1"
fi
echo "tools ready"
