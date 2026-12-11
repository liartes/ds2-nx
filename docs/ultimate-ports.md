# Fixes and speed-ups taken from other ports (renut_nx_ultimate_base, operation-darkness-nx, torchlight-nx)

Started 2026-11-18. Majula's Renut is sa2-nx 1.0.3.1's (2026-10-22) with sa2-nx 1.0.4's round and this port's own work;
renut_nx_ultimate_base is katamari-nx 1.0.1 (banjo-nx's Renut of 2026-10-30) with 185 ports. The two renderers have
grown 28,000 lines apart since banjo-nx, so the base is not merged whole: each item is taken on its own, from the
nearest tree that has it. operation-darkness-nx-renut imported the same sa2-nx 1.0.3.1 Renut and the same sa2-nx SDK
(fdd6f14): what it took and measured on its console comes over almost as it is.

Each batch is checked in Ryujinx with `tools/linux/ryujinx_smoke.sh` (title, New Game, Things Betwixt in play, a walk
out of the starting circle) against the run before it: the same pictures, no error. Ryujinx does not measure the GPU
(its timestamps are zero): every speed claim below is the source port's, not measured here, until a console run.

## Console measurements

Driven over the network (tools/switch_remote.py: the "Dark Souls II" forwarder launched from HOME, the pad from
`ds2_input_script` in ds2.toml, a screenshot every 15 s, the logs fetched by ftp; tools/linux/profile_summary.py).

| Run | NRO | Where | fps | GPU ms | game thread ms | render thread ms | limit |
|---|---|---|---|---|---|---|---|
| ref1, 2026-11-18 18:30 | batches 1 + 2 (f80f6aa), deko3d, 720p, handheld (GPU 460.8 MHz) | Things Betwixt in play, 200-466 s (start, then the walk into the grass) | 24.2 | 40.7 | 34.4 | 11.6 | GPU |

| ro1, 2026-11-18 19:56 | batch 3 (b19f4a7): depth resolves left out for draws and clears that do not write depth | the same path, 200-458 s | 25.1 | 39.7 | 33.7 | 11.0 | GPU |
| dyn1, 2026-11-18 21:02 | batch 4 (56cd023), `ds2_render_dynamic = true` | the same path, 205-436 s | 33.6-34.8 | 28.5-29.5 | 26-28 | 11-13 | GPU at 540p |
| fix720, 2026-11-18 21:11 | batch 4, 720p fixed (the package without scale1) | the same path, 227-437 s | 24.6-26.0 | 38.2-40.4 | 33-35 | 11 | GPU |
| prof1, 2026-11-18 18:49 | the same, with `renut_gpu_profile = 10`, `banjo_renut_diag_gpu_shaders = true` | the same path, 220-457 s | 24.5 | 40.6 | 34.5 | 10.7 | GPU |

**Where the GPU goes in Things Betwixt** (prof1, 39.8 ms a frame over 63 frames, 1280x720; the timestamps' own cost is
small: the same fps as ref1):

| ms a frame | what | draws a frame |
|---|---|---|
| 5.43 | PS 28B29B32DFAC8DA1, 1280x720 colour + depth | 4 |
| 5.18 | PS 3C14B756C88A2B7F | 25 |
| 3.60 | depth resolves (about 3 a frame still drawn: the hand-over spared 5,271 in 10 s, 753 drawn after all) | |
| 3.05 | PS 92A0EF66C5CD716D | 25 |
| 2.17 | PS 834CBAB3FA841A50 | 4 |
| 1.69 | PS 6EC425277991D044 | 3 |
| 1.63 | PS 0924A1653A86CC29, blended | 1 |
| 1.41 | PS 84DA7252E2E1C99F | 1 |
| 1.33 | PS 18FA35A38C7BC7D5 | 7 |
| 1.25 | colour resolves | |
| 1.25 | PS FA107287E1D18229, colour only | 1 |
| 0.78 | 7e3 code views | |
| 0.73 | present and overlays | |
| ~10.3 | about 50 other pixel shaders under 0.75 ms each | |

Eight pixel shaders are 22 ms of the 40; the resolves (depth, colour, 7e3 views) 5.6 ms. The shadow map (800x800,
28 draws) is 0.14 ms: not a target here.

For comparison, upstream's docs/roadmap.md (Things Betwixt, 2026-10-30, before its builds 32-33): 21.8 fps, GPU 45.5 ms,
game thread 39 ms. Not the same session, scene or code (upstream's resolves-as-swaps and HDR copy came after that
measurement): no gain is claimed from it. The goal (30 fps) needs both the GPU and the game thread under 33.3 ms.

## Already in Majula before this work (no change needed)

- Critical sections with the owner from the KPCR, raw exports (sa2-nx's second CPU round; the base's
  `kernel_critsec_pcr_owner`).
- POSIX atomics inline with `__atomic` and no trailing barrier (sasrt-nx through sa2-nx).
- NEON forms of vperm and the 16-bit shifts (sa2-nx 1.0.4; operation-darkness-nx has its own).
- The guest core layout applied at each thread's next wait (sa2-nx; the base's port 103).
- The handheld GPU profile at 460.8 MHz (`ds2_gpu_boost`, torchlight-nx's finding 1.8).
- No global lock around `mfmsr` / `mtmsrd` (torchlight-nx's finding 1.4): the generator leaves them as comments.
- The render queue as a lock-free ring (sa2-nx 1.0.4; the base's port 105).

## Batch 1: SDK (2026-11-18)

| Item | From | Key | Ryujinx |
|---|---|---|---|
| InputSystem under one lock (corrupted heap when two game threads read the pads) | operation-darkness-nx; base port 46 | none | ok |
| The game's memory window aligned on 2 MB (it was never in 2 MB blocks: TLB misses +60/+76 ns -> ~0, +5 to +13 % fps on OD's console) | torchlight-nx, operation-darkness-nx | none | ok |
| AllocRange's top-down search skips full groups of 64 pages (0.344 -> 0.042 ms an allocation on OD's console) | torchlight-nx 1.0.5, operation-darkness-nx; base port 56 has mk9-nx's form | `heap_alloc_range_fast` (on), `heap_alloc_range_verify` (diagnostic) | ok, verify: 0 different |
| BaseHeap::Protect takes the old protection from the page table on Linux too (no /proc/self/maps read: PC only) | operation-darkness-nx | none | PC build ok |
| The guest clock with clock_no_scaling as a fixed-point multiply instead of a 64-bit division | operation-darkness-nx | none | ok |

Not taken from operation-darkness-nx's SDK patch: its keyboard (Majula has its own), the four-core mode and the
Audio Worker on core 3 (renut-nx's; a later batch), `od_coeur_dessin`, the stack sampler's pause, `OdFinRegion`,
`non_volatile_vectors_as_local`, CG-13. Kept for the shader work: `REXGLUE_GLSLANG_HLSL` (glslang with HLSL and
SPIRV-Tools for the console's own shader translation).

## Batch 2: renderer (2026-11-18)

| Item | From | Key | Ryujinx |
|---|---|---|---|
| The game's gamma ramp copied to its texture when it changes (and the first 300 frames), not every frame: a full GPU barrier before the copy and another with an L2 invalidate after it, right before the scan-out | rr6-nx / kameo-nx through operation-darkness-nx e882a6e | `banjo_renut_gamma_upload_once` (on) | ok |

Checked in operation-darkness-nx's renderer commits and not taken, because Majula already has its own form from
sa2-nx 1.0.4: the colour resolve hand-over (`ds2_renut_colour_handover`; OD's `banjo_deko3d_color_handover` is
another implementation, off on OD's console for artefacts at fades), the depth hand-over (`banjo_deko3d_depth_handover`;
OD's read-only variant gained nothing in its game), the delta chain's chunk masks and prefetch
(`ds2_renut_setter_marks`, `PrefetchChainNext`), the NEON line compare (`ds2_renut_neon_compare`) and the lock-free
render queue. Maxwell's tiled cache (`sasrt_gpu_tiled_cache`): slower on OD's console, not taken.

## Batch 3: depth resolves left out for draws and clears that do not write depth (2026-11-18)

The console profile (prof1) put 3.6 ms a frame in depth resolves. A diagnostic (`CountMaterialiseWhy`, the
"drawn after all because" line of the 10 s report) showed in Ryujinx that every resolve drawn after all was drawn
because the resolved depth target was bound again: by draws that only test depth (taken from operation-darkness-nx),
then, once those were left out, by a **colour-only clear** of the 640x360 target with that depth target bound (four a
frame: flags 0xf, no depth or stencil). Both now leave the resolve in the target's image.

| Item | From | Key | Ryujinx |
|---|---|---|---|
| A draw that writes neither depth nor stencil leaves a depth resolve left in its target; it may sample it from there; the target stays in the read layout | banjo-nx / kameo-nx through rr6-nx and operation-darkness-nx e882a6e | `banjo_deko3d_depth_handover_readonly`, `_sampled`, `banjo_deko3d_depth_read_layout` (on) | ok |
| A clear of colour only binds the depth target as such a draw does | this port (the same rule) | under `banjo_deko3d_depth_handover_readonly` | ok |

Ryujinx, Things Betwixt: resolves drawn after all 2,400 -> 1,198 every 10 s (the rest: before draws that write
depth, which need the copy); the pictures within the run-to-run difference (PSNR 31.5 dB against the previous build,
28.7 dB between two runs of the same build; the difference images show the same animation and nothing else).
Console (ro1 against ref1, the same path and pad script; GPU time is steady to ±0.02 ms within a stretch, so the
difference is the build's): depth resolves drawn about 3 -> 1 a frame (753 -> 260 every 10 s);

| stretch | ref1 GPU ms (fps) | ro1 GPU ms (fps) | change |
|---|---|---|---|
| the starting circle, 226-336 s | 41.16 (24.2) | 40.31 (24.7), 2 % more draws | -0.85 ms |
| the walk into the grass, 376-456 s | 39.46 (25.2) | 38.22 (26.0), 5 % more draws | -1.24 ms |

## Batch 4: the dynamic render height (2026-11-18)

The profile says the heaviest shaders cost by the pixel (docs above): the number of pixels is the lever, as
operation-darkness-nx found for its own game (its e3453d6 and later: 720 / 540 / 480 / 360 by the GPU time).

- **The GLSL package without `scale1` and `fragscale`** (tools/ds2_deko3d_shaders.sh, `DS2_DEKO3D_PASSES` to choose):
  with them every shader assumes 1x and `deko3d::PackageScales` keeps the game at 1280x720 whatever the height asked
  for. 60 of the 1,484 shaders read the scale code. Its cost at 720p: to measure on the console.
- **The governor** (`app/src/me/ds2_render_mode.cpp`, operation-darkness-nx's rules with the target frame rate as a
  key, here 30 instead of its 60): `ds2_render_dynamic` (off by default until measured), `ds2_render_dynamic_fps` (30),
  `ds2_render_height_dynamic` (540), `ds2_render_height_dynamic_min` (0: none; 480 possible),
  `ds2_render_dynamic_test_s` (cycles the steps for tests). Renut's `CollectGpuTime` feeds it, `LatchResolutionScale`
  takes its height when lower.
- **540p fixed in Ryujinx** (`ds2_render_height_docked = 540`: Ryujinx runs docked): 960x540 drawn right through the
  title, New Game, the save's creation (where upstream noted a 540p crash on the PC in 2014's build) and Things
  Betwixt; no error. A first run ended in a host Vulkan out-of-memory after 2.5 min (RADV, 4 MB refused): not seen
  again in two more runs at 720p and 540p with the same build; noted.
- **Console, dyn1**: one step down at the first frames of play ("GPU overloaded (23.6 frames/s, GPU busy 99 %, 42.0
  ms a frame at 720p): 540p"), then 540p to the end (the GPU time at 540p scaled to 720p never fits 80 % of 33 ms).
  The starting circle 24.7 -> 33.6 fps (GPU 40.3 -> 29.5 ms), the grass 26.0 -> 34.4-34.8 fps (38.2 -> 28.5 ms). The
  GPU time falls by only 27 % for 44 % fewer pixels: about 15 ms a frame do not scale with the render height (vertex
  work, fixed-size targets, resolves): the next target.
- **The package without scale1 at 720p (fix720 against ro1)**: +0.13 ms of GPU in the starting circle (40.31 ->
  40.44), nothing in the grass (38.22 both).
- **Delivered on**: `ds2_render_dynamic = true` in app/ds2_switch.toml (the key's default stays false).
- **The governor's steps live in Ryujinx** (`ds2_render_dynamic_test_s = 20`, 720 / 540 / 480): 18 changes at the
  next frame through the whole path, no error, no picture fault in the captures.

## Assessed and left for later

- **LZ4-packed game files** (base port 61): a sample of 256 KB blocks of GameData1/2.bdt compresses to 90-93 % with
  zstd -1 (LZ4 does less): the archives are already compressed. About 250 MB of 5 GB, for a decompression at every
  load. Low priority.

## 2026-11-25: the base again, ports 153-283, and its media guide

A read-only clone of github ChanseyIsTheBest/renut_nx_ultimate_base (07d61ae8 of 2026-11-25, in a session scratchpad):
283 ports, against 152 when this file was last brought up to date (the GLSL / post-codegen rounds of 2026-11-20 read
7c24c4b5). None of the keys of ports 153-283 is in this tree (our Renut is sa2-nx 1.0.3.1's, taken item by item). What
fits this game now (game thread 29 ms the limit, GPU 19.7 ms at 540p / 27.7 at 720p, render thread 13.5 ms):

- **Worth a try, GPU / pacing at 720p:** 257 (a resolve destination made again at a dynamic resolution step keeps its
  content: our steps cost about a second of 50 ms frames, docs/linux-build.md 2026-11-23), 171 (large texture levels
  untiled by the render thread and two helpers: the loads' hitches), 253 / 274 / 277 (the DKSH variant cache's generic
  variants and index), 279 / 281 (the colour hand-over's two destinations; we have the hand-over, ds2_renut_colour_handover_draws).
- **Stability, cheap:** 157 (a full GPFIFO ring's timeout sent again in halves: Blur's map-load abort), 282 (a refused
  GPU pin or mapping tried again, deko3d's aborts reported), 283 (audout's refused buffers appended again: our
  switch_audio_system.cpp loses them, though no log of ours shows a refusal), 201 (EnqueueApc / spin lock on a
  host thread), 203 (a file's delete flag acted on after its handle closes: our logs show NtSetInformationFile's
  deleting flag at each start), 193 (a toml that does not parse is reported instead of silently ignored).
- **Kernel:** 192 (`thread_semaphore_wake_one`: one notify per count released): the parallel-for's semaphores, our
  lead 11; to measure with the census.
- **Not for now:** the render thread's micro rounds (236-249, 260: the render thread is not the limit), the game menu
  (177-182, 189, 227), XAM / input items for games with name screens or multiplayer (210, 215-217, 220), the Sims 3 /
  Sonic 4 / Katamari fixes (191, 202-207, 252, 268, 280), memory governor / sbrk (270-273: no memory exhaustion seen;
  the 3,089 / 3,189 MB "process" figure is libnx's whole-heap reservation, 2,957 MB of heap free at the start), the
  file handle park (218: all opens of a 6-15 min session cost 0.6 s), the media formats (259, 264-266, 278: below).

**The media guide (docs/media-compression.md there) for this game.** The disc's 5.9 GB: GameData1/2.bdt 5,054 MB
(zlib level 1 on 32 slices of 1 MiB: 90.0 % and 93.8 %: their entries are DCX, already compressed), 71 FMOD .fsb
sound banks 471 MB (XMA; 89-95 % with zlib), movie/prologue.wmv 298 MB (98.6 %), the rest 70 MB. What it could save:
- packing the .bdt with LZ4 / ZXC: 6-10 % (300-500 MB) at a decompression on every streamed read: not worth it;
- prologue.wmv to H.265 at the other ports' 34-39 %: about 190 MB; it needs the XDK WMV9 wrapper's hooks at this game's
  addresses (the same library as Culdcept / N&B / Viva), nxvideo / NVDEC, the movie's ASF rewritten by the installer;
  the game's own decoder took ~97 % of a core in Culdcept: the prologue is decoded by the recompiled code here too
  (ds2-notes.md), so FFmpeg's WMV3 (bit-identical there) alone could lighten the prologue without any re-encoding;
- the .fsb banks' XMA to Opus (`.xmop`, 30-70 % in the other ports): 150-300 MB, a new FMOD FSB4 parser in the
  installer and port 259's xmo code in our SDK; no CPU gain (Culdcept: 1.96 % of a core against 1.80 % with XMA).
In all about 0.35-0.5 GB of 5.9 GB (6-8 %), for an installer side this port does not have yet: worth it only if the
card's space matters; the one CPU item is the prologue through FFmpeg's WMV3.

**Taken and tested the same day** (build t1125k, out/nx_1125k; 540p fixed, RAM 1600, the forest bonfire):
- 192 `thread_semaphore_wake_one` (off): A/B sa1 / sb1 / sb2 / sa2-1125: off 28.46 / 28.38 ms a frame of game thread,
  on 28.71 / 28.58: +0.2 ms, the waits the same. Left off.
- 283 (audout's refused buffers appended again, `audio_switch_fail_inject` to test), 282 (`switch_nv_map_retry_ms`
  10000, `switch_nv_fail_inject` to test; the abort record of the base not taken), 157 (the gpfifo kickoff wrapped:
  a refused submission sent again in halves), 201 (spin locks taken with another thread's context), 193 (a config
  that does not parse said on stderr), 203 (`filesystem_delete_on_close`, off: Dark Souls II marks an entry with no
  name at each start, which is a folder: the base's port would have asked to delete it; only named files in a folder,
  and with the key off only logged). Run st1-1125 with a refusal injected every 5 GPU pins / mappings and every 100
  audio buffers: 37 nv refusals all made on the second call (1-12 ms), 0 still failing; the audio's refusals taken
  again at once, 0 requests without data; 30.0 fps, game thread 28.40 ms; the folder left alone. 157 has no
  injection: only linked (the wrap in the ELF), its path runs only when nvservices refuses a kick.
- Not taken after a closer reading: 257 (a picture fix for targets resolved now and then, not a speed-up), 253 / 274 /
  277 (variant cache tools and a long cache walk: Dark Souls II precompiles 3,127 pipelines in 0.4 s, no compile in
  play), 279 / 281 (hand-over losses: ours count 0 lost), 171 (the helpers run at the render thread's priority on cores 0
  and 2, the game thread's and the workers': the render thread, which has room here, would hand its work to the full
  cores).

## 2026-11-28: the base again, ports 284-393

A clone kept at `~/workspace/renut_nx_ultimate_base` (b724b9f6 of 2026-11-28, 393 ports; the earlier read-only clones
were in session scratchpads). What the 110 new ports hold for this game, whose limit is the game thread (29-31 ms):

- **Taken:**
  - **The NRO's code, read-only data and data on 2 MB blocks** (kameo-nx's `switch_code_blocks.cpp`, with ports 373 /
    387: the data and bss too). This port never had it: only the guest window was on 2 MB blocks, the 69 MB of text,
    16 MB of read-only data and 7 MB of data ran on 4 KB pages. `sdk/src/ui/switch_code_blocks.cpp` (the base's file,
    `ds2.toml` as the toml name), logged once at the guest window ("[code blocks] text 69424 KB and read-only data
    15764 KB and data now on a copy ..."); `banjo_code_blocks = false` / `ssasr_code_blocks_data = false` in ds2.toml
    turn it off (read from the file before the cvars). Cost: their size again in heap (about 92 MB of 2.9 GB free).
    Measured: see docs/linux-build.md, 2026-11-28.
  - **Port 385's exact host items:** the hooks' fast-path counts read relaxed (callbacks.cpp `g_waiting`,
    command_buffers.cpp `g_pending_count`, queued.cpp `g_deferred_count`: a nonzero count takes a lock that orders),
    SsFilter's anisotropy table read only when a filter is anisotropic. The capture pool's churn fix is not needed:
    ours is capped by count (2,048), not by bytes.
  - **Ports 392-393's census method** (a file a scene, merged by `tools/indirect_promotions.py --census`), for the
    Scholar indirect-call census, with one finding of ours: a census taken with promotions on sees only their guards'
    misses, so a list made from it alone drops every existing promotion. app/indirect_promotions.txt was merged
    instead (docs/linux-build.md, 2026-11-28).
  - **Port 380's loose loop barriers** (`tools/ds2_loose_barriers.py`, CMake `DS2_LOOSE_BARRIERS`, off by default; not
    exact): 21,394 of the 38,804 loop barriers are in loops that write guest memory. The first loose build had 32 new
    branches to themselves (tools/find_self_loops.py: polls GCC turned into spins once their barrier was gone), all in
    `app/config/loose_barriers_keep.txt` now; the second build has the plain build's self-branches only.
- **Not taken, and why:**
  - **The submit worker, setter log, draw runs (376) and the host50 batch (375, 377):** they take Renut's capture and
    setter work off the game thread. In this game that work is not on the game thread's list at all: the combat
    session's stack profile (combat-1127, 274,793 main-thread samples) has no Renut capture, delta or D3D setter
    function above 0.1 %; the game thread is the game's own code (QuadtreeVisit, NativePose, sub_8xxxxxxx) and the
    kernel's locks.
  - **Member copies by reference (378, `SSASR_MEMBER_REFS`):** it changes the base's machine-copy generator (M17 / M18
    members, hand headers, generated natives, 2,085 lines); this port's `tools/localize_native.py` is another, smaller
    tool (377 lines, no members). A port of the whole copy chain, not of this pass.
  - **The other non-exact switches (380):** relaxed floats, NaN-sign freedom, loose forwarding, the stack-frame elisions
    need the base's own code generator passes (BLUR_* / SASRT_* / BANJO_GEN_*) this port does not have; the float ones
    would not help an integer game thread (the base's float passes measured no gain here, 2026-11-20).
  - Game-specific or picture items (ilomilo / asura / deadpool / dmc / pokersmash fixes, multiplayer profiles, depth
    slices, gamma Flags hooks at Katamari's XDK, POSITION1, the media guide's steps) and diagnostics.
- **Found on the way, in the base too:** `spirv_translator.cpp` declared the vfetch bound's variable between
  `var_main_tfetch_lod_ =` and its initialiser, so the texture LOD shared an int variable: every shader that sets a LOD
  is invalid SPIR-V (the PC build's freeze at the character list, docs/linux-build.md 2026-11-28). Worth sending
  upstream to the base.

## 2026-11-30: the base again, ports 394-460

`~/workspace/renut_nx_ultimate_base` fast-forwarded b724b9f6 -> 3c2c86b3 (4 commits of 2026-11-30, 67 new ports: ssasr
1.0.0, Gears-NX, Fable 2 NX, tekken6-nx, sleeping-dogs-nx 1.0.3, itc-nx, Theft4-NX / GTA IV, a shader round, an audit).
DmC (dmc_devil-nx, ports 334-357) was already in the 11-28 pass. Years of Larp is in neither the base nor the author's
repositories (none by that name on 2026-11-30). Read against this port, whose limit is the game thread:

- **Already here in another form:**
  - **402** (sleeping-dogs-nx: critical sections on Horizon's address wait, `kernel_critsec_direct_futex`, off there):
    our `kernel_critsec_arbiter` (lead 7, on) is the same idea, with a bounded sleep and a missed-wake count it lacks.
  - **459's critical-section word**: our `g_guest_cs_config` (no guarded static) since 11-24.
- **Worth taking (exact, small):**
  - **414**: guest memory queries one page past a heap's end read past the page table. Same `>` in our
    `sdk/src/system/xmemory.cpp` (lines 2002, 2055, 2068, 2082): a 4-character fix each.
  - **459's sweep** (cvars latched in a relaxed byte, `rex/latched_switch.h`, instead of a thread-safe static whose
    guard is a load-acquire every call): 110 such statics here; on the game thread's path: `ds2_native_hot.cpp` 245 /
    328 (hot_deep, verify_getdata), `object_table.cpp` 342 / 353 (~8,000 lookups a second), `xobject.cpp` 318 / 327 /
    546, `threading_posix.cpp` 116 / 664 / 747 / 763 / 796. Expected inside the noise, like 7e45f41.
  - **422** (Theft4: the spin-lock exports without port 201's own-context check, two ThreadState::Get a call; on
    there): the game has 13 KfAcquireSpinLock sites and 1 KeAcquireSpinLockAtRaisedIrql; ours go through _entry, not
    raw bodies, so the port means adding the raw hooks first. Count the calls a second before.
- **Lead, not a port:** **438** (merged lvlx / lvrx / vor triples) finds almost nothing here: in the 16 hot candidates
  of the VMX leads, lvrx appears 4 times, but lvlx alone 107 times (sub_82D12828 38, sub_82CA2258 31, sub_832451E0 /
  sub_8324F4C8 11). An lvlx whose address is 16-aligned at run time is a plain load: a test and an aligned load in the
  native kernels (or the codegen) instead of the mask-table shuffle. To check with a count of aligned addresses.
- **Not taken, and why:**
  - **400 / 401 / 403 / 404** (Horizon kernel waits as a build option, striped handle lookups, fast mutant acquire,
    exact PulseEvent / SignalAndWait): this game has 1 NtCreateMutant / NtReleaseMutant site, 1 NtPulseEvent, no
    NtSignalAndWaitForSingleObjectEx (so 398's Alertable fix does not apply either), and ~8,000 handle lookups a second
    with ~290 contended: nothing to win. 400 replaces the whole threading file (3,311 lines).
  - **409** (XenosRecomp splices outlined cold loop branches, itc-nx's 0-2 fps scenes): only if this game's shaders
    still fall back to switch(pc); not counted yet (the game's shaders are translated at install, not in
    out/nx_rel/generated-shaders, whose 31 host shaders have none).
  - **416-419** (shader round: float literals, Xenos LOD rules, RGGG swizzle, nine fetch slots), **426 / 428 / 442**
    (EDRAM depth restore: Zcull drop, half-tile swap, stencil), **406-408** (Fable 2's fetch / lock / export fixes):
    the base renderer's code (banjo_gpu_fetch_spec, depth_restore_ps) which this port's renderer does not have; take
    one only against a picture defect it explains.
  - **399 / 457 / 420 / 421** (stereo fold, XAudio mix natives, XMA cache): no such natives here.
  - Game-specific fixes, diagnostics, prompts (405, 460), tool fixes (410-412), PC D3D12 (413, 427).

## 2026-12-03: the base again, ports 461-510

Read in the clone as it stood (ac786c30 of 2026-12-02): **not refreshed**, the session had no access to that repository. 461-510 is what
the 11-30 pass had not seen (509-510, the variant predictor and the compressed cache: docs/shader-variants-predicted.md).

- **Taken: 495's register allocator half** (uam, nv50_ir_ra.cpp, from pgr3-nx): after a failed round the definitions' lists kept pointers to
  deleted instructions. The game's 1,484 shaders (glsl_opt): the same DKSH to the byte with and without, and no error under AddressSanitizer
  with the old code, so no shader of the package hits it; taken for the variants compiled on the console. Its other half (BanjoLiveness): not here.
- **Checked, no effect on this game:**
  - **464** (vpkd3d128 with the destination the source): 32 of the game's 107 type 5 sites have the form, all in FMOD's mixer (sub_8286AF40,
    sub_828E6818, ...). With shift 0 elements 2 and 3 come out wrong, but every site stores and reads element 1 only, which is right. To take
    with the next code generation that is made for another reason, not for itself.
  - **467** (sraw / srad carry): 3 sites have a carry reader after them, an addc between sets the carry again. fctid at 2^63: an x86 matter.
  - **481** (split exports' lanes): the translator built with and without it over the 1,484 containers: 44 pixel shaders change text, none a
    value (their kept lanes are the leading ones or one repeated). Not taken: new shader text for nothing.
  - **475** (acyclic control flow), **494**, **501**: no shader of the game has the switch(pc) form (0 of 1,484).
  - **463** (XMASetLoopData), **472** (a worker per audio client), **489 / 492** (title playlists): the game has no call of the first; the
    others are for games with two mixers or playlists.
  - **482** (sampler caches keyed on the ratio): here each scale has its own code, no ratio changes at run time.
  - **474** (heap bitmap): AllocRange is in 68 of 1,032,192 samples of the area-load walk. **476**: here already. **484**: an x86 exception mask.
  - **471, 483** (per-thread mtmsrd regions, the optional threading file), **505, 508** (STFS, UE3): not this port's code or data.
- **Not taken, hardening for a fault not seen here:** **466** (a target that lost a colour hand-over is drawn from then on), **506** (GPU memory
  reclaimed when an upload chunk cannot be made). The first to look at if blocks of noise or "createBuffer failed" ever show.
- **Leads for GPU time, not measured:** **478**'s preshader (a pixel shader's constant-only expressions computed once on the CPU; here
  ds2_const_fold does it by hand for the dear shaders), **462**'s `ssasr_resolve_dirty_rect` (a resolve copies only what was drawn since the
  last one), **479**'s uncompressed swapchain (0.04 ms there).

## 2026-12-09: the base again, ports 511-662

The clone refreshed (ac786c30 -> 4e6a2970, `git pull --ff-only`). Read from its changelog and ultimate-fixes.md and
checked against this tree; nothing taken yet.

- **Leads, to take first:**
  - **612 / uam patch 14** (every float multiply in the Xenos' rule: 0 times anything is 0, infinity and NaN too, by
    Maxwell's FMZ mode at no cost; the same instruction count). Majula's uam has the mul_zero_wins path but nothing sets
    it, and our XenosRecomp writes plain products. A 0 x inf -> NaN where the 360 gives 0 is the classic source of
    white / pink / black squares: **the first test for the open particle squares** (journal 2026-12-07). New DKSH cache
    tag, the pipeline list compiled again.
  - **521 / 535, uam patches 9 and 10** (miscompiles: a chained multiply losing a power of two, `!(a && p)` folded to
    `!a && p`, WWE's text as white blocks). Not here; same cache change as 612, take them with it.
  - **563** (fence wait race): device.cpp BlockOnFence still calls the old `WaitForFenceProgress(2 ms)`; a fence
    completed between the check and the wait costs the game thread the whole 2 ms. The game thread is our limit.
  - **579 `NtCancelTimer`**: here it writes a u32 0 into the guest's one-byte state (3 bytes past it); the game calls
    it (3 sites). Small, exact.
- **To check before taking:** 580 (NtQueryVirtualMemory / MmQueryAddressProtect / 64 KB placement; the game imports
  all three), 581 (NtSetInformationFile, 8 sites), 582 (XamGetLanguage returns the language; 3 sites: see the
  Portuguese question), 569 (integer textures read exactly: remakes the package), 626-628 (small and mip-level
  resolves, a lead only if exposure or a mip looks wrong), 591 (a compile lends priority only to a drawing thread:
  Theft4's 1-8 s freezes), 599 (bindless table release), 633 (SaltyNX overlay "inf").
- **Already here or ours:** 551-552 (input_single_player, ce47579), 585-589 (ds2-nx's own), 537 (no detach under
  libnx: ds2_first_exec.cpp and the pipeline writer already avoid it).
- **Not for this renderer as it is:** the pgr4-nx render-thread rounds (570-574, 639-656, 658-662) are against the
  base's renderer, 28,000 lines from Majula's; per item only where the code is the same. Game-specific items
  (lp3, mw3 sessions, System Link, UE3, Bink, NieR's hooks, Wwise), PC tools and prompts.
- **Taken on 2026-12-09** (08cba57 and the next commit): uam patches 9, 10, 14; 563; 579; then 580 without its 64 KB
  placement (memory_query_exact: the queries, and the null heaps that were dereferenced), 581 (file_basic_info_exact),
  591 (banjo_deko3d_compile_lend_draw_only: the prebuild worker at 0x3B lent its priority to the uam thread at 0x3E),
  599 (renut_texture_evict_lru: the Lite released 5,809 textures at once on 11-29, 5,455 on 12-03), 633 (SaltyNX "inf").
  582 not needed (XamGetLanguage is implemented here; XamUserGetAgeGroup is not imported).
