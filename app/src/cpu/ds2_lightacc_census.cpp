// Dark Souls II: a census of the "LightAcc" jobs (ds2-nx, 2026-11-27). Diagnostic only: nothing the game does changes.
//
// Why: the stack samples (cs2-1127, the forest bonfire, the Switch Lite) put ~17 ms of CPU a frame in sub_8263A280 =
// slot 1 (the job's run) of the vtable 0x8202A39C, whose class name (UTF-16 before it) is "LightAcc": 4.2 ms on the
// main thread, 4.4 ms on each of the three MtTaskWorkers. sub_8263FE30 queues them (sub_8263AB70, one a light or a
// group) and runs them through the game's parallel-for (sub_82F1A7A8), which the main thread joins in: at the join the
// main thread waits ~1.8 ms a frame while one worker is still on a LightAcc job and the others are idle (a tail).
//
// ds2_lightacc_census = true: every 10 s a [lightacc] line: the dispatches a frame (calls of sub_8263FE30), the jobs a
// dispatch, the jobs' time (sum, mean, the dearest), the dispatch's wall time, how much of the threads' time over the
// wall the jobs fill (4 threads), and where in the dispatch the dearest job of each dispatch started (its start's
// share of the wall time: near 1 = the heavy job ran last, so longest first would shorten the tail). Then the 8
// dearest jobs of the window by their object (the job's address, its two first words after the vtable).
#include <algorithm>
#include <rex/latched_switch.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>

REXCVAR_DEFINE_BOOL(ds2_lightacc_census, false, "DS2/CPU",
                    "Diagnostic: every 10 s the light accumulation jobs (LightAcc, sub_8263A280) and their dispatch "
                    "(sub_8263FE30): jobs a dispatch, their times, the dispatch's wall time and its tail")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_8263A280);
REX_EXTERN(__imp__sub_8263FE30);

namespace {

bool On() {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_lightacc_census)); });
  return on;
}

inline uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count());
}

uint32_t L32(uint8_t* base, uint32_t address) {
  uint32_t v;
  std::memcpy(&v, base + address, 4);
  return __builtin_bswap32(v);
}

struct Job {
  uint32_t self, w1, w2;
  uint64_t start, ns;
};

std::mutex g_mutex;
// The dispatch in progress (one at a time: sub_8263FE30 runs on the main thread).
std::atomic<uint64_t> g_dispatch_start{0};
std::vector<Job> g_jobs;  // this dispatch's, under g_mutex

struct Window {
  uint64_t dispatches = 0, jobs = 0, job_ns = 0, wall_ns = 0, max_job_ns = 0;
  double fill_sum = 0, last_start_sum = 0;  // per dispatch
  uint64_t tail_ns = 0;                     // wall end - the last job's end, summed
  uint64_t span_ns = 0;                     // the first job's start to the last job's end, summed
  std::vector<Job> dearest;
} g_w;
uint64_t g_window_start = 0;

void Report(uint64_t now) {
  if (!g_window_start) g_window_start = now;
  if (now - g_window_start < 10'000'000'000ull) return;
  const double secs = double(now - g_window_start) / 1e9;
  g_window_start = now;
  Window& w = g_w;
  if (w.dispatches) {
    REXLOG_INFO("[lightacc] 10 s: {:.1f} dispatches a s, {:.1f} jobs a dispatch; jobs {:.2f} ms a dispatch ({:.1f} us "
                "mean, dearest {:.2f} ms), dispatch wall {:.2f} ms (jobs first start to last end {:.2f}), the jobs fill {:.0f} % of 4 threads over that span, the dearest job "
                "started at {:.0f} % of the wall on average, the wall ends {:.2f} ms after the last job",
                w.dispatches / secs, double(w.jobs) / w.dispatches, w.job_ns / 1e6 / w.dispatches,
                w.jobs ? w.job_ns / 1e3 / w.jobs : 0.0, w.max_job_ns / 1e6, w.wall_ns / 1e6 / w.dispatches, w.span_ns / 1e6 / w.dispatches,
                100.0 * w.fill_sum / w.dispatches, 100.0 * w.last_start_sum / w.dispatches,
                w.tail_ns / 1e6 / w.dispatches);
    std::sort(w.dearest.begin(), w.dearest.end(), [](const Job& a, const Job& b) { return a.ns > b.ns; });
    for (size_t i = 0; i < w.dearest.size() && i < 8; ++i)
      REXLOG_INFO("[lightacc]   {:.2f} ms  job {:08X} words {:08X} {:08X}", w.dearest[i].ns / 1e6, w.dearest[i].self,
                  w.dearest[i].w1, w.dearest[i].w2);
  }
  w = Window{};
}

}  // namespace

// The LightAcc job's run (vtable 0x8202A39C slot 1; r3 = the job). Any thread.
REX_HOOK_RAW(sub_8263A280) {
  if (!On()) {
    __imp__sub_8263A280(ctx, base);
    return;
  }
  const uint32_t self = ctx.r3.u32;
  const uint32_t w1 = L32(base, self + 4), w2 = L32(base, self + 8);
  const uint64_t t0 = NowNs();
  __imp__sub_8263A280(ctx, base);
  const uint64_t ns = NowNs() - t0;
  if (!g_dispatch_start.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_jobs.push_back({self, w1, w2, t0, ns});
}

// The dispatch (main thread): queues the jobs and runs the parallel-for twice.
REX_HOOK_RAW(sub_8263FE30) {
  if (!On()) {
    __imp__sub_8263FE30(ctx, base);
    return;
  }
  const uint64_t t0 = NowNs();
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_jobs.clear();
  }
  g_dispatch_start.store(t0, std::memory_order_release);
  __imp__sub_8263FE30(ctx, base);
  const uint64_t t1 = NowNs();
  g_dispatch_start.store(0, std::memory_order_release);
  std::lock_guard<std::mutex> lock(g_mutex);
  Window& w = g_w;
  const uint64_t wall = t1 - t0;
  uint64_t sum = 0, last_end = t0, first_start = t1;
  const Job* dear = nullptr;
  for (const Job& j : g_jobs) {
    sum += j.ns;
    last_end = std::max(last_end, j.start + j.ns);
    first_start = std::min(first_start, j.start);
    if (!dear || j.ns > dear->ns) dear = &j;
  }
  ++w.dispatches;
  w.jobs += g_jobs.size();
  w.job_ns += sum;
  w.wall_ns += wall;
  w.tail_ns += t1 - last_end;
  if (!g_jobs.empty()) w.span_ns += last_end - first_start;
  w.fill_sum += last_end > first_start ? double(sum) / (4.0 * double(last_end - first_start)) : 0.0;
  if (dear) {
    w.max_job_ns = std::max(w.max_job_ns, dear->ns);
    w.last_start_sum += wall ? double(dear->start - t0) / double(wall) : 0.0;
    if (w.dearest.size() < 64) w.dearest.push_back(*dear);
    else {
      auto it = std::min_element(w.dearest.begin(), w.dearest.end(),
                                 [](const Job& a, const Job& b) { return a.ns < b.ns; });
      if (it->ns < dear->ns) *it = *dear;
    }
  }
  g_jobs.clear();
  Report(t1);
}
