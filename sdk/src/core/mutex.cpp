/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2015 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/thread/mutex.h>
#include <rex/latched_switch.h>

#include <atomic>
#include <chrono>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/thread.h>

REXCVAR_DEFINE_INT32(kernel_global_lock_diag_ms, 0, "Kernel",
                     "Diagnostic: log every wait for the global critical region longer than this many ms, with the "
                     "call site and thread of its owner at the time (0 = off)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::thread {

std::recursive_mutex& global_critical_region::mutex() {
  static std::recursive_mutex global_mutex;
  return global_mutex;
}

std::recursive_mutex& filesystem_critical_region::mutex() {
  static std::recursive_mutex fs_mutex;
  return fs_mutex;
}

namespace {
std::atomic<void*> g_owner_site{nullptr};
std::atomic<uint32_t> g_owner_thread{0};
std::atomic<int64_t> g_owner_since{0};
int64_t NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace

std::unique_lock<std::recursive_mutex> global_critical_region::AcquireTimed(void* site) {
  static std::atomic<int64_t> diag_ms_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t diag_ms = int32_t(rex::LatchedInt(diag_ms_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(kernel_global_lock_diag_ms)); }));
  std::unique_lock<std::recursive_mutex> lock(mutex(), std::defer_lock);
  if (diag_ms <= 0) {
    lock.lock();
    return lock;
  }
  if (!lock.try_lock()) {
    void* owner_site = g_owner_site.load(std::memory_order_relaxed);
    const uint32_t owner_thread = g_owner_thread.load(std::memory_order_relaxed);
    const int64_t owner_since = g_owner_since.load(std::memory_order_relaxed);
    const int64_t t0 = NowUs();
    lock.lock();
    const int64_t waited = NowUs() - t0;
    if (waited >= int64_t(diag_ms) * 1000) {
      static std::atomic<uint32_t> logged{0};
      if (logged.fetch_add(1, std::memory_order_relaxed) < 200)
        REXLOG_WARN("[global lock] thread {:08X} (site {}) waited {:.1f} ms; owner then thread {:08X} from site {} "
                    "for {:.1f} ms before", current_thread_id(), site, waited / 1000.0, owner_thread, owner_site,
                    (t0 - owner_since) / 1000.0);
    }
  }
  g_owner_site.store(site, std::memory_order_relaxed);
  g_owner_thread.store(current_thread_id(), std::memory_order_relaxed);
  g_owner_since.store(NowUs(), std::memory_order_relaxed);
  return lock;
}

}  // namespace rex::thread
