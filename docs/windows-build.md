# Building on Windows

MajulaRecomp's instructions (by hazevauks), as they were in its README. ds2-nx is built on Linux (`docs/linux-build.md`): these steps were
not tried again since.

Prerequisites on Windows: VS 2022 Build Tools (C++ workload; it brings CMake and Ninja), LLVM clang 20 in
`_tools\llvm` (or `DS2_LLVM`), Python 3.12 and Git. Everything runs from PowerShell, never from devkitPro's MSYS2 shell.

```powershell
# 1. Extract the ISO (read only) to assets\game_root and show the XEX header
python tools\extract_iso.py "<path>\Dark Souls II.iso"

# 2. The SDK's third-party sources and the code generator
python tools\fetch_thirdparty.py
powershell -File tools\win\run.ps1 out\host_configure.log "cmake -S sdk -B out/host -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_FLAGS=-march=x86-64-v2 -DCMAKE_CXX_FLAGS=-march=x86-64-v2"
powershell -File tools\win\run.ps1 out\host_build.log "cmake --build out/host --target rexglue"

# 3. Translate Default.xex to C++ (app\generated, ~350 MB; about 13 min on a 4-thread machine).
#    -Flavor optimised is the delivered code (app\perf_overrides.toml); without it you get the "classic" code.
powershell -File tools\codegen.ps1 -Flavor optimised

# 4. Checks after every codegen (they need out\default_image.bin: run step 3 once with
#    $env:REXGLUE_DUMP_IMAGE = "$PWD\out\default_image.bin")
python tools\switch_check.py
python tools\pointer_audit.py

# 5. PC build (39 min the first time on 4 threads; then only what changed) and a boot test
powershell -File tools/win/run.ps1 out/pc_configure.log "cmake --preset win-pc -S app"
powershell -File tools/win/run.ps1 out/pc_build.log "cmake --build out/pc -- -j4"
powershell -File tools/win/boot_test.ps1 -VideoAt 3 -VideoFrames 50 -VideoEvery 60
```

The boot test runs the game muted and minimised, records one frame a second and makes
`out/pc/captures/video_3s_sheet.png`. On a PC whose GPU has no Direct3D 12 (the development one, an Intel HD 4000),
set `$env:REX_D3D12_ADAPTER = '-2'` first to use Microsoft's software rasteriser (WARP).

### The native renderer on the PC (software Vulkan)

```powershell
# glslangValidator (once) and the shader library, made from the disc's files (~35 min on 4 threads)
powershell -File tools/win/build_glslang.ps1
python tools/extract_shaders.py                        # out/shaders_game: 1,409 containers
bash tools/build_shader_library.sh out/shaders_game    # out/shaders/ds2_shaders.mesp + .idx
copy out/shaders/ds2_shaders.mesp* out/pc/

# Run with the native renderer on lavapipe (Mesa in _tools/mesa; see docs/ds2-notes.md)
$icd = (Resolve-Path _tools/mesa/x64/lvp_icd.x86_64.json).Path
$env:VK_DRIVER_FILES = $icd; $env:VK_ICD_FILENAMES = $icd
$env:REX_DS2_RENDERER_NATIVE = 'true'
powershell -File tools/win/boot_test.ps1 -VideoAt 3 -VideoFrames 60 -VideoEvery 60 -Pad '16-16.6:a,30-30.6:start'
```

The library used in the tests also carries the containers the renderer rebuilds from Direct3D's immediate loads
(`$env:REX_DS2_SHADER_MISSES = 'shader_misses'` writes them to `out/pc/shader_misses/missing`; pass that folder as
the second argument of `build_shader_library.sh`). Tools it needs: DXC in `_tools/dxc` and the clang in
`_tools/llvm`. If the process crashes, `python tools/minidump_summary.py` tells which module it was in.

### The Switch build

```powershell
$env:NVK_SDK = '<the NVK SDK built from nfsmw-nx\'s Mesa>'
powershell -File tools\win\build_switch.ps1 -Jobs 4                          # out\nx\ds2.nro (everyday build)
powershell -File tools\win\build_switch_all.ps1 -Steps "1,2,3"              # everyday, PGO-instrumented, LTO + PGO
python tools\check_switch_build.py                                           # checks an NRO before it ships
powershell -File tools\win\package_switch.ps1 -IncludeGame -LooseGame        # the SD card folder, out\nx\sdcard
```

It follows [sa2-nx's docs/building.md](https://github.com/ChanseyIsTheBest/sa2-nx/blob/main/docs/building.md), with
`sa2` replaced by `ds2`; the details of this game are in [docs/ds2-notes.md](docs/ds2-notes.md).

## License

GPL-3.0, like the projects it comes from (see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).
Dark Souls II is the property of FromSoftware / Bandai Namco; this project distributes nothing from the game.
