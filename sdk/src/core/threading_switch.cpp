/**
 * @file        rex/core/threading_switch.cpp
 * @brief       Thread shim for Horizon: affinity, priority and suspension
 *
 * See threading_switch.h for why this layer exists and for the priority
 * scheme, which is what decides whether the game stutters or not.
 */

#include <rex/platform.h>

#if REX_PLATFORM_SWITCH

#include "threading_switch.h"

/*
 * switch.h is included here, privately. This file uses none of the rex::thread
 * types, so libnx polluting the global namespace (Thread, Timer, Event,
 * Handle...) does no harm. The header above does not include it, precisely so
 * that threading_posix.cpp does not suffer from it.
 */
#include <switch.h>

#include <errno.h>
#include <malloc.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>

#include <cstring>
#include <mutex>
#include <unordered_map>

// ds2-nx (2026-11-21): the fourth core (from sa2-nx / operation-darkness-nx, there from renut-nx and NetherSX2_nx, MIT,
// NaGaa95: source/pthr.c, launcher/fwd/main.c).
#include <atomic>
#include <cstdio>
#include <string>
#include <sys/stat.h>

#include <rex/cvar.h>

REXCVAR_DEFINE_INT32(ds2_system_core, 1, "DS2/Threads",
                     "When the process has the four cores (launched by a forwarder whose NPDM grants CPUs 0-3): 0 = core "
                     "3 left to the system, 1 = core 3 kept out of every thread's mask and given to the uam shader "
                     "compile thread only (ds2_system_core_compile). No effect with the usual three cores")
    .range(0, 1)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(ds2_system_core_npdm, false, "DS2/Threads",
                    "Write sdmc:/atmosphere/contents/<forwarder id>/exefs/main.npdm (an NPDM granting CPUs 0-3, "
                    "Atmosphere's file override) when the game was launched by a Sphaira forwarder of this .nro or by "
                    "ds2_forwarder_id; the next launch has the four cores. Delete that file to go back to three")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(ds2_forwarder_id, "", "DS2/Threads",
                      "Program id (16 hex digits) of a forwarder that launches the game, for ds2_system_core_npdm. "
                      "Empty: only the forwarders Sphaira makes for this .nro")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(ds2_system_core_test, false, "DS2/Threads",
                    "Test of the layout without four cores: the process's highest core (2 with three) stands for core "
                    "3, to run the moves and the mask wrapper in an emulator. Slower on the console")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

/*
 * Registry pthread_t -> Horizon Handle.
 *
 * libnx exposes no way to get the handle of another thread, and the SDK
 * changes the priority and affinity of other threads, so it has to be tracked
 * by hand.
 *
 * Not a hot path: it is touched when threads are created and destroyed, never
 * per frame. A plain mutex is more than enough.
 */
struct Register {
  std::mutex m;
  std::unordered_map<uintptr_t, RexSwitchHandle> map;
};

Register& register_value() {
  static Register r;
  return r;
}

}  // namespace

extern "C" {
/* libnx: the heap size asked for when there is no loader heap override (runtime_switch.cpp sets it). */
extern size_t __nx_heap_size;
}

extern "C" {

void RexSwitchRegisterCurrentThread(void) {
  auto& r = register_value();
  std::lock_guard<std::mutex> lock(r.m);
  r.map[reinterpret_cast<uintptr_t>(pthread_self())] = threadGetCurHandle();
}

void RexSwitchUnregisterCurrentThread(void) {
  auto& r = register_value();
  std::lock_guard<std::mutex> lock(r.m);
  r.map.erase(reinterpret_cast<uintptr_t>(pthread_self()));
}

RexSwitchHandle RexSwitchHandleFor(pthread_t thread) {
  if (pthread_equal(thread, pthread_self()))
    return threadGetCurHandle();

  auto& r = register_value();
  std::lock_guard<std::mutex> lock(r.m);
  auto it = r.map.find(reinterpret_cast<uintptr_t>(thread));
  return it == r.map.end() ? REX_SWITCH_INVALID_HANDLE : it->second;
}

/* --- affinity ---------------------------------------------------------- */

int pthread_getaffinity_np(pthread_t thread, size_t size, cpu_set_t* set) {
  if (set == nullptr || size < sizeof(cpu_set_t))
    return EINVAL;

  RexSwitchHandle h = RexSwitchHandleFor(thread);
  if (h == REX_SWITCH_INVALID_HANDLE)
    return ESRCH;

  s32 preferred = 0;
  u64 mask = 0;
  if (R_FAILED(svcGetThreadCoreMask(&preferred, &mask, h)))
    return EINVAL;

  set->bits = mask;
  return 0;
}

int pthread_setaffinity_np(pthread_t thread, size_t size, const cpu_set_t* set) {
  if (set == nullptr || size < sizeof(cpu_set_t))
    return EINVAL;

  RexSwitchHandle h = RexSwitchHandleFor(thread);
  if (h == REX_SWITCH_INVALID_HANDLE)
    return ESRCH;

  /*
   * Horizon also wants a preferred core. The lowest one in the mask is
   * taken; -1 would mean "whatever it already had", which is not what the
   * POSIX API being imitated asks for.
   */
  s32 preferred = -1;
  for (int i = 0; i < 4; i++) {
    if (set->bits & (1ull << i)) { preferred = i; break; }
  }
  if (preferred < 0)
    return EINVAL;  /* empty mask: POSIX does not allow it either */

  /*
   * Only 4 cores exist. Asking for more is not a caller error (the SDK
   * passes 64-bit masks), so it is trimmed silently.
   */
  const u32 mask = static_cast<u32>(set->bits & 0xF);

  if (R_FAILED(svcSetThreadCoreMask(h, preferred, mask)))
    return EPERM;
  return 0;
}

/*
 * --- priority ------------------------------------------------------------
 *
 * sched_param::sched_priority is passed straight through as the Horizon
 * priority, without inverting the scale. This is deliberate: callers using the
 * REX_SWITCH_PRIO_* constants expect Horizon numbers, where lower means higher
 * priority. Inverting it here to look like POSIX would only turn the priority
 * scheme upside down, which is exactly the bug that causes stutter and audio
 * dropouts.
 */

int pthread_getschedparam(pthread_t thread, int* policy, struct sched_param* param) {
  RexSwitchHandle h = RexSwitchHandleFor(thread);
  if (h == REX_SWITCH_INVALID_HANDLE)
    return ESRCH;

  s32 prio = 0;
  if (R_FAILED(svcGetThreadPriority(&prio, h)))
    return EINVAL;

  if (policy) *policy = SCHED_FIFO;
  if (param) param->sched_priority = prio;
  return 0;
}

int pthread_setschedparam(pthread_t thread, int policy, const struct sched_param* param) {
  (void)policy;
  if (param == nullptr)
    return EINVAL;

  RexSwitchHandle h = RexSwitchHandleFor(thread);
  if (h == REX_SWITCH_INVALID_HANDLE)
    return ESRCH;

  if (R_FAILED(svcSetThreadPriority(h, static_cast<u32>(param->sched_priority))))
    return EPERM;
  return 0;
}

int pthread_attr_setschedpolicy(pthread_attr_t* attr, int policy) {
  (void)attr;
  (void)policy;
  /* Horizon has a single policy. Accepting and doing nothing is correct. */
  return 0;
}

/* --- robust mutexes: they do not exist --------------------------------- */

int pthread_mutexattr_setrobust(pthread_mutexattr_t* attr, int robustness) {
  (void)attr;
  /*
   * PTHREAD_MUTEX_STALLED is accepted (the real behavior), and ROBUST is
   * accepted without providing it: the SDK uses it as a safeguard against a
   * thread dying while holding the mutex, which should not happen in the guest.
   */
  if (robustness != PTHREAD_MUTEX_STALLED && robustness != PTHREAD_MUTEX_ROBUST)
    return EINVAL;
  return 0;
}

int pthread_mutex_consistent(pthread_mutex_t* mutex) {
  (void)mutex;
  return 0;
}

int pthread_mutexattr_getrobust(const pthread_mutexattr_t* attr, int* robustness) {
  (void)attr;
  if (robustness) *robustness = PTHREAD_MUTEX_STALLED;
  return 0;
}

/*
 * --- suspension ----------------------------------------------------------
 *
 * The SDK suspends threads by sending them a signal. Horizon does not deliver
 * signals, so that cannot work however much shimming is added: the system
 * mechanism has to be used.
 *
 * A difference in semantics worth knowing: svcSetThreadActivity stops the
 * thread wherever it is, not at a safe point chosen by the thread itself. For
 * what the SDK does with this (suspending guest threads, which is what the
 * original console did) that is correct. For any use that needs the thread to
 * stop at a specific place, it is not.
 */

int RexSwitchPauseThread(pthread_t thread) {
  RexSwitchHandle h = RexSwitchHandleFor(thread);
  if (h == REX_SWITCH_INVALID_HANDLE)
    return ESRCH;
  if (pthread_equal(thread, pthread_self()))
    return EDEADLK;  /* pausing oneself cannot be undone */
  return R_SUCCEEDED(svcSetThreadActivity(h, ThreadActivity_Paused)) ? 0 : EPERM;
}

int RexSwitchResumeThread(pthread_t thread) {
  RexSwitchHandle h = RexSwitchHandleFor(thread);
  if (h == REX_SWITCH_INVALID_HANDLE)
    return ESRCH;
  return R_SUCCEEDED(svcSetThreadActivity(h, ThreadActivity_Runnable)) ? 0 : EPERM;
}

/* --- priority of the current thread ------------------------------------ */

uint32_t RexSwitchCurrentThreadId(void) {
  /* The current thread's handle serves as a unique id, stable while it lives. */
  return static_cast<uint32_t>(threadGetCurHandle());
}

/*
 * threadGetSelf() only returns something for threads that libnx created with threadCreate. Ours
 * come from pthread_create (rex::thread::Thread::Create -> PosixThread), so if the TLS does not carry
 * libnx's ThreadVars, this used to be a silent no-op: the priority was not applied and the log said
 * it was, because it only printed the cvar value.
 *
 * CUR_THREAD_HANDLE (0xFFFF8000) is the pseudo-handle that the Horizon kernel always understands as
 * "the calling thread", wherever it came from. The result is returned so that it can be checked in
 * the log instead of assumed.
 */
bool RexSwitchSetCurrentThreadPriorityOk(int priority) {
  Thread* yo = threadGetSelf();
  Handle h = (yo != nullptr) ? yo->handle : CUR_THREAD_HANDLE;
  if (R_SUCCEEDED(svcSetThreadPriority(h, static_cast<u32>(priority)))) {
    return true;
  }
  if (h != CUR_THREAD_HANDLE) {
    return R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, static_cast<u32>(priority)));
  }
  return false;
}

int RexSwitchGetCurrentThreadPriority(void) {
  s32 priority = -1;
  if (R_FAILED(svcGetThreadPriority(&priority, CUR_THREAD_HANDLE))) return -1;
  return priority;
}

void RexSwitchSetCurrentThreadPriority(int priority) {
  (void)RexSwitchSetCurrentThreadPriorityOk(priority);
}

/*
 * Preferred core of the current thread.
 *
 * All our threads run with "preferred core -1", which on Horizon means the process default core:
 * the same one for all of them. With the ring at 94.7 % of a core and the game's main thread at
 * 88.2 %, both prefer the same place and the kernel has to keep moving them. Each migration throws
 * away the thread's L1 and part of its L2, and that does not show in the mean: it shows in the
 * variance, which is exactly what the player notices.
 *
 * The mask is not touched. The thread's existing mask is passed, so this only says "start here",
 * not "you may only run here": if the core is busy, the kernel can still move the thread. That is
 * why it cannot cause starvation, which is what makes real affinity pinning dangerous.
 *
 * Returns false if the kernel does not accept it (for example if the core is not in the process
 * mask: that is the "Too few processor cores" error seen when trying to use the fourth core).
 */
bool RexSwitchSetCurrentThreadCore(int core) {
  Thread* yo = threadGetSelf();
  Handle h = (yo != nullptr) ? yo->handle : CUR_THREAD_HANDLE;
  s32 preferred = 0;
  u64 mask = 0;
  if (R_FAILED(svcGetThreadCoreMask(&preferred, &mask, h))) {
    if (h == CUR_THREAD_HANDLE ||
        R_FAILED(svcGetThreadCoreMask(&preferred, &mask, CUR_THREAD_HANDLE))) {
      return false;
    }
    h = CUR_THREAD_HANDLE;
  }
  if (core >= 0 && (mask & (u64(1) << core)) == 0) {
    return false;  // that core is not this process's: do not force it
  }
  return R_SUCCEEDED(svcSetThreadCoreMask(h, core, mask));
}

// ds2-nx (2026-11-24): the process's cores (core 3 too when the forwarder's NPDM grants it). The masks below were cut
// to 0x7, so a rule naming core 3 alone (ds2_guest_thread_cores "Havok Job:0x8") was refused whole; a wider mask loses
// core 3 anyway in __wrap_svcSetThreadCoreMask (ds2_system_core keeps it for masks of one core only). The 2026-11-23
// "workers on core 3" run (0xF) therefore ran them on cores 0-2.
static u64 ProcessCoreMask() {
  static const u64 mask = [] {
    u64 m = 0;
    if (R_FAILED(svcGetInfo(&m, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || (m & 0xF) == 0) return u64(0x7);
    return m & 0xF;
  }();
  return mask;
}

bool RexSwitchSetThreadMaskOf(void* native_handle, int preferred, unsigned long long mask) {
  pthread_t thread;
  static_assert(sizeof(thread) == sizeof(native_handle));
  std::memcpy(&thread, &native_handle, sizeof(thread));
  const RexSwitchHandle h = RexSwitchHandleFor(thread);
  const u64 m = u64(mask) & ProcessCoreMask();
  if (h == REX_SWITCH_INVALID_HANDLE || m == 0 || preferred < 0 || !(m & (u64(1) << preferred))) return false;
  return R_SUCCEEDED(svcSetThreadCoreMask(h, preferred, m));
}

bool RexSwitchSetCurrentThreadMask(int preferred, unsigned long long mask) {
  Thread* yo = threadGetSelf();
  Handle h = (yo != nullptr) ? yo->handle : CUR_THREAD_HANDLE;
  s32 current_preferred = 0;
  u64 current = 0;
  if (R_FAILED(svcGetThreadCoreMask(&current_preferred, &current, h))) {
    if (h == CUR_THREAD_HANDLE ||
        R_FAILED(svcGetThreadCoreMask(&current_preferred, &current, CUR_THREAD_HANDLE))) {
      return false;
    }
    h = CUR_THREAD_HANDLE;
  }
  const u64 m = u64(mask) & ProcessCoreMask();  // the process's cores (ds2-nx 2026-11-24: was 0x7)
  if (m == 0 || preferred < 0 || !(m & (u64(1) << preferred))) {
    return false;
  }
  return R_SUCCEEDED(svcSetThreadCoreMask(h, preferred, m));
}

/*
 * The real pin, with the mask reduced to a single core.
 *
 * Measured: a preferred core is not enough. Horizon accepts it and moves the thread anyway (0.24
 * migrations per loop, wherever it is set). This takes the other cores away from the thread.
 *
 * Different from RexSwitchSetCurrentThreadCore and more dangerous: if that core saturates, the
 * thread does not get to run. That is why it sits behind a cvar that is off by default and is
 * checked in the log. See docs/platform-notes.md (Threads).
 */
bool RexSwitchPinCurrentThreadToCore(int core) {
  if (core < 0) {
    return false;
  }
  Thread* yo = threadGetSelf();
  Handle h = (yo != nullptr) ? yo->handle : CUR_THREAD_HANDLE;
  s32 preferred = 0;
  u64 mask = 0;
  if (R_FAILED(svcGetThreadCoreMask(&preferred, &mask, h))) {
    if (h == CUR_THREAD_HANDLE ||
        R_FAILED(svcGetThreadCoreMask(&preferred, &mask, CUR_THREAD_HANDLE))) {
      return false;
    }
    h = CUR_THREAD_HANDLE;
  }
  const u64 that_only = u64(1) << core;
  if ((mask & that_only) == 0) {
    return false;  // that core is not this process's
  }
  return R_SUCCEEDED(svcSetThreadCoreMask(h, core, that_only));
}

/*
 * Which core the calling thread is running on right now. This is what allows counting migrations:
 * it is read on every loop iteration and counted each time it changes. There is no syscall to ask
 * it about another thread, so each thread has to look at itself.
 */
int RexSwitchCurrentCore(void) { return int(svcGetCurrentProcessorNumber()); }

void RexSwitchDescribeThreadFailure(size_t stack_size, char* out, size_t out_len) {
  if (out == nullptr || out_len == 0) {
    return;
  }
  // 1. libnx allocates stack + TLS + reent as one block with memalign(0x1000, ...); 64 KB covers TLS and reent.
  const size_t block = ((stack_size + 0xFFF) & ~size_t(0xFFF)) + 0x10000;
  void* probe = memalign(0x1000, block);
  const bool heap_ok = probe != nullptr;
  free(probe);
  const struct mallinfo mi = mallinfo();
  // With a loader (hbloader) the heap is the loader's, whatever __nx_heap_size says.
  const size_t heap_total = envHasHeapOverride() ? size_t(envGetHeapOverrideSize()) : __nx_heap_size;
  // 2. Room for the stack's mirror in the stack region (then svcMapMemory).
  virtmemLock();
  void* const mirror = virtmemFindStack(block, 0x4000);
  virtmemUnlock();
  // 3. A kernel thread slot (svcCreateThread).
  s64 threads_now = -1;
  s64 threads_cap = -1;
  u64 limit = 0;
  if (R_SUCCEEDED(svcGetInfo(&limit, InfoType_ResourceLimit, CUR_PROCESS_HANDLE, 0)) && limit != 0) {
    svcGetResourceLimitCurrentValue(&threads_now, Handle(limit), LimitableResource_Threads);
    svcGetResourceLimitLimitValue(&threads_cap, Handle(limit), LimitableResource_Threads);
    svcCloseHandle(Handle(limit));
  }
  snprintf(out, out_len,
           "heap %s a %zu KB block (heap %zu MB, arena %zu MB, in use %zu MB, free %zu MB in %zu chunks); "
           "stack region %s; kernel threads %lld of %lld",
           heap_ok ? "has" : "has NO", block >> 10, heap_total >> 20, size_t(mi.arena) >> 20,
           size_t(mi.uordblks) >> 20, size_t(mi.fordblks) >> 20, size_t(mi.ordblks),
           mirror != nullptr ? "has room" : "is FULL", (long long)threads_now, (long long)threads_cap);
}

/*
 * --- the kept core (ds2-nx 2026-11-21; sa2-nx / operation-darkness-nx 2026-11-01; NetherSX2_nx's four-core mode) ---
 *
 * With the four cores (svcGetInfo(InfoType_CoreMask) = 0xF, the forwarder's NPDM), the highest is kept: libnx's
 * pthread_create gives every new thread the whole process mask (__syscall_thread_create: svcSetThreadCoreMask(handle,
 * -1, InfoType_CoreMask)), and __wrap_svcSetThreadCoreMask (--wrap, cmake/rexglue_switch.cmake) takes core 3 out of
 * every mask of more than one core. A request for core 3 alone passes.
 */
namespace {
std::atomic<int> g_sys_state{0};  // 0: not read yet, 1: read
std::atomic<unsigned> g_process_mask{0x7};
std::atomic<int> g_system_core{-1};
std::atomic<unsigned> g_strip_mask{0};
std::mutex g_sys_mutex;

void ReadSystemCore(bool with_cvar) {
  u64 mask = 0;
  if (R_FAILED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || mask == 0) {
    mask = 0x7;
  }
  mask &= 0xF;
  const bool test = with_cvar && REXCVAR_GET(ds2_system_core_test) && __builtin_popcountll(mask) >= 2;
  const int top = (__builtin_popcountll(mask) >= 4 || test) ? 63 - __builtin_clzll(mask) : -1;
  const int mode = top < 0 ? 0 : (with_cvar ? int(REXCVAR_GET(ds2_system_core)) : 1);
  g_process_mask.store(unsigned(mask), std::memory_order_relaxed);
  g_system_core.store(mode >= 1 ? top : -1, std::memory_order_relaxed);
  g_strip_mask.store(mode >= 1 ? (1u << top) : 0u, std::memory_order_relaxed);
  g_sys_state.store(1, std::memory_order_release);
}

inline void EnsureSystemCore() {
  if (g_sys_state.load(std::memory_order_acquire) == 0) {
    std::lock_guard<std::mutex> lock(g_sys_mutex);
    if (g_sys_state.load(std::memory_order_relaxed) == 0) ReadSystemCore(false);
  }
}

#include "forwarder_npdm.inc"  // kForwarderNpdm (operation-darkness-nx's tools/forwarder)
std::string g_npdm_status = "not checked";
}  // namespace

Result __real_svcSetThreadCoreMask(Handle handle, s32 preferred_core, u32 affinity_mask);
Result __wrap_svcSetThreadCoreMask(Handle handle, s32 preferred_core, u32 affinity_mask) {
  EnsureSystemCore();
  const u32 strip = g_strip_mask.load(std::memory_order_relaxed);
  if (strip != 0 && (affinity_mask & strip) != 0 && (affinity_mask & ~strip) != 0) {
    affinity_mask &= ~strip;
    if (preferred_core >= 0 && (strip & (1u << preferred_core)) != 0) preferred_core = -1;
  }
  return __real_svcSetThreadCoreMask(handle, preferred_core, affinity_mask);
}

int RexSwitchInitSystemCore(void) {
  {
    std::lock_guard<std::mutex> lock(g_sys_mutex);
    ReadSystemCore(true);
  }
  // The main thread: the forwarder starts it with the whole mask.
  const u32 strip = g_strip_mask.load(std::memory_order_relaxed);
  if (strip != 0) {
    s32 preferred = 0;
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetThreadCoreMask(&preferred, &mask, CUR_THREAD_HANDLE)) && (mask & strip) != 0 &&
        (mask & ~u64(strip)) != 0) {
      svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, u32(mask));  // (the wrapper takes core 3 out)
    }
  }
  return g_system_core.load(std::memory_order_relaxed);
}

unsigned RexSwitchProcessCoreMask(void) {
  EnsureSystemCore();
  return g_process_mask.load(std::memory_order_relaxed);
}

int RexSwitchSystemCore(void) {
  EnsureSystemCore();
  return g_system_core.load(std::memory_order_relaxed);
}

unsigned RexSwitchAppCoreMask(void) {
  EnsureSystemCore();
  return g_process_mask.load(std::memory_order_relaxed) & ~g_strip_mask.load(std::memory_order_relaxed);
}

bool RexSwitchMoveCurrentThreadToSystemCore(int priority) {
  const int core = RexSwitchSystemCore();
  if (core < 0) return false;
  if (R_FAILED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core))) return false;
  if (priority >= 0) (void)RexSwitchSetCurrentThreadPriorityOk(priority);
  return true;
}

// The id Sphaira's "Install Forwarder" gives this .nro's forwarder (sphaira source/owo.cpp): the first 8 bytes of the
// SHA-256 of the path written twice, as 05xxxxxxxxxxx000 or, in native game mode, 01xxxxxxxxxxx000 with bit 12 clear;
// the path with and without "sdmc:" (renut-nx 1.0.0).
extern int __system_argc;
extern char** __system_argv;
static bool SphairaForwarderOfThisNro(u64 program) {
  if (__system_argc <= 0 || !__system_argv || !__system_argv[0] || !__system_argv[0][0]) return false;
  const std::string path = __system_argv[0];
  const std::string rooted = path.rfind("sdmc:", 0) == 0 ? path.substr(5) : path;
  for (const std::string& p : {std::string("sdmc:") + rooted, rooted}) {
    const std::string hashed = p + p;
    u64 digest[4] = {};
    sha256CalculateHash(digest, hashed.data(), hashed.size());
    const u64 h = digest[0];
    if (program == (0x0500000000000000ull | (h & 0x00FFFFFFFFFFF000ull)) ||
        program == (0x0100000000000000ull | (h & 0x00FFFFFFFFFFE000ull)))
      return true;
  }
  return false;
}

int RexSwitchEnsureForwarderNpdm(void) {
  const std::string want_text = REXCVAR_GET(ds2_forwarder_id);
  const u64 want = want_text.empty() ? 0 : std::strtoull(want_text.c_str(), nullptr, 16);
  u64 program = 0;
  const bool got = R_SUCCEEDED(svcGetInfo(&program, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0));
  if (!got || ((want == 0 || program != want) && !SphairaForwarderOfThisNro(program))) {
    char text[160];
    std::snprintf(text, sizeof(text), "not written: launched as %016llX, neither ds2_forwarder_id nor a Sphaira "
                  "forwarder of this .nro", (unsigned long long)program);
    g_npdm_status = text;
    return 0;
  }
  unsigned char npdm[sizeof(kForwarderNpdm)];
  std::memcpy(npdm, kForwarderNpdm, sizeof(npdm));
  std::memcpy(npdm + kForwarderNpdmAci0 + 0x10, &program, 8);
  std::memcpy(npdm + kForwarderNpdmAcid + 0x210, &program, 8);
  std::memcpy(npdm + kForwarderNpdmAcid + 0x218, &program, 8);
  char dir[96], path[128];
  std::snprintf(dir, sizeof(dir), "sdmc:/atmosphere/contents/%016llX/exefs", (unsigned long long)program);
  std::snprintf(path, sizeof(path), "%s/main.npdm", dir);
  if (FILE* f = std::fopen(path, "rb")) {
    unsigned char have[sizeof(npdm) + 1];
    const size_t n = std::fread(have, 1, sizeof(have), f);
    std::fclose(f);
    if (n == sizeof(npdm) && std::memcmp(have, npdm, sizeof(npdm)) == 0) {
      g_npdm_status = std::string("in place: ") + path;
      return 1;
    }
    g_npdm_status = std::string("another file is there, left alone: ") + path;
    return 0;
  }
  if (!REXCVAR_GET(ds2_system_core_npdm)) {
    g_npdm_status = std::string("not written (ds2_system_core_npdm off): ") + path;
    return 0;
  }
  char part[96];
  for (const char* sub : {"sdmc:/atmosphere", "sdmc:/atmosphere/contents"}) mkdir(sub, 0777);
  std::snprintf(part, sizeof(part), "sdmc:/atmosphere/contents/%016llX", (unsigned long long)program);
  mkdir(part, 0777);
  mkdir(dir, 0777);
  FILE* f = std::fopen(path, "wb");
  const bool ok = f && std::fwrite(npdm, 1, sizeof(npdm), f) == sizeof(npdm);
  if (f) std::fclose(f);
  g_npdm_status = std::string(ok ? "written (launch the forwarder again for the four cores): " : "NOT written: ") + path;
  return ok ? 2 : -1;
}

void RexSwitchSystemCoreDescribe(char* out, size_t out_len) {
  if (!out || !out_len) return;
  std::snprintf(out, out_len, "process cores 0x%X, kept core %d (ds2_system_core; game threads on 0x%X); forwarder NPDM %s",
                RexSwitchProcessCoreMask(), RexSwitchSystemCore(), RexSwitchAppCoreMask(), g_npdm_status.c_str());
}

}  // extern "C"

#endif  /* REX_PLATFORM_SWITCH */
