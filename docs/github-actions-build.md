# GitHub Actions NRO build

The `Build Nintendo Switch NRO` workflow runs on a GitHub-hosted Ubuntu runner and builds the
native Vulkan/NVK renderer. This matches `ds2_renderer_native = true` in
[`app/ds2_switch.toml`](../app/ds2_switch.toml). The build uses
`tools/linux/build_switch.sh --nvk --no-game-data`.

## Why a private input archive is required

A clean GitHub runner does not have the game's generated recompilation sources, the project-specific
container tools, or the Switch Mesa/NVK SDK. The workflow deliberately does not download or commit
game disc images, game data, or generated game-derived files.

Create a private `.tar.gz` archive from a machine where the Linux build prerequisites have already
been prepared. The archive must preserve these paths relative to its root:

- `app/generated/` (must include `rexglue.cmake`)
- `out/deko3d_tools_container/` (must include executable `uam-build/uam.exe`)
- `out/glslang_container/` (must include executable `StandAlone/glslangValidator`)
- `mesa-switch/nvk-sdk/opt/devkitpro/portlibs/switch/` (must include both `include/vulkan/vulkan.h` and `lib/libvulkan.a`)

For example, from the repository root on the prepared build machine:

```sh
tar -czf ds2-build-inputs.tar.gz \
  app/generated \
  out/deko3d_tools_container \
  out/glslang_container \
  -C "$HOME/workspace" mesa-switch/nvk-sdk/opt/devkitpro/portlibs/switch
```

Upload that archive to private storage that can serve a direct download using an HTTP bearer token.
Do not put the archive in this public repository or in a public release.

## Configure repository secrets

In **Settings → Secrets and variables → Actions**, add:

- `DS2_BUILD_INPUTS_URL`: direct download URL for the private archive.
- `DS2_BUILD_INPUTS_TOKEN`: bearer token accepted by that download URL.

The token is passed only to the download step and is not printed. Rotate it if it is ever exposed.

## Run the workflow

Open **Actions → Build Nintendo Switch NRO → Run workflow** on the
`ci/github-hosted-build` branch. The workflow validates the private inputs, builds
`out/nx_ci/ds2.nro`, and uploads it as the `ds2-nx-nro` artifact (retained for 30 days).

The workflow and setup instructions are committed on the feature branch. A successful NRO build
still depends on configuring the private archive secrets and supplying the complete archive. A
workflow run is the final build verification.
