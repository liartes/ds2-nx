<p align=center><img src="app/icon.jpg" alt="" width=160></p>

<h1 align=center>ds2-nx</h1>

<p align=center><b>An unofficial, fan-made Nintendo Switch port of the Xbox 360 version of Dark Souls II: Scholar of the First Sin (2015).</b></p>

> [!IMPORTANT]
> ds2-nx is a free, non-commercial fan project. It is not affiliated with, endorsed by or supported by FromSoftware, Bandai Namco,
> Microsoft or Nintendo. It contains no game files: it runs only with your own copy of the game. Please don't ask the game's
> publishers for help with it.

It's not an emulator. The PowerPC code of the game's `Default.xex` is statically recompiled to C++ with
[ReXGlue](https://github.com/rexglue/rexglue-sdk) and compiled for the Switch. The game is drawn by
[reNut](https://github.com/masterspike52/reNut)'s Direct3D-level renderer on deko3d, the Switch's native graphics API.

ds2-nx is based on [MajulaRecomp](https://github.com/hazevauks/MajulaRecomp) by hazevauks, who brought the game to the Switch first.

> [!NOTE]
> You need your own copy of **Dark Souls II: Scholar of the First Sin for Xbox 360**: disc images (ISO) made from its two discs.
> The original Dark Souls II (2014) and the versions for other consoles or the PC do not work.

## What you need

- A Nintendo Switch running custom firmware ([Atmosphère](https://github.com/Atmosphere-NX/Atmosphere)).
- The disc images of the game's two discs, made from your own discs. Disc 2 has the Compatibility Pack, with the areas of the three
  DLCs: the game does not go past its title screen without it.
- About 7 GB free on the SD card. FAT32 and exFAT both work: no file is larger than 4 GB.
- [Python 3](https://www.python.org) on your computer, to extract the files from the disc images.
- [Sphaira](https://github.com/ITotalJustice/sphaira), to create a Home menu icon (a **39-bit** forwarder) for the game.

## How to install

1. Extract `ds2-nx-<version>.zip` to the root of your SD card. You get `sdmc:/switch/ds2-nx/ds2.nro`.
2. Get this repository on your computer (**Code**, then **Download ZIP**, then extract the ZIP) and open a terminal in its folder, the one
   that contains `tools`. On Windows: open the folder in the Explorer, type `cmd` in the address bar and press Enter. The commands below
   are for this terminal, not for the Python window (`>>>`) or IDLE, which answer `SyntaxError: invalid syntax`. **On Windows, write
   `py -3` instead of `python3`.**

   Extract disc 1, with the path of your own disc image:

   ```sh
   python3 tools/extract_iso.py "disc 1.iso"
   ```

   Copy the folder `assets/game_root` to `sdmc:/switch/ds2-nx/game_root`.
3. Extract disc 2, then its Compatibility Pack. It is the only file in the folder `FFFFFFFF`: write its name instead of `FILE_NAME`.

   ```sh
   python3 tools/extract_iso.py "disc 2.iso" -o assets/disc2
   python3 tools/install_dlc.py "assets/disc2/content/0000000000000000/FFED2000/FFFFFFFF/FILE_NAME"
   ```

   Copy **what is in** `assets/dlc_content` (a folder `0000000000000000`) to `sdmc:/switch/ds2-nx/ds2/`.
4. In Sphaira, select `ds2.nro` and choose **Install Forwarder**, then start the game from its Home menu icon. The forwarder must be a
   **39-bit** one (the size of its address space).

On the first launch, the console checks that your game files are the same as on the discs, then prepares the game's shaders, behind a
progress bar. The files take about two minutes and the shaders about nine, once; a part of it can come back after an update. Please do not turn the console off meanwhile.

Your folder then looks like this:

```text
/switch/ds2-nx/
  ds2.nro
  ds2.toml                    (your own settings, optional: written at the first start)
  game_root/                  (disc 1's files)
  ds2/                        (the Compatibility Pack, your saves and your achievements)
  deko3d_shaders.bin, ...     (the prepared shaders)
  files_checked.txt           (the game files found right)
  logs/                       (log files)
```

**Updating:** replace `ds2.nro` with the new one. Your game files, saves and settings stay where they are.

## Performance

The game was tested intensively **in handheld mode**, with these clocks:

| CPU | GPU | RAM |
|---|---|---|
| 1020 MHz | 460 MHz | 2400 MHz |

In these conditions it holds a **stable 30 frames a second**, the frame rate it aims at. The CPU and GPU clocks are the console's own; the RAM's is an
overclock (for example with sys-clk-OC), which is your choice.

The game is drawn at 720p, and goes down to 540p, then 480p, while the console does not keep up.

## Playing

- The button pictures are redrawn in the Nintendo style, from the game's own art.
- The game uses your console's language when it has it. To choose it yourself, set `user_language = N` in `ds2.toml`: 1 English,
  2 Japanese, 3 German, 4 French, 5 Spanish, 6 Italian, 7 Korean, 8 Chinese (traditional), 9 Portuguese, 11 Polish, 12 Russian.
- Every controller plays the one player: the Joy-Cons and a Bluetooth controller can be used together. The port has no online play; at the title
  the game says that no Ethernet cable is connected: press OK.
- **The sticks move smoothly in every direction.** In the original game the camera and the character stick to eight directions: its dead zone is
  square and large. The port has the "Dark Souls II Deadzone Fix" that MTaye made for the PC version. To get the original game's behaviour back, set
  both of these keys to 0 in `ds2.toml` (without a `#` before them):

  ```toml
  input_stick_deadzone = 0        # 15 with the fix
  input_stick_anti_deadzone = 0   # 36 with the fix
  ```
- There is no online play.

| Buttons | |
|---|---|
| **L + Minus** | the trophies (the game's achievements, kept on the SD card) |
| **R + Minus** | the frame rate and timings |

## Settings

Everything has its value in the game already: `ds2.toml` is optional. The game writes one at its first start, with the settings you may want to change
and what each does, all of them behind a `#`. Take the `#` off the start of a line to use it. [app/ds2_switch.toml](app/ds2_switch.toml) has all the settings
built into the game.

## Something is wrong?

- **A message about the game files at the start:** it says which are missing, and the folder they go to. Follow the steps of [How to install](#how-to-install).
- **"Some game files are not the same as on the discs":** copy the files it names to the SD card again. If the message comes back, extract them
  again from your disc image, or test the SD card. The check is done once; to have it done again, delete `files_checked.txt`, next to `ds2.nro`.
  If your discs are another edition and the game runs well, `ds2_verify_files = false` in `ds2.toml` stops the check.
- **The game closes right after it starts, with no message** (versions before 0.0.4): the game files are missing or in the wrong place. Check that
  `sdmc:/switch/ds2-nx/game_root/Default.xex` exists.

Open an issue with: what happened and where in the game, your ds2-nx version, your console's model, and these files:

- the newest file of `sdmc:/switch/ds2-nx/logs/` (with `log_level = "info"` in `ds2.toml` if you can make it happen again);
- if the game closed or froze: `sdmc:/switch/ds2-nx/logs/rex/rex_crash.log` or `rex_hang.log`, whichever is there. They say where it
  happened, and the first file does not.

Please never attach game files.

## Building it

[docs/linux-build.md](docs/linux-build.md) has the steps on Linux; [docs/windows-build.md](docs/windows-build.md), MajulaRecomp's on Windows. You
need your own disc images: nothing from the game, nor the code made from it, is in this repository.

```text
app/      the application: the code generator's configuration and corrections, the renderer, this game's own sources
sdk/      ReXGlue SDK (sa2-nx's fork): the Xbox 360 runtime in C++, the code generator, the Horizon layer
shaders/  XenosRecomp and the shader library tools
tools/    extraction, analysis of the generated code, build scripts and measurement
patches/  the changes made to third-party code
docs/     technical notes
```

## Credits

- [MajulaRecomp](https://github.com/hazevauks/MajulaRecomp) by hazevauks: the port ds2-nx is based on.
- [ReXGlue](https://github.com/rexglue/rexglue-sdk) by Tom Clay, and [Xenia](https://xenia.jp), which it comes from.
- [reNut](https://github.com/masterspike52/reNut) by masterspike52, [plume](https://github.com/renderbag/plume) by renderbag,
  [XenosRecomp](https://github.com/hedge-dev/XenosRecomp) by hedge-dev, [uam](https://github.com/devkitPro/uam) by fincs, and Mesa.
- The ports this one takes from: [sa2-nx](https://github.com/ChanseyIsTheBest/sa2-nx), banjo-nx,
  [futari-nx](https://github.com/ChanseyIsTheBest/futari-nx) and
  [renut_nx_ultimate_base](https://github.com/ChanseyIsTheBest/renut_nx_ultimate_base) by ChanseyIsTheBest,
  [nfsmw-nx](https://github.com/StevensND/nfsmw-nx) by StevensND, [masseffect-nx](https://github.com/nebadasSwifty/masseffect-nx) by
  NebadasSwifty, [usf4-nx](https://github.com/Thorhax/usf4-nx) by Thorhax, SwitchWakerHD,
  [operation-darkness-nx](https://github.com/liartes/operation-darkness-nx) and [torchlight-nx](https://github.com/liartes/torchlight-nx).
- The "Dark Souls II Deadzone Fix" by MTaye, made with Durazno: the sticks.

[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) has the whole list: what comes from where, and under which license.

## License

GPL-3.0 ([LICENSE](LICENSE)), except for the parts that keep their own license (`sdk/`: BSD-3-Clause, `shaders/`: MIT, and the others in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

Dark Souls is a trademark of its owners. The game's name is used here only to say what this port is for.
