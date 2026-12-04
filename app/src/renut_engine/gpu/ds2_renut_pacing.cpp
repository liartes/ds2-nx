// sa2-nx (2026-10-20): the game's frame pacing with Renut's renderer (ds2_renderer = "renut").
//
// On the console SA2's frames are paced by the vertical blank: after each Swap the GPU waits for the flip (a flag the
// game's vblank interrupt callback clears), and the game thread blocks on its fences once it is a frame or two ahead.
// SA2's game speed follows its frame rate, so that wait is what keeps the game at its speed. Renut's renderer has no
// GPU ring and no vblank interrupt: without this the game ran as fast as the host could go (300-1,900 frames a second
// on the PC test with the window minimized).
//
// Here each Swap is released at the presentation interval the game asked for (D3DPRESENT_PARAMETERS::
// PresentationInterval, which SA2's Direct3D keeps in the device: InitializePresentationParameters copies the parameters
// to +13948, so the interval is at +14000; SynchronizeToPresentationInterval reads it there): ONE (or DEFAULT) one
// refresh of 60 Hz, TWO two, THREE three, IMMEDIATE none. A frame that is late:
//   - ds2_vsync_relaxed on (the player's default): goes at once, and the next one is due an interval after it (the
//     native renderer's relaxed vsync: 50-59 fps instead of a fall to 30);
//   - off: waits for the next refresh of the 60 Hz grid, as fixed vsync does.
#include "renut_engine/gpu/ds2_renut_pacing.h"
#include <rex/latched_switch.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>

#include "cpu/ds2_enhancements.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/display_sync.h"  // sa2-nx (2026-10-20): banjo_display_sync
#include "renut_engine/gpu/guest/guest_memory.h"

REXCVAR_DEFINE_BOOL(ds2_renut_vblank_pacing, true, "DS2",
                    "Renut's renderer (ds2_renderer = renut): each Swap is released at the game's presentation interval "
                    "(60 Hz refreshes), as the console's vertical blank paces the game; SA2's game speed follows its "
                    "frame rate. Off: the game runs as fast as the host renders (tests only)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// sa2-nx (2026-10-28, ds2_renut_queue_drain's test where there is no display: the PC): a release a refresh later every
// this many seconds, as a queue drain does.
REXCVAR_DEFINE_INT32(ds2_diag_swap_hold_every_s, 0, "SA2/Diagnostics",
                     "Tests (ds2_renut_queue_drain): release the game's next frame one refresh later every this many "
                     "seconds, as a queue drain does; 0 = off")
    .range(0, 3600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// The native renderer's relaxed vsync key (src/me/me_native_system.cpp), the player's setting.
extern ::ds2::enh::Enhancement g_vsync_relaxed;
REXCVAR_DECLARE(int32_t, ds2_profile_hitch_ms);  // me/native/ds2_native_targets.cpp

// ds2-nx (2026-11-23, the CPU study): the console profiler's frame marks and long-frame windows (sdk/src/ui/
// switch_perf.cpp; empty on the PC, me/me_pc_stubs.cpp). Ticks at 19.2 MHz (armGetSystemTick).
extern "C" void RexSwitchPerfFrame(uint64_t tick);
extern "C" void RexSwitchPerfHitch(uint64_t start, uint64_t end);

namespace ds2::renut {

namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kDeviceOffsetPresentationInterval = 14000;  // the device's copy of D3DPRESENT_PARAMETERS + 52
constexpr Clock::duration kRefresh = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / 60.0));

// Refreshes per frame for D3DPRESENT_INTERVAL_*: as DS2's SynchronizeToPresentationInterval (sub_829EB228) maps them.
uint32_t RefreshesPerFrame(uint32_t interval) {
  switch (interval) {
    case 0:  // DEFAULT
    case 1:  // ONE
      return 1;
    case 2:  // TWO
      return 2;
    case 4:  // THREE
      return 3;
    default:  // IMMEDIATE (0x80000000) and anything else
      return 0;
  }
}

Clock::time_point g_grid;  // the first Swap
Clock::time_point g_due;   // when the next Swap may go (on the 60 Hz grid while the game keeps up)
bool g_started = false;

// The 10 s report (2026-10-20, for the console test): the game thread's time from one Swap's release to the next
// Swap (its frame: the game's work, its Direct3D calls, the renderer's hooks, and any wait on the render thread), and
// the pacing's sleeps. Game thread only.
struct Stats {
  Clock::time_point since{};
  Clock::time_point released{};  // the last Swap's release
  uint64_t frames = 0, late = 0;
  uint64_t held = 0;  // sa2-nx (2026-10-28, ds2_renut_queue_drain): releases a refresh later
  double work_ms = 0.0, work_max_ms = 0.0, sleep_ms = 0.0;
};
Stats g_stats;

// ds2-nx (2026-11-23, the CPU study): the session's Swap-to-Swap times in 1 ms steps (the last one: 511 ms and more),
// a line every minute: how many frames ran long, without the stack sampler. The A/B measure of the hitch leads.
struct FrameHistogram {
  uint32_t ms[512] = {};
  uint64_t frames = 0;
  uint32_t reports = 0;
};
FrameHistogram g_hist;

void LogFrameHistogram() {
  const FrameHistogram &h = g_hist;
  if (!h.frames) return;
  uint64_t over40 = 0, over50 = 0, over70 = 0, over100 = 0;
  for (int i = 41; i < 512; ++i) over40 += h.ms[i];
  for (int i = 51; i < 512; ++i) over50 += h.ms[i];
  for (int i = 71; i < 512; ++i) over70 += h.ms[i];
  for (int i = 101; i < 512; ++i) over100 += h.ms[i];
  const auto percentile = [&h](double p) {
    const uint64_t want = uint64_t(double(h.frames) * p);
    uint64_t seen = 0;
    for (int i = 0; i < 512; ++i) {
      seen += h.ms[i];
      if (seen > want) return i;
    }
    return 511;
  };
  REXLOG_INFO("[renut] frames since the start: {}; over 40 ms {} ({:.2f} %), over 50 ms {}, over 70 ms {}, over 100 ms "
              "{}; median {} ms, 99 % {} ms, 99.9 % {} ms (Swap to Swap)",
              h.frames, over40, 100.0 * double(over40) / double(h.frames), over50, over70, over100, percentile(0.5),
              percentile(0.99), percentile(0.999));
}

double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

// At a Swap's release ('now' the Swap's arrival).
void NoteRelease(Clock::time_point arrived, Clock::time_point released, bool late) {
  Stats &s = g_stats;
#if defined(__aarch64__)
  {
    uint64_t tick = 0;
    asm volatile("mrs %0, cntpct_el0" : "=r"(tick));  // libnx's armGetSystemTick
    RexSwitchPerfFrame(tick);
    // A long frame (Swap to Swap) is a "during the hitches" window of the stack sampler's report.
    if (s.released != Clock::time_point{}) {
      const double ms = Ms(released - s.released);
      static const double hitch_ms = double(REXCVAR_GET(ds2_profile_hitch_ms));
      if (ms > hitch_ms) {
        const uint64_t len = uint64_t(ms * 19200.0);
        RexSwitchPerfHitch(tick > len ? tick - len : 0, tick);
      }
    }
  }
#endif
  if (s.released != Clock::time_point{}) {
    const double frame_ms = Ms(released - s.released);
    ++g_hist.ms[std::min<int>(511, std::max<int>(0, int(frame_ms)))];
    ++g_hist.frames;
  }
  if (s.released != Clock::time_point{}) {
    const double work = Ms(arrived - s.released);
    s.work_ms += work;
    s.work_max_ms = std::max(s.work_max_ms, work);
    s.sleep_ms += Ms(released - arrived);
    ++s.frames;
    s.late += late ? 1 : 0;
  }
  s.released = released;
  if (s.since == Clock::time_point{}) s.since = released;
  if (released - s.since < std::chrono::seconds(10)) return;
  if (s.frames)
    REXLOG_INFO("[renut] game thread, {:.1f} s: {} frames, {:.2f} ms a frame from Swap to Swap (most {:.2f} ms), "
                "{:.2f} ms a frame paced; {} frames late (ds2_renut_vblank_pacing){}",
                Ms(released - s.since) / 1000.0, s.frames, s.work_ms / double(s.frames), s.work_max_ms,
                s.sleep_ms / double(s.frames), s.late,
                s.held ? fmt::format("; {} released a refresh later (ds2_renut_queue_drain)", s.held) : std::string());
  // The game thread's other measure: what its draws keep of the device (backend/queued.cpp).
  if (const std::string deltas = ::renut::gpu::SnapshotDeltaReport(); !deltas.empty())
    REXLOG_INFO("[renut] {}", deltas);
  if (++g_hist.reports % 6 == 0) LogFrameHistogram();  // every minute
  s = Stats{};
  s.since = s.released = released;
}

// Until 't': a high-resolution waitable timer on Windows (a plain sleep there overshoots by up to a couple of
// milliseconds, and yielding under load gives the time slice away for a whole quantum), the kernel's sleep elsewhere
// (the Switch's is precise); the last 200 us spinning.
void SleepUntil(Clock::time_point t) {
  constexpr auto kSpin = std::chrono::microseconds(200);
#if defined(_WIN32)
  static HANDLE timer = [] {
    HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    return h ? h : CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
  }();
#endif
  for (;;) {
    const auto now = Clock::now();
    if (now >= t) return;
    const auto left = t - now;
    if (left <= kSpin) continue;
    const auto wait = left - kSpin;
#if defined(_WIN32)
    LARGE_INTEGER due;
    due.QuadPart = -LONGLONG(std::chrono::duration_cast<std::chrono::nanoseconds>(wait).count() / 100);
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
      WaitForSingleObject(timer, INFINITE);
      continue;
    }
#endif
    std::this_thread::sleep_for(wait);
  }
}

}  // namespace

// sa2-nx (2026-10-20, banjo_display_sync): the last release taken from the display's refresh (steady_clock ns).
uint64_t g_display_previous_ns = 0;

void PaceSwap(uint32_t device_va) {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_renut_vblank_pacing)); });
  if (!on || !device_va) return;
  const auto *interval_word = ::renut::gpu::GuestPtr<const be_u32>(device_va + kDeviceOffsetPresentationInterval);
  const uint32_t refreshes = RefreshesPerFrame(interval_word ? uint32_t(*interval_word) : 1);
  const auto now = Clock::now();
  // sa2-nx (2026-10-28, ds2_renut_queue_drain): this release a refresh later, once, when the display thread asks
  // (double buffering's queue stuck one image deep: display_sync.h), or the test's timer does. The game's frame starts a
  // refresh later; its speed follows its frames, so it loses that one refresh, as at one slow frame.
  bool hold = ::banjo::display_sync::TakeHold();
  if (static const int32_t every_s = REXCVAR_GET(ds2_diag_swap_hold_every_s); every_s > 0) [[unlikely]] {
    static Clock::time_point next = now + std::chrono::seconds(every_s);
    if (now >= next) {
      hold = true;
      next = now + std::chrono::seconds(every_s);
    }
  }
  if (hold) [[unlikely]]
    ++g_stats.held;
  // sa2-nx (2026-10-20, banjo_display_sync, Banjo's latency set): on the Switch the release follows the display's own
  // refresh (its vsync event) plus a measured phase, as late as the frame's image still makes the refresh, instead of
  // this clock's 60 Hz grid, which drifts against the display's. A late frame goes at once (as relaxed vsync); fixed
  // vsync (ds2_vsync_relaxed off) and an unknown refresh (the PC, the first frames) keep the grid below.
  ::banjo::display_sync::Start();
  if (g_started && refreshes && g_vsync_relaxed.active) {
    const auto period = kRefresh * refreshes;
    const uint64_t now_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
    const uint64_t period_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(period).count());
    bool anchored = false;
    uint64_t release = ::banjo::display_sync::NextRelease(now_ns, g_display_previous_ns, period_ns, &anchored);
    if (release && hold) {
      // One refresh later: on the display's grid when the release was anchored to it, after 'now' when it was a late
      // frame's (at once).
      release += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(kRefresh).count());
    }
    if (release) {
      const auto at = Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(release)));
      if (release > now_ns) SleepUntil(at);
      g_display_previous_ns = release;
      g_due = at + period;  // the grid follows, for when the refresh is not known for a while
      ::banjo::display_sync::NoteRelease(release, anchored);
      NoteRelease(now, Clock::now(), !anchored);
      return;
    }
  }
  if (!g_started || !refreshes) {
    g_started = true;
    g_grid = now;
    g_due = now + kRefresh * (refreshes ? refreshes : 1);
    NoteRelease(now, now, false);
    return;
  }
  const auto period = kRefresh * refreshes;
  if (hold)
    g_due = std::max(g_due, now) + kRefresh;  // sa2-nx (ds2_renut_queue_drain): this release a refresh later
  if (now <= g_due) {
    // On time: released at the due refresh; the next is due a period after it (a fixed grid, so the sleep's own
    // lateness does not add up).
    SleepUntil(g_due);
    g_due += period;
    NoteRelease(now, Clock::now(), false);
    return;
  }
  if (g_vsync_relaxed.active) {
    // Late: at once. A little late (under half a refresh: the host's scheduling), the grid is kept; more, the next
    // frame is due a period after this one.
    g_due = now - g_due < kRefresh / 2 ? g_due + period : now + period;
    NoteRelease(now, now, true);
    return;
  }
  // Late, fixed vsync: the next refresh of the grid (g_due lies on it).
  const auto refreshes_late = (now - g_due + kRefresh - Clock::duration(1)) / kRefresh;
  const auto release = g_due + kRefresh * refreshes_late;
  SleepUntil(release);
  g_due = release + period;
  NoteRelease(now, Clock::now(), true);
}

}  // namespace ds2::renut
