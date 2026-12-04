# Linux build environment of the port (sourced by the other tools/linux scripts; the Linux side of tools/win/env.ps1).
# Same layout as operation-darkness-nx / torchlight-nx: clang-20 on the host, devkitPro in its official Docker image,
# Mesa's NVK SDK built from nfsmw-nx's Mesa (~/workspace/mesa-switch), DXC's Linux release in ~/workspace/_tools.
#
# Overrides (environment): DS2_TOOLS, NVK_SDK, DS2_DOCKER_IMAGE, DS2_CC, DS2_CXX, DS2_PYTHON, JOBS.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
DS2_TOOLS="${DS2_TOOLS:-$HOME/workspace/_tools}"
NVK_SDK="${NVK_SDK:-$HOME/workspace/mesa-switch/nvk-sdk/opt/devkitpro/portlibs/switch}"
DS2_DOCKER_IMAGE="${DS2_DOCKER_IMAGE:-devkitpro/devkita64}"
DS2_CC="${DS2_CC:-clang-20}"
DS2_CXX="${DS2_CXX:-clang++-20}"
PY="${DS2_PYTHON:-python3}"
DXC_DIR="${DXC_DIR:-$DS2_TOOLS/dxc-1.8.2505.1}"
SPIRV_CROSS_SRC="${SPIRV_CROSS_SRC:-$DS2_TOOLS/SPIRV-Cross}"
JOBS="${JOBS:-$(nproc)}"
export ZSTD="${ZSTD:-$(command -v zstd || true)}"

# Runs a command inside the devkitPro container, as this user, with ~/workspace mounted at the same path (the build
# directories hold absolute paths, so the host and the container must see the tree at the same place).
ds2_in_container() {
  docker run --rm -u "$(id -u):$(id -g)" -e HOME="$HOME" -e DEVKITPRO=/opt/devkitpro \
    -v "$HOME/workspace:$HOME/workspace" -w "$ROOT" "$DS2_DOCKER_IMAGE" bash -c "$*"
}
