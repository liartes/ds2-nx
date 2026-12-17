// Sonic Adventure 2: render resolution per console mode and MSAA (see ds2_render_mode.h).
#include "ds2_render_mode.h"
#include <rex/latched_switch.h>
#include "renut_engine/gpu/render/ds2_framedump.h"  // ds2-nx (2026-11-22): the frame dump's buttons

#include <algorithm>
#include "ds2_compile_notice.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/switch_saltynx.h>

#include "cpu/ds2_enhancements.h"
#include "ds2_profiler.h"
#include "ds2_trophies.h"

#if REX_PLATFORM_SWITCH
#include <malloc.h>

#include <switch.h>
#endif

#if REX_PLATFORM_SWITCH
extern "C" void RexSwitchPerfIntervalSwap(unsigned vblanks);  // sdk/src/ui/switch_perf.cpp
#endif

// 2026-10-17: frame pacing at 30 frames a second on the Switch (the SDK's swap interval, switch_perf.cpp: each image
// stays on screen for two vblanks). Only worth it once the game holds 30 most of the time: below that, frames that
// miss a vblank wait for the next one (sa2-nx measured 22 % of frames at 66.7 ms with a median of 31 ms).
REXCVAR_DEFINE_INT32(ds2_swap_interval, 0, "DS2",
                     "Switch: vblanks per presented image (2 = paced at 30 frames a second, 1 = 60). 0 = left as the "
                     "system has it (no pacing)")
    .range(0, 4);
// ds2-nx (2026-11-24): a test of the profiler's hang watch (switch_hang_watch_s): at that presented frame the game
// thread loops for 15 s without a system call, as in the user's freeze of 2026-11-24, then goes on. 0 = off.
REXCVAR_DEFINE_INT32(ds2_diag_hang_at, 0, "DS2",
                     "Diagnostic: at this presented frame the game thread busy-loops for 15 s (the hang watch's test); "
                     "0 = off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(ds2_trophy_test_at, 0, "DS2",
                     "Test: at this presented frame the trophy notices show (platinum and the first trophy, nothing is "
                     "unlocked); 600 frames later the trophy screen opens, 900 after that it closes. 0 = off");
REXCVAR_DEFINE_INT32(ds2_render_height_handheld, 720, "DS2",
                     "Render height in handheld mode (the PC's starting mode unless ds2_render_docked): 720 = the "
                     "game's own 1280x720. The maximum is 1080 (1920x1080); the native renderer rounds to a multiple "
                     "of 180 and currently requires at least 540 lines.")
    .range(540, 1080)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_INT32(ds2_render_height_docked, 1080, "DS2",
                     "Render height in docked mode (the TV): 1080 = 1920x1080, the maximum. The native renderer "
                     "rounds to a multiple of 180 and currently requires at least 540 lines; switching modes "
                     "changes it at the next frame.")
    .range(540, 1080)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(ds2_render_docked, false, "DS2",
                    "PC only: start in the simulated docked mode (ds2_render_height_docked). The bind_ds2_docked key "
                    "(F9) switches between docked and handheld while the game runs, like docking the Switch. The "
                    "Switch itself always follows the console");
REXCVAR_DEFINE_INT32(ds2_msaa, 0, "DS2",
                     "Multisample anti-aliasing of the game's own (single-sample) render targets: 0 = off, as the "
                     "game and as before (default); 2 or 4 = that many samples per pixel, resolved when the game "
                     "copies the image. The game's 4x surfaces (Direct3D's fast Clear aliases) stay as they are. Read "
                     "at start")
    .range(0, 4)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// 2026-12-04 (the user: it does not work): off by default.
REXCVAR_DEFINE_BOOL(ds2_render_height_combo, false, "DS2",
                    "Switch: holding both sticks pressed (L3 + R3) for one second switches the render height of the "
                    "current mode between 540 and 720 while the game runs (a line in the log says when), to compare "
                    "the two at the same spot. It lasts until the game is closed; ds2.toml keeps its value");
REXCVAR_DEFINE_INT32(ds2_render_test_height_at, 0, "DS2",
                     "Test (PC): switch the render height between 540 and 720, as the Switch's L3 + R3 does, after "
                     "this presented swap and every that many swaps after it (0 = never)")
    .range(0, 2000000000);
REXCVAR_DEFINE_INT32(ds2_render_test_toggle_at, 0, "DS2",
                     "Test (PC): toggle the simulated docked mode after this presented swap (0 = never)")
    .range(0, 2000000000);
REXCVAR_DEFINE_INT32(ds2_render_test_toggle_every, 0, "DS2",
                     "Test (PC): after ds2_render_test_toggle_at, toggle again every this many presented swaps "
                     "(0 = once)")
    .range(0, 2000000000);

// ds2-nx (2026-11-18, from operation-darkness-nx's sa2_render_mode.cpp of 2026-10-14 / 10-22, for Renut's renderer;
// docs/roadmap.md step 4): the dynamic render height. On the console Things Betwixt draws at 25 frames a second at 720p,
// the GPU the limit (40 ms a frame, docs/ultimate-ports.md): its heaviest shaders cost by the pixel. Below the mode's
// height while the GPU holds the frame under ds2_render_dynamic_fps, back up when the GPU time scaled to the height
// above fits. Renut only (render/surfaces.cpp asks DynamicRenderHeight; backend/video.cpp feeds NoteFrameGpu).
REXCVAR_DEFINE_BOOL(ds2_render_dynamic, false, "DS2",
                    "Renut's renderer: dynamic render height. Drops to ds2_render_height_dynamic (then "
                    "ds2_render_height_dynamic_min) while the GPU holds the frame rate under ds2_render_dynamic_fps, "
                    "back to the mode's height when the GPU time there would fit again. Needs a GLSL package made "
                    "without the scale1 pass (tools/ds2_deko3d_shaders.sh does so)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(ds2_render_dynamic_fps, 30, "DS2",
                     "The frame rate the dynamic render height aims at: a step down when the frame rate is under 95 % "
                     "of it with the GPU busy more than 90 % of the time; a step up when the GPU time a frame at the "
                     "height above would be under 80 % of a frame at this rate")
    .range(10, 60);
REXCVAR_DEFINE_INT32(ds2_render_height_dynamic, 540, "DS2",
                     "The dynamic render height's first step down (Renut: 540 or 480)");
REXCVAR_DEFINE_INT32(ds2_render_height_dynamic_min, 0, "DS2",
                     "The dynamic render height's second step down, when the first is still too heavy (480; 0 or not "
                     "below the first step = none)");
REXCVAR_DEFINE_INT32(ds2_render_dynamic_test_s, 0, "DS2",
                     "Test: the dynamic render height cycles through its steps every this many seconds whatever the GPU "
                     "time (Ryujinx measures none); 0 = off")
    .range(0, 3600);

// Non-CPU group: the new behaviours have their own keys like every other change (docs/enhancements.md).
DS2_ENHANCEMENT(g_render_scale, ds2_gpu_render_scale, ds2::enh::kNonCpu, true,
                "GPU: render at ds2_render_height_handheld / ds2_render_height_docked (720 / 1080 by default), "
                "following docked / handheld live; off = always the game's 1280x720");
DS2_ENHANCEMENT(g_msaa, ds2_gpu_msaa, ds2::enh::kNonCpu, true,
                "GPU: honour ds2_msaa (2x / 4x host multisampling of the game's single-sample render targets, "
                "resolved at the game's copies); with ds2_msaa = 0 (default) nothing changes");

namespace ds2::render {
namespace {

std::atomic<bool> g_docked_pc{false};
std::atomic<bool> g_docked_pc_set{false};
std::atomic<uint32_t> g_last_logged_q{0};
// ds2-nx: the height chosen with L3 + R3 (ds2_render_height_combo), 0 = the configuration's.
std::atomic<int32_t> g_height_override{0};

// q = height / 180, from 3 (540p) to 6 (1080p); other heights go to the nearest multiple of 180.
// ds2-nx: nothing below 540p. Dark Souls II draws into targets one row high (its 256x1 tone map table) and 1x1; the
// host edge of guest row 1 is ceil(q / 4 - 1 / 2) (me_resolution_scale.h): 1 at q = 3, but 0 at q = 2, where those
// images were created with height 0 (VUID-VkImageCreateInfo-extent-00945, then a heap corruption in lavapipe at the
// first 3D frame with ds2_render_height_handheld = 360).
uint32_t QuartersOf(int32_t height) {
  const int32_t q = (std::clamp(height, 540, 1080) + 90) / 180;
  return uint32_t(std::clamp(q, 3, 6));
}

bool DockedPc() {
  if (!g_docked_pc_set.load(std::memory_order_acquire)) {
    bool expected = false;
    if (g_docked_pc_set.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
      g_docked_pc.store(REXCVAR_GET(ds2_render_docked), std::memory_order_release);
  }
  return g_docked_pc.load(std::memory_order_acquire);
}

}  // namespace

bool Docked() {
#if REX_PLATFORM_SWITCH
  // libnx keeps the operation mode cached; the SDK's applet loop (windowed_app_context_switch.cpp) processes the
  // OperationModeChanged message that updates it. Reverse-NX's "fake" mode is obeyed, as the window does.
  return rex::ui::switch_saltynx::BaseMode(appletGetOperationMode() == AppletOperationMode_Console);
#else
  return DockedPc();
#endif
}

uint32_t WantedScaleQuarters() {
  if (!g_render_scale.active) return 4;
  const bool docked = Docked();
  const int32_t chosen = g_height_override.load(std::memory_order_relaxed);
  const int32_t height = chosen ? chosen
      : docked ? REXCVAR_GET(ds2_render_height_docked) : REXCVAR_GET(ds2_render_height_handheld);
  const uint32_t q = QuartersOf(height);
  if (g_last_logged_q.exchange(q | (docked ? 0x100u : 0u), std::memory_order_relaxed) != (q | (docked ? 0x100u : 0u))) {
    REXLOG_INFO("[res] {} mode: render {}x{} (ds2_render_height_{} = {}{})", docked ? "docked" : "handheld",
                320 * q, 180 * q, docked ? "docked" : "handheld", height,
                int32_t(180 * q) != height ? fmt::format(", rounded to a multiple of 180") : std::string());
  }
  return q;
}

// ds2-nx (2026-11-18): the dynamic render height (ds2_render_dynamic). The steps: the mode's height, then
// ds2_render_height_dynamic, then ds2_render_height_dynamic_min. Windows of presented frames (15 at the mode's height,
// so a heavy view drops quickly; 30 below it): a window is "overloaded" under 95 % of ds2_render_dynamic_fps with the
// GPU busy more than 90 % of the wall time (a slowdown the CPU makes, or a loading screen, does not count): one step
// down. It "fits" when its GPU time a frame, with the part that does not scale with the area (about 3 ms: present,
// fixed-size targets) kept and the rest scaled to the step above, is under 80 % of a frame at the target rate: two such
// windows in a row (doubled each time a step up is undone within 10 s, back to 2 once one holds 30 s), one step up. At
// least 2 s at a height between changes. The game's logic is untouched: only the number of pixels changes.
// ds2-nx (2026-11-23, the CPU study's lead 3): the user's session (out/console/play1123/ds2_003.log) went 720p -> 540p
// -> 720p ten times in 24 minutes, several steps up taken from loading screens ("room on the GPU (GPU busy 3 %, 1.3 ms
// a frame at 540p)") and undone a few seconds into play ("GPU overloaded, 36 ms a frame at 720p"): each change rebuilds
// targets (a 64 MiB image heap chunk the first time) and costs about a second of 50 ms frames. A window whose GPU is
// busy less than this share of the wall time (a loading screen, a menu) is not room: it breaks a run of fitting
// windows, and it does not feed the learnt ratio (24.12 measured once from such a pair).
REXCVAR_DEFINE_INT32(ds2_render_dynamic_min_busy, 30, "DS2",
                     "Dynamic render height: the least GPU busy share (percent of the wall time) of a window that may "
                     "count towards a step up or be measured for the learnt ratio (loading screens and menus do not); "
                     "0 = every window, as before")
    .range(0, 90);
REXCVAR_DEFINE_BOOL(ds2_render_dynamic_learn, true, "DS2",
                    "Dynamic render height: a step up is predicted with the GPU time ratio measured at the earlier "
                    "changes between those two heights when it is larger than the area's (fewer steps up undone "
                    "seconds later)");

namespace {
std::atomic<int32_t> g_dyn_h{0};  // 0 = the mode's height, else the current step's height in lines
double g_dyn_window_gpu = 0.0, g_dyn_last_change = -1e9, g_dyn_last_up = -1e9;
std::chrono::steady_clock::time_point g_dyn_window_start;
uint32_t g_dyn_frames = 0, g_dyn_fits = 0, g_dyn_need = 2;
bool g_dyn_started = false;
constexpr double kDynRetreatS = 10.0, kDynHoldS = 30.0, kDynFixedMs = 3.0;
// ds2-nx (2026-11-21): the GPU time ratio between a step and the one above it, as measured around the changes (the last
// window before a change against the first after it), 0 until measured. The user's session (out/console/play1121):
// 540p ~16 ms against 33-36 ms at 720p, 2.1 times, where the area model said 1.8: 22 steps up, most undone within
// seconds. The prediction takes the larger of the model and the measure.
double g_dyn_ratio[2] = {0.0, 0.0};  // [i]: step i + 1 against the step above it (i = 0: full against steps[0])
double g_dyn_before_ms = 0.0;        // the GPU time a frame of the last window before the change
double g_dyn_before_busy = 0.0;      // ds2-nx (2026-11-23): its GPU busy share
int32_t g_dyn_before_index = -1;     // the step index before the change, -1 once measured
constexpr uint32_t kDynNeedMax = 32;

// The steps below the mode's height, highest first; returns how many.
uint32_t DynamicSteps(int32_t full, int32_t steps[2]) {
  uint32_t n = 0;
  for (const int32_t h : {REXCVAR_GET(ds2_render_height_dynamic), REXCVAR_GET(ds2_render_height_dynamic_min)})
    if (h > 0 && h < (n ? steps[n - 1] : full)) steps[n++] = h;
  return n;
}
}  // namespace

void NoteFrameGpu(double gpu_ms_total) {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_render_dynamic)); });
  if (!on || !g_render_scale.active) return;
  const auto now = std::chrono::steady_clock::now();
  const double seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
  const bool docked = Docked();
  const int32_t full = RenderHeightOf(docked);
  int32_t steps[2];
  const uint32_t n = DynamicSteps(full, steps);
  if (!n) return;
  const int32_t current = g_dyn_h.load(std::memory_order_relaxed);
  const int32_t cur_h = current ? current : full;
  uint32_t index = 0;  // 0 = full, i + 1 = steps[i]
  for (uint32_t i = 0; i < n; ++i)
    if (steps[i] == cur_h) index = i + 1;
  // The test: every ds2_render_dynamic_test_s seconds the next step, round the steps.
  static std::atomic<int64_t> test_s_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t test_s = int32_t(rex::LatchedInt(test_s_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_render_dynamic_test_s)); }));
  if (test_s > 0) {
    if (seconds - g_dyn_last_change >= test_s) {
      const uint32_t next = (index + 1) % (n + 1);
      g_dyn_h.store(next ? steps[next - 1] : 0, std::memory_order_relaxed);
      g_dyn_last_change = seconds;
      REXLOG_INFO("[res] dynamic (test, every {} s): {}p -> {}p", test_s, cur_h, next ? steps[next - 1] : full);
    }
    return;
  }
  if (!g_dyn_started) {
    g_dyn_started = true;
    g_dyn_window_start = now;
    g_dyn_window_gpu = gpu_ms_total;
    return;
  }
  const uint32_t window = current ? 30u : 15u;
  if (++g_dyn_frames < window) return;
  const double wall_ms = std::chrono::duration<double, std::milli>(now - g_dyn_window_start).count();
  const double gpu_ms = gpu_ms_total - g_dyn_window_gpu;
  const double fps = wall_ms > 0 ? 1000.0 * g_dyn_frames / wall_ms : 60.0;
  const double busy = wall_ms > 0 ? gpu_ms / wall_ms : 0.0;
  const double gpu_per_frame_ms = gpu_ms / g_dyn_frames;
  g_dyn_frames = 0;
  g_dyn_window_start = now;
  g_dyn_window_gpu = gpu_ms_total;
  if (seconds - g_dyn_last_change < 2.0) return;
  static const double min_busy = double(REXCVAR_GET(ds2_render_dynamic_min_busy)) / 100.0;
  const bool loaded = busy >= min_busy;  // ds2-nx (2026-11-23): not a loading screen or a menu
  // The first window after a change: the ratio of the pair, smoothed.
  if (g_dyn_before_index >= 0 && g_dyn_before_index != int32_t(index) && g_dyn_before_ms > 0.5 && gpu_per_frame_ms > 0.5 &&
      loaded && g_dyn_before_busy >= min_busy) {
    const uint32_t lower = std::max(uint32_t(g_dyn_before_index), index);
    if (lower >= 1 && lower <= 2 && (lower == index ? g_dyn_before_index : int32_t(index)) == int32_t(lower) - 1) {
      const double r = lower == index ? g_dyn_before_ms / gpu_per_frame_ms : gpu_per_frame_ms / g_dyn_before_ms;
      double& learned = g_dyn_ratio[lower - 1];
      learned = learned > 0.0 ? 0.5 * learned + 0.5 * r : r;
      REXLOG_INFO("[res] dynamic: measured {:.2f} times the GPU time a step up (pair {}), now {:.2f}", r, lower, learned);
    }
  }
  g_dyn_before_index = -1;
  if (g_dyn_need > 2 && seconds - g_dyn_last_up >= kDynHoldS && g_dyn_last_up > g_dyn_last_change - 0.001) {
    g_dyn_need = 2;
    REXLOG_INFO("[res] dynamic: the last step up held {:.0f} s, steps up after 2 windows again", kDynHoldS);
  }
  const auto set = [&](uint32_t new_index, const char* why) {
    const int32_t h = new_index ? steps[new_index - 1] : full;
    if (new_index < index) {
      g_dyn_last_up = seconds;
    } else if (seconds - g_dyn_last_up < kDynRetreatS) {
      g_dyn_need = std::min(g_dyn_need * 2, kDynNeedMax);  // the step up did not hold
      g_dyn_last_up = -1e9;
    }
    g_dyn_h.store(new_index ? h : 0, std::memory_order_relaxed);
    g_dyn_before_ms = gpu_per_frame_ms;
    g_dyn_before_busy = busy;
    g_dyn_before_index = int32_t(index);
    g_dyn_last_change = seconds;
    g_dyn_fits = 0;
    REXLOG_INFO("[res] dynamic: {} ({:.1f} frames/s, GPU busy {:.0f} %, {:.1f} ms a frame at {}p): {}p (step up after "
                "{} windows)", why, fps, busy * 100.0, gpu_per_frame_ms, cur_h, h, g_dyn_need);
  };
  static const double target = double(REXCVAR_GET(ds2_render_dynamic_fps));
  if (fps < 0.95 * target && busy > 0.90) {
    if (index < n) set(index + 1, "GPU overloaded");
    return;
  }
  if (index == 0) return;
  const int32_t above = index >= 2 ? steps[index - 2] : full;
  const double ratio = double(above) * double(above) / (double(cur_h) * double(cur_h));
  double predicted = kDynFixedMs + std::max(gpu_per_frame_ms - kDynFixedMs, 0.0) * ratio;
  if (REXCVAR_GET(ds2_render_dynamic_learn) && g_dyn_ratio[index - 1] > 0.0)
    predicted = std::max(predicted, gpu_per_frame_ms * std::clamp(g_dyn_ratio[index - 1], 1.0, 4.0));
  g_dyn_fits = loaded && predicted < 0.80 * 1000.0 / target ? g_dyn_fits + 1 : 0;
  if (g_dyn_fits >= g_dyn_need) set(index - 1, "room on the GPU");
}

int32_t DynamicRenderHeight() {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_render_dynamic)); });
  return on ? g_dyn_h.load(std::memory_order_relaxed) : 0;
}

int32_t RenderHeightOf(bool docked) {
  return std::clamp(docked ? REXCVAR_GET(ds2_render_height_docked) : REXCVAR_GET(ds2_render_height_handheld), 540, 1080);
}

uint32_t ScaleQuartersOf(bool docked) {
  if (!g_render_scale.active) return 4;
  return QuartersOf(RenderHeightOf(docked));
}

void ToggleDocked() {
#if !REX_PLATFORM_SWITCH
  const bool docked = !DockedPc();
  g_docked_pc.store(docked, std::memory_order_release);
  REXLOG_INFO("[res] simulated {} (PC): render height {}", docked ? "docking" : "undocking",
              docked ? REXCVAR_GET(ds2_render_height_docked) : REXCVAR_GET(ds2_render_height_handheld));
#endif
}

// ds2-nx: 540 <-> 720 for the mode in use. The renderer asks WantedScaleQuarters() every frame and rescales its
// images when the answer changes, as it does when the console is docked or undocked.
void ToggleHeight(const char* by) {
  const bool docked = Docked();
  const int32_t chosen = g_height_override.load(std::memory_order_relaxed);
  const int32_t now = chosen ? chosen
      : docked ? REXCVAR_GET(ds2_render_height_docked) : REXCVAR_GET(ds2_render_height_handheld);
  const int32_t next = QuartersOf(now) == 3 ? 720 : 540;
  g_height_override.store(next, std::memory_order_relaxed);
  REXLOG_INFO("[res] render height switched by {}: {} -> {} (until the game is closed)", by, 180 * int32_t(QuartersOf(now)),
              next);
}

void OnPresented(uint64_t presented) {
  if (static const int32_t hang_at = REXCVAR_GET(ds2_diag_hang_at); hang_at > 0 && presented == uint64_t(hang_at))
      [[unlikely]] {
    REXLOG_WARN("[diag] ds2_diag_hang_at: the game thread loops for 15 s from frame {}", presented);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    volatile uint64_t spins = 0;
    while (std::chrono::steady_clock::now() < until) {
      for (int i = 0; i < 100000; ++i) spins = spins + 1;
    }
    REXLOG_WARN("[diag] ds2_diag_hang_at: the loop ended ({} spins)", uint64_t(spins));
  }
  ds2::compile_notice::OnFrame(presented);  // ds2-nx (2026-11-21)
#if REX_PLATFORM_SWITCH
  {
    static int32_t applied = -1;
    const int32_t interval = REXCVAR_GET(ds2_swap_interval);
    if (interval != applied) {
      applied = interval;
      RexSwitchPerfIntervalSwap(unsigned(interval));
      if (interval) REXLOG_INFO("[res] swap interval {}: paced at {} frames a second", interval, 60 / interval);
    }
  }
#endif
  // Tests of the trophy screen and notices (ds2_trophy_test_at, ds2_trophies.cpp): at that presented frame the notices
  // show, 600 frames later the screen opens and 900 frames later it closes.
  if (const int32_t at = REXCVAR_GET(ds2_trophy_test_at); at > 0) {
    if (presented == uint64_t(at)) ds2::trophies::TestNotices();
    if (presented == uint64_t(at) + 600 || presented == uint64_t(at) + 1500) ds2::trophies::RequestToggle();
  }
#if REX_PLATFORM_SWITCH
  // L + Minus: the trophy screen (ds2_trophies.cpp), once per press.
  {
    static PadState pad;
    static bool started = false, was_down = false;
    if (!started) {
      padInitializeAny(&pad);
      started = true;
    }
    padUpdate(&pad);
    const u64 combo = HidNpadButton_L | HidNpadButton_Minus;
    const bool down = (padGetButtons(&pad) & combo) == combo;
    if (down && !was_down) {
      REXLOG_INFO("[trophies] L + Minus");
      ds2::trophies::RequestToggle();
    }
    was_down = down;
    // ds2-nx (2026-10-29): R + Minus, the profiler window (ds2_profiler.cpp), once per press.
    static bool profiler_was_down = false;
    const u64 profiler_combo = HidNpadButton_R | HidNpadButton_Minus;
    const bool profiler_down = (padGetButtons(&pad) & profiler_combo) == profiler_combo;
    if (profiler_down && !profiler_was_down) {
      REXLOG_INFO("[profiler] R + Minus");
      ds2::profiler::RequestToggle();
    }
    profiler_was_down = profiler_down;
    // ds2-nx (2026-11-22): ZL + ZR + Minus held for a second, the frame dump (renut_engine/gpu/render/ds2_framedump.h).
    static u64 dump_since = 0;
    static bool dump_fired = false;
    const u64 dump_combo = HidNpadButton_ZL | HidNpadButton_ZR | HidNpadButton_Minus;
    if ((padGetButtons(&pad) & dump_combo) == dump_combo) {
      const u64 now = armGetSystemTick();
      if (!dump_since) dump_since = now;
      if (!dump_fired && armTicksToNs(now - dump_since) >= 1000000000ull) {
        dump_fired = true;
        renut::gpu::framedump::Request("ZL + ZR + Minus");
      }
    } else {
      dump_since = 0;
      dump_fired = false;
    }
  }
  // ds2_render_height_combo: both sticks held for a second. The pad is read here, on its own PadState (HID's shared
  // memory; the game's input driver is not involved), once per presented frame.
  if (REXCVAR_GET(ds2_render_height_combo)) {
    static PadState pad;
    static bool started = false;
    static u64 held_since = 0;
    static bool fired = false;
    if (!started) {
      padInitializeAny(&pad);
      started = true;
    }
    padUpdate(&pad);
    const u64 both = HidNpadButton_StickL | HidNpadButton_StickR;
    if ((padGetButtons(&pad) & both) == both) {
      const u64 now = armGetSystemTick();
      if (!held_since) held_since = now;
      if (!fired && armTicksToNs(now - held_since) >= 1000000000ull) {
        fired = true;
        ToggleHeight("L3 + R3");
      }
    } else {
      held_since = 0;
      fired = false;
    }
  }
#endif
  {
    const int32_t height_at = REXCVAR_GET(ds2_render_test_height_at);
    if (height_at > 0 && presented >= uint64_t(height_at) && (presented - uint64_t(height_at)) % uint64_t(height_at) == 0)
      ToggleHeight("ds2_render_test_height_at");
  }
#if !REX_PLATFORM_SWITCH
  const int32_t at = REXCVAR_GET(ds2_render_test_toggle_at);
  if (at <= 0 || presented < uint64_t(at)) return;
  const int32_t every = REXCVAR_GET(ds2_render_test_toggle_every);
  if (presented == uint64_t(at) || (every > 0 && (presented - uint64_t(at)) % uint64_t(every) == 0)) {
    REXLOG_INFO("[res] test toggle at presented swap {}", presented);
    ToggleDocked();
  }
#else
  (void)presented;
#endif
}

uint32_t MsaaSamples() {
  if (!g_msaa.active) return 1;
  const int32_t samples = REXCVAR_GET(ds2_msaa);
  return samples >= 4 ? 4u : samples >= 2 ? 2u : 1u;
}

std::string ProcessMemoryText() {
#if REX_PLATFORM_SWITCH
  u64 total = 0, used = 0;
  svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
  const struct mallinfo heap = mallinfo();
  return fmt::format("process memory {} of {} MB; heap: {} MB taken from the system, {} MB allocated, {} MB free "
                     "inside it in {} pieces", used >> 20, total >> 20, size_t(heap.arena) >> 20,
                     size_t(heap.uordblks) >> 20, size_t(heap.fordblks) >> 20, size_t(heap.ordblks));
#else
  return {};
#endif
}

void NoteRescale() { g_render_scale.Use(); }
void NoteMsaaUse(uint64_t n) { g_msaa.UseSampled(); (void)n; }

void RegisterKeys() {
#if !REX_PLATFORM_SWITCH
  rex::ui::RegisterBind("bind_ds2_docked", "F9",
                        "Switch between the simulated docked and handheld modes (render resolution)",
                        [] { ToggleDocked(); });
#endif
}

}  // namespace ds2::render
