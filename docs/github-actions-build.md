# GitHub Actions: build the Switch NRO

The repository includes `.github/workflows/build-nro.yml`. Run it from **Actions → Build Nintendo Switch NRO → Run workflow**. The resulting `ds2.nro` is attached as the `ds2-nx-nro` artifact.

## Runner requirement

The workflow intentionally uses a provisioned self-hosted Linux runner with the labels:

- `self-hosted`
- `linux`
- `ds2-nx-switch`

A clean GitHub-hosted runner cannot build this project: the source archive does not contain the generated XEX recompilation (`app/generated`), the legally obtained game image needed to generate it, the containerized shader utilities, or the Switch Mesa/Vulkan SDK. The workflow checks these prerequisites and stops with a specific error instead of returning a misleading or incomplete NRO.

Provision the runner using the prerequisites and setup sequence in [`linux-build.md`](linux-build.md). Before running the workflow, place the generated/private build inputs outside the Actions workspace under `/opt/ds2-nx-build-inputs` (or change `DS2_PRIVATE_INPUTS_DIR` in the workflow): `app/generated/`, `out/deko3d_tools_container/`, and `out/glslang_container/`. This external location survives `actions/checkout` cleaning the workspace. In particular:

1. Install Docker, CMake, Ninja, Python 3 and the devkitPro `devkitA64` container environment.
2. Configure the runner work directory under `$HOME/workspace` (the build container mounts this tree). Set `NVK_SDK` in the runner service environment to the Switch Mesa SDK directory containing both `include/vulkan/vulkan.h` and `lib/libvulkan.a`.
3. Run `tools/linux/setup_tools.sh`, then copy `out/deko3d_tools_container/` and `out/glslang_container/` to the external runner input directory.
4. Generate `app/generated` from a legally obtained Scholar of the First Sin Xbox 360 `Default.xex` with `tools/linux/codegen.sh optimised`.
5. Copy `app/generated/` to `/opt/ds2-nx-build-inputs/app/generated/`. The workflow restores these generated/private inputs after checkout. The build uses `--no-game-data`, so the NRO does not embed game-derived shader data.

The workflow builds the **native Vulkan/NVK** NRO (`--nvk`), matching `ds2_renderer_native = true` in `app/ds2_switch.toml`, and omits Renut-bundled game shader data (`--no-game-data`). The user's game files and native shader package remain external. It does not publish game assets or SDK binaries.
