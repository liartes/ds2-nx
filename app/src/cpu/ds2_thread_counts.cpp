// Dark Souls II: the game's worker thread counts (ds2-nx, 2026-11-25, the user: "can we change the number of workers
// and job threads? many threads run on 3 cores").
//
// Havok's job thread pool (hkJobThreadPool-like): sub_831A91F8(pool, cinfo) reads the number of threads at cinfo + 4
// (at most 11), each thread's hardware thread from cinfo + 16 / + 20 (else i % 3 * 2 + ...), and makes them in a loop
// with sub_831A8E80 as their body (the job loop: sub_83199FB0, the same queue the main thread also takes jobs from).
// Dark Souls II asks for 5. ds2_havok_job_threads = N (1-11; 0: the game's) lowers that count before the call: the
// pool is made with N threads, as if the game had asked for them.
//
// The task scheduler's workers (MtTaskWorkerThread): sub_82F1AC50(scheduler, cinfo) reads their count at cinfo + 0 (at
// most 8), keeps it at scheduler + 68 (which the parallel-fors use), and makes each with sub_82F47078 (its hardware
// thread from cinfo + 8 + 4 i). Dark Souls II asks for 3. ds2_task_workers = N (1-8; 0: the game's) lowers it.
//
// ds2_havok_thread_cores: Havok's job threads' cores, set by each one at the start of its body (sub_831A8E80).
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>

REXCVAR_DEFINE_INT32(ds2_havok_job_threads, 0, "DS2/CPU",
                     "Havok's job thread pool made with at most this many threads (the game asks for 5); 0 = the game's")
    .range(0, 11)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(ds2_task_workers, 0, "DS2/CPU",
                     "The task scheduler made with at most this many MtTaskWorker threads (the game asks for 3); 0 = "
                     "the game's")
    .range(0, 8)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(ds2_havok_thread_cores, 0, "DS2/CPU",
                     "The cores of Havok's job threads as a mask (6 = cores 1-2), set by each thread itself as it "
                     "starts its job loop (their names are garbage: ds2_guest_thread_cores cannot find them); 0 = the "
                     "layout's")
    .range(0, 15)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_831A91F8);
REX_EXTERN(__imp__sub_82F1AC50);
REX_EXTERN(__imp__sub_831A8E80);

namespace rex::system {
void SetCurrentGuestThreadCores(uint32_t mask);  // sdk/src/system/xthread.cpp
}

namespace {
// Lowers the big-endian count at `at` to `want` (when asked for more); returns what the game asked for.
int32_t LowerCount(uint8_t* base, uint32_t at, int32_t want, const char* what, const char* key) {
  uint32_t v;
  std::memcpy(&v, base + at, 4);
  const int32_t asked = int32_t(__builtin_bswap32(v));
  if (want > 0 && asked > want) {
    const uint32_t n = __builtin_bswap32(uint32_t(want));
    std::memcpy(base + at, &n, 4);
    REXLOG_WARN("[threads] {}: {} threads instead of the game's {} ({})", what, want, asked, key);
  }
  return asked;
}
}  // namespace

REX_HOOK_RAW(sub_831A91F8) {
  const int32_t want = REXCVAR_GET(ds2_havok_job_threads);
  if (want > 0 && ctx.r4.u32) LowerCount(base, ctx.r4.u32 + 4, want, "Havok's job thread pool", "ds2_havok_job_threads");
  __imp__sub_831A91F8(ctx, base);
}

REX_HOOK_RAW(sub_82F1AC50) {
  const int32_t want = REXCVAR_GET(ds2_task_workers);
  if (want > 0 && ctx.r4.u32) LowerCount(base, ctx.r4.u32, want, "the task scheduler's workers", "ds2_task_workers");
  __imp__sub_82F1AC50(ctx, base);
}

// sub_831A8E80: a Havok job thread's body (its job loop), run once per thread for its whole life.
REX_HOOK_RAW(sub_831A8E80) {
  const int32_t cores = REXCVAR_GET(ds2_havok_thread_cores);
  if (cores > 0) rex::system::SetCurrentGuestThreadCores(uint32_t(cores));
  __imp__sub_831A8E80(ctx, base);
}
