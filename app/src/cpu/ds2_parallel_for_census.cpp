// Dark Souls II: a census of the game's parallel-for (ds2-nx, 2026-12-01). Diagnostic only: nothing the game does
// changes.
//
// sub_82F1A7A8(pool, work, arg, count, main_runs) wakes up to `count` workers (sub_82F46F48: a ReleaseSemaphore each),
// runs items itself when main_runs (sub_82F46E70, the "next item" loop, on the calling thread), then waits for each
// worker (sub_82F46C10: the join). The main thread's samples put ~1.5 ms a frame in those joins (2026-12-01, the bridge
// and the forest): one long item holding a worker while the others are done.
//
// ds2_parallel_for_census = true: every 10 s, per work type (the vtable of the call's work object, r4; ctx.lr is not
// kept by the optimised codegen), on the main thread: the calls a frame (frames = Swaps seen by the counter below, ~30 a s), the time a frame in the whole call, in
// the items the caller ran itself (sub_82F46E70 inside the call), and the rest (the wake-ups and the join).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/latched_switch.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>

REXCVAR_DEFINE_BOOL(ds2_parallel_for_census, false, "DS2/CPU",
                    "Diagnostic: every 10 s, per call site of the game's parallel-for (sub_82F1A7A8) on the main thread, "
                    "the time a frame in it, in the items the caller ran itself and in the wake-ups and join")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82F1A7A8);
REX_EXTERN(__imp__sub_82F46E70);

namespace {
bool On() {
  static std::atomic<int8_t> on_latch_{0};
  return rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) {
    return bool(REXCVAR_GET(ds2_parallel_for_census));
  });
}
inline uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count());
}
struct Site {
  uint64_t calls = 0, wall_ns = 0, items_ns = 0, count_sum = 0, wake_ns = 0, join_ns = 0;
};
std::mutex g_mutex;
std::map<uint32_t, Site> g_sites;
uint64_t g_window = 0;
std::atomic<uint32_t> g_main_tid{0};
thread_local int t_depth = 0;          // inside a parallel-for call on this thread
thread_local uint64_t t_items_ns = 0;  // its own items' time in the outermost call
thread_local uint64_t t_first_item = 0, t_last_item_end = 0;  // the caller's own items: first start, last end
uint32_t SelfId() {
  static std::atomic<uint32_t> next{1};
  thread_local uint32_t id = next.fetch_add(1);
  return id;
}
void Report(uint64_t now) {
  if (!g_window) g_window = now;
  if (now - g_window < 10'000'000'000ull) return;
  const double secs = double(now - g_window) / 1e9, frames = secs * 30.0;
  g_window = now;
  std::string line;
  uint64_t all_wall = 0, all_items = 0, all_wake = 0, all_join = 0;
  for (const auto& [lr, s] : g_sites) {
    all_wall += s.wall_ns;
    all_items += s.items_ns;
    all_wake += s.wake_ns;
    all_join += s.join_ns;
    line += fmt::format(" vtable {:08X}: {:.1f} calls ({:.1f} items asked), {:.2f} ms ({:.2f} own items, {:.2f} wake + join);",
                        lr, s.calls / frames, s.calls ? double(s.count_sum) / s.calls : 0.0, s.wall_ns / 1e6 / frames,
                        s.items_ns / 1e6 / frames, (s.wall_ns - s.items_ns) / 1e6 / frames);
  }
  REXLOG_INFO("[parallel-for] 10 s, a frame (30 fps): {:.2f} ms in all, {:.2f} own items, {:.2f} wake + join ({:.2f} "
              "before the own items: the wake-ups, {:.2f} after them: the join) |{}",
              all_wall / 1e6 / frames, all_items / 1e6 / frames, (all_wall - all_items) / 1e6 / frames,
              all_wake / 1e6 / frames, all_join / 1e6 / frames, line);
  g_sites.clear();
}
}  // namespace

REX_HOOK_RAW(sub_82F46E70) {
  if (!On() || t_depth == 0) {
    __imp__sub_82F46E70(ctx, base);
    return;
  }
  const uint64_t t0 = NowNs();
  __imp__sub_82F46E70(ctx, base);
  const uint64_t t1 = NowNs();
  t_items_ns += t1 - t0;
  if (!t_first_item) t_first_item = t0;
  t_last_item_end = t1;
}

REX_HOOK_RAW(sub_82F1A7A8) {
  if (!On()) {
    __imp__sub_82F1A7A8(ctx, base);
    return;
  }
  // The main thread: the first thread that calls it from the guest main thread's context. A census on the caller's
  // thread only (the workers do not call it themselves in the profiles).
  uint32_t vt;
  std::memcpy(&vt, base + ctx.r4.u32, 4);
  const uint32_t lr = __builtin_bswap32(vt), count = ctx.r6.u32;
  const bool outer = t_depth == 0;
  if (outer) t_items_ns = t_first_item = t_last_item_end = 0;
  ++t_depth;
  const uint64_t t0 = NowNs();
  __imp__sub_82F1A7A8(ctx, base);
  const uint64_t t1 = NowNs();
  --t_depth;
  if (!outer) return;
  const uint32_t me = SelfId();
  uint32_t expect = 0;
  g_main_tid.compare_exchange_strong(expect, me);
  if (g_main_tid.load() != me) return;  // the first caller's thread only
  std::lock_guard<std::mutex> lock(g_mutex);
  Site& s = g_sites[lr];
  ++s.calls;
  s.wall_ns += t1 - t0;
  s.items_ns += t_items_ns;
  s.count_sum += count;
  if (t_first_item) {  // before the caller's own items (the wake-ups), after them (the join)
    s.wake_ns += t_first_item - t0;
    s.join_ns += t1 - t_last_item_end;
  }
  Report(t1);
}
