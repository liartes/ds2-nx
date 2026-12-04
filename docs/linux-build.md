# Building on Linux

The upstream tree builds on Windows (PowerShell, `tools/win`). `tools/linux` is the same pipeline on Linux, on the model
of operation-darkness-nx / torchlight-nx: clang-20 on the host, devkitPro's official Docker image (`devkitpro/devkita64`)
for the Switch, Mesa's NVK SDK built from nfsmw-nx's Mesa, DXC's Linux release. Started 2026-11-18.

## Prerequisites

- clang-20, CMake ≥ 3.25, Ninja, Python 3, Docker with `devkitpro/devkita64`, rsync and zstd.
- `~/workspace/_tools/dxc-1.8.2505.1` (Microsoft's Linux release of DXC) and `~/workspace/_tools/SPIRV-Cross`
  (tag vulkan-sdk-1.4.304.0; `setup_tools.sh` clones it when missing).
- `~/workspace/mesa-switch/nvk-sdk/opt/devkitpro/portlibs/switch` (its headers are needed with `--no-nvk` too).
- Your own disc images in `assets/` (Scholar of the First Sin, discs 1 and 2). Nothing from the game is committed.

Every path can be overridden from the environment (`tools/linux/env.sh`).

## Order of work

```sh
tools/linux/setup_tools.sh                      # once per machine: rexglue, DXC links, glslang, SPIRV-Cross, uam
                                                # (host copies, and copies built inside the container for the NRO)
python3 tools/extract_iso.py "assets/<disc 1>.iso"   # assets/game_root (Default.xex, capital D)
tools/linux/codegen.sh optimised                # app/generated (~350 MB), out/default_image.bin
tools/linux/dump_shaders.sh                     # out/renut_shader_dump: 1,484 containers (before the first PC build)
tools/linux/build_pc.sh                         # out/pc/ds2 (preset linux-pc), Renut's XenosRecomp
bash tools/ds2_deko3d_shaders.sh                # app/out/renut_switch: the deko3d shader package
tools/linux/build_switch.sh --no-nvk --build-dir out/nx_dk   # the deko3d NRO (options: --lto, --pgo, ...)
```

`tools/linux/ryzen.sh run '<command>'` pushes this tree to the build machine and runs a command there; `pull` brings
files back. `assets/`, `out/`, `app/out/` and `app/generated/` are never sent nor deleted there: each machine extracts
its own disc and keeps its own builds.

Measured on the build machine (12 cores, 30 GB): codegen 2 min 53 s, PC build 6 min 20 s, deko3d shader chain
3 min 27 s.

## Testing in Ryujinx

On the build machine (`tools/linux/ryujinx.sh`, run there; it needs `~/workspace/_tools/ryujinx/build` (banjo-nx's
fork), `dotnet10`, weston, xdotool and xwd):

```sh
python3 tools/install_dlc.py assets/disc2/content/0000000000000000/FFED2000/FFFFFFFF/<package>   # once, disc 2
FRESH=1 PAD='25:start,35:start,45:a,...' FENETRE='20 290 10' tools/linux/ryujinx.sh <name> 300 ['key = value' ...]
```

Results in `out/ryujinx/<name>/` (the game's logs, Ryujinx's log, window captures every `FENETRE` step). Ryujinx runs
from its own data folder (`~/ryujinx-instances/ds2`), so the other ports' emulated cards are not touched.

- **Without the firmware** in Ryujinx there is no shared font, and asking the pl service for one stops the emulator
  ("FontStandard ... system title not found"). The script then adds `ds2_system_font = false` (a key added for this:
  the trophy screen gets ImGui's font, the button pictures blank shoulder plates). With the firmware dumped from your
  console installed in the instance, the key is not added.
- **The Compatibility Pack** (disc 2) is copied into the card's `ds2/` content root at each run: without it the game
  stops at "the Compatibility Pack is missing" under the title.
- First runs (2026-11-18, the deko3d NRO of `out/nx_dk`): the title, the content check, New Game, the prologue video,
  then Things Betwixt in play, 60 fps in the emulator, no error. The PM4/NVK NRO (`out/nx`) runs too but draws black
  there.

## Notes

- `tools/switch_check.py` after an **optimised** codegen lists about 60 "wrong targets" whose case is
  `loc_F000000x`: those are the exit stubs of `tools/loop_locals.py` (they store the loop's locals and then jump to the
  real target), not wrong tables. Run it after a classic codegen for a clean count.
- `app/src/renut_engine/gpu/gpu.cmake`: on Linux DXC is called through `<build>/renut_gpu/dxc.sh` (from
  operation-darkness-nx), because `tools/deko3d_host_shader.py` takes `--dxc` as one path.
