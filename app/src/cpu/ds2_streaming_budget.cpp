// Dark Souls II: a time budget for the streaming work the main thread does each frame (ds2-nx, 2026-11-23, the CPU
// study's lead 5).
//
// The console profile (docs/cpu-study-2026-11-23.md) found the extra work of the main thread's long frames in one
// chain, nearly absent from the others: sub_82F45318 -> sub_82F450F8 -> (each item) -> sub_82F390F8 -> sub_82F21488
// -> sub_82EF9FD0, the resources whose data has arrived finished on the main thread (the type dispatch sub_82FCE278:
// textures, models, animations, effects; their decompression, copies, object creation).
//
// sub_82F450F8(r3, r4 = the queue's owner) drains the queue at r4 + 36 whole, every frame: while sub_8271FA00(queue,
// iterator) finds a head item (under the queue's lock, count at +32: it copies the head into the iterator and returns
// 1; it removes nothing), the item is run and then removed (sub_8271FA90). sub_8271FA00 has no other caller.
//
// With ds2_streaming_budget_ms > 0, once that many milliseconds have gone in a call of sub_82F450F8 on the game's main
// thread, sub_8271FA00 answers "empty" without looking: the loop ends as it does on an empty queue, and the items left
// are run from the head at the next frame's call, in the same order. At least one item runs per call (progress).
// Other threads, or the budget at 0: the original, untouched.
//
// 2026-12-03: on at 4 ms. The walk to Majula's well, where the neighbouring area loads (Erista): its long frame is
// 106-126 ms without the budget and 65-72 ms with it (10 loads each). The test of 2026-11-23 found no gain because its
// route was mostly deaths and loading screens, with the raw profiler on (its own writes make frames of 60-95 ms).

#include <atomic>
#include <rex/latched_switch.h>
#include <chrono>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/xthread.h>

REXCVAR_DEFINE_INT32(ds2_streaming_budget_ms, 4, "DS2/CPU",
                     "The main thread's share of the resources streamed in (sub_82F450F8's queue): at most this many "
                     "ms a frame, the rest at the next frames in the same order (at least one item a frame); 0 = the "
                     "whole queue every frame, as the game does")
    .range(0, 100)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82F450F8);
REX_EXTERN(__imp__sub_8271FA00);

namespace {

using Clock = std::chrono::steady_clock;

thread_local bool t_active = false;
thread_local Clock::time_point t_deadline;
thread_local uint32_t t_peeks = 0;

struct Counts {
  std::atomic<uint64_t> calls{0}, items{0}, deferred{0};
  std::atomic<int64_t> last_report{0};
} g_counts;

void Report() {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(Clock::now().time_since_epoch()).count();
  int64_t last = g_counts.last_report.load(std::memory_order_relaxed);
  if (last == 0) {
    g_counts.last_report.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 10 || !g_counts.last_report.compare_exchange_strong(last, now)) return;
  REXLOG_INFO("[streaming] 10 s: {} queue drains, {} items run, {} drains stopped at the budget (ds2_streaming_budget_ms "
              "{})",
              g_counts.calls.exchange(0), g_counts.items.exchange(0), g_counts.deferred.exchange(0),
              REXCVAR_GET(ds2_streaming_budget_ms));
}

bool OnMainThread() {
  const auto *t = rex::system::XThread::GetCurrentThread();
  return t && t->main_thread();
}

}  // namespace

REX_HOOK_RAW(sub_82F450F8) {
  static std::atomic<int64_t> budget_ms_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t budget_ms = int32_t(rex::LatchedInt(budget_ms_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_streaming_budget_ms)); }));
  if (budget_ms <= 0 || !OnMainThread()) {
    __imp__sub_82F450F8(ctx, base);
    return;
  }
  t_active = true;
  t_peeks = 0;
  t_deadline = Clock::now() + std::chrono::milliseconds(budget_ms);
  __imp__sub_82F450F8(ctx, base);
  t_active = false;
  g_counts.calls.fetch_add(1, std::memory_order_relaxed);
  g_counts.items.fetch_add(t_peeks ? t_peeks - 1 : 0, std::memory_order_relaxed);
  Report();
}

REX_HOOK_RAW(sub_8271FA00) {
  // The first two looks of a call (the one before the loop and the one after the first item) always go through.
  if (t_active && ++t_peeks > 2 && Clock::now() >= t_deadline) {
    g_counts.deferred.fetch_add(1, std::memory_order_relaxed);
    t_active = false;  // one stop a call
    ctx.r3.u64 = 0;
    return;
  }
  __imp__sub_8271FA00(ctx, base);
}
