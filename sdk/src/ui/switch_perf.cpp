/**
 * @file        switch_perf.cpp
 * @brief       Performance measurement on the console, without a debugger
 *
 * The first boot that reached the title screen ran at 5-10 fps, with two cores at 97% and the
 * GPU at 99.7% according to the Horizon OC monitor. That does not tell what to optimize: it takes
 * knowing which thread spends the CPU and in which function. Horizon has no perf and no debugger
 * on a retail console, so it is measured from inside. Every 10 s a report is appended to
 * <NRO folder>/logs/rex/rex_profile.log:
 *
 *  - Game FPS: guest presents (IssueSwap).
 *  - Faults per second by type: each one costs an exception, or two with the resume through the
 *    kernel.
 *  - Exact CPU of each thread: the kernel keeps each thread's CPU time (svcGetInfo with
 *    InfoType_ThreadTickCount, 13.0.0+), with its priority, its preferred core and its core mask.
 *  - Where it is spent: sampling at 1 kHz. A high-priority thread pauses a busy thread
 *    (svcSetThreadActivity), reads its pc, its lr and its stack through the x29 chain
 *    (svcGetThreadContext3) and resumes it. The stacks also tell what a thread stopped in the
 *    kernel is waiting for. Addresses come out as image+0x...; they are translated with addr2line
 *    on the ELF.
 *
 * Threads: by wrapping libnx's threadCreate and threadClose (--wrap in rexglue_switch.cmake). Every
 * thread goes through there, pthread ones included, so Mesa's and the SDK's show up too. The name
 * comes from pthread_setname_np (switch_libc_supplement.c).
 *
 * libnx calls: also with --wrap, the calls that cost IPC or walk memory are counted, along with the
 * time the calling thread spends inside: fences (zero-timeout queries and waits), submission
 * kickoffs, new NvMaps (with and without CPU cache), GPU addresses and mappings, armDCacheClean, the
 * window queue and svcSleepThread. Every fence query is at least one ioctl even when the GPU has
 * already finished (see docs/platform-notes.md), so the count per second is needed before changing
 * anything.
 *
 * Careful with the pause: while a thread is paused nothing is done that could take a lock (no
 * malloc, no stdio): if the paused thread held it, this one would wait forever. Between pause and
 * resume there are only system calls. If pausing fails (for example because the SDK had already
 * suspended the thread) it is left alone: resuming it would break that suspension.
 *
 * It goes in the executable (rexglue_switch_startup): the SDK calls RexSwitchPerfCount from
 * libraries, and the wrappers have to be defined before libnx.a enters the link.
 */

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include <switch.h>

#include "rex/ui/switch_apm.h"
#include "rex/ui/switch_saltynx.h"
#include "rex/ui/switch_sysclk.h"

#include <string_view>

// The cvar registry, by name only (rex/cvar.h needs include paths this file is not built with).
namespace rex::cvar {
std::string GetFlagByName(std::string_view name);
enum class Source;  // rex/cvar.h: kDefault (0) = the compiled default, then config, environment, command line, runtime
Source GetFlagSource(std::string_view name);
}

extern "C" {
void _start(void);
/* rexglue log folder, ending in '/' (switch_crash_hooks.c), and its creation (only when something is written). */
const char* RexSwitchLogDir(void);
void RexSwitchEnsureLogDir(void);
/*
 * From the guest memory core (guest_memory_switch.cpp): how much backing is
 * committed and how much is mapped in total, counting the 360 mirrors.
 */
size_t RexGmCommittedBytes(void);
size_t RexGmMappedBytes(void);
int RexGmRefusalText(char* text, size_t size);
/* 0 = untested, 1 = permissions (watched pages readable), 2 = unmapping. */
int RexGmProtectionMode(void);
Result __real_threadCreate(Thread* t, ThreadFunc entry, void* arg, void* stack_mem,
                           size_t stack_sz, int prio, int cpuid);
Result __real_threadClose(Thread* t);
Result __real_nvFenceWait(NvFence* f, s32 timeout_us);
Result __real_nvGpuChannelKickoff(NvGpuChannel* c);
Result __real_nvMapCreate(NvMap* m, void* cpu_addr, u32 size, u32 align, NvKind kind, bool is_cpu_cacheable);
Result __real_nvAddressSpaceAllocFixed(NvAddressSpace* a, bool sparse, u64 size, iova_t iova);
Result __real_nvioctlNvhostAsGpu_MapBufferEx(u32 fd, u32 flags, u32 kind, u32 nvmap_handle, u32 page_size,
                                             u64 buffer_offset, u64 mapping_size, u64 input_offset, u64* offset);
void __real_armDCacheClean(void* addr, size_t size);
Result __real_nwindowQueueBuffer(NWindow* nw, s32 slot, const NvMultiFence* fence);
Result __real_bqDequeueBuffer(Binder* b, bool async, u32 width, u32 height, s32 format, u32 usage, s32* buf,
                              NvMultiFence* fence);
void __real_svcSleepThread(s64 nano);
}

namespace {

constexpr size_t kMaxThreads = 160;
constexpr u64 kSampleIntervalNs = 1000000ULL;  // 1 ms
constexpr u64 kSecondNs = 1000000000ULL;      // tick for the console overlays

/* internal resolution published to the overlays. The game sets it when choosing the video mode. */
std::atomic<uint32_t> g_resolution{(1280u << 16) | 720u};
constexpr u64 kPassiveIntervalNs = 100000000ULL;  // 100 ms, without pausing threads
// Next to the rexglue logs, in <NRO folder>/logs/rex/.
std::string StackFlagPath() {
  return std::string(RexSwitchLogDir()) + "stacks_profile.flag";
}
constexpr u64 kReportSeconds = 10;
/*
 * Let the game start first. This only delays stack sampling and the first report, which read the
 * SD and pause threads. The console overlays (FPS and resolution) are published from second zero:
 * see the warm-up loop in ProfilerMain.
 */
constexpr u64 kStartDelayNs = 8000000000ULL;
constexpr size_t kMaxSamples = 1 << 15;
// ds2-nx (2026-11-23): 40 frames (was 10), as image offsets (u32): the game's own call chains are deeper than ten
// recompiled functions, and the inclusive costs of the CPU study (tools/linux/samples_report.py) need the whole chain.
// The recompiled code keeps no x29 chain (it uses x29 as a general register), so the focused threads' frames come from
// a scan of their host stack instead (ScanStack): every word that points just after a BL or BLR in the image, from sp
// up, at most kScanBytes; the report validates them against the call targets offline.
constexpr size_t kFrames = 40;
constexpr u64 kScanBytes = 48 * 1024;
// ds2-nx (2026-11-23): focus mode (switch_profile_focus) samples these threads at every tick and holds more samples.
constexpr size_t kMaxSamplesFocus = 49152;  // ~190 bytes each: 9 MB, only in focus mode
// 0-32 renderer/audio counters (see RexSwitchPerfAdd); 40-55 host-runtime overhead (include/rex/sys_counters.h).
constexpr unsigned kCounterCount = 64;
// In <NRO folder>/logs/rex/ (switch_crash_hooks.c computes it at startup).
// ds2-nx (2026-10-17): a session with stack sampling writes rex_profile_stacks.log, so the next plain session (a PGO
// collection, say) does not overwrite the one profile that has stacks. Set once by ProfilerMain before the first write.
std::atomic<bool> g_report_stacks{false};
std::string ReportPath() {
  return std::string(RexSwitchLogDir()) +
         (g_report_stacks.load(std::memory_order_relaxed) ? "rex_profile_stacks.log" : "rex_profile.log");
}

struct Slot {
  std::atomic<u32> handle{0};
  char name[32]{};
  // Only the profiler thread touches these:
  u32 seen = 0;
  u64 last_ticks = 0;
  bool busy = true;
  double cpu = 0.0;
};
Slot g_slots[kMaxThreads];
// Exclusive core for the hottest guest thread (the game's main thread): -1 = off. See ApplyExclusiveCore.
std::atomic<int> g_exclusive_core{-1};
std::atomic<bool> g_light_core{false};
std::atomic<bool> g_core_render{false};

struct Sample {
  u64 pc;
  u64 lr;
  u32 frames[kFrames];  // return addresses along the x29 chain (or the stack scan's), image offsets; 0 = none
  u16 slot;
  u8 scanned;  // ds2-nx (2026-11-23): frames from ScanStack
  u64 tick;  // when it was taken (armGetSystemTick), to separate those from long frames
};

/*
 * Long frame windows. The renderer calls RexSwitchPerfHitch with the interval of every frame over
 * 45 ms; the report separates the samples taken inside those intervals and says what each thread was
 * doing right then (section "during the hitches"). Only works with stacks_profile.flag.
 */
constexpr size_t kMaxHitches = 256;
struct WindowHitch {
  u64 start;
  u64 end;
};
WindowHitch g_hitches[kMaxHitches];
std::atomic<u32> g_num_hitches{0};
// ds2-nx (2026-11-23): on the heap, only when stacks are sampled (it was a 3.6 MB static array in every build).
Sample* g_samples = nullptr;
size_t g_sample_cap = 0;
size_t g_sample_count = 0;

/*
 * ds2-nx (2026-11-23, the CPU study): two sampling options for a finer picture of a few threads.
 *  - switch_profile_focus: name prefixes (comma-separated, e.g. "Main XThread,MtTaskWorker"): those threads are sampled
 *    at every tick (1 kHz each) instead of one thread of ~50 in turn (the main thread got ~12 samples a second); the
 *    others are still sampled in turn, but only those that used 1 % of a core or more in the last interval.
 *  - switch_profile_raw: every sample, the threads and the game thread's frame marks (RexSwitchPerfFrame) appended to
 *    logs/rex/samples.bin at each report, for tools/linux/samples_report.py (inclusive costs, call trees, the long
 *    frames against the others). Image offsets as u32.
 * The profiler thread moves to core 3 in focus mode when the process has it (ds2_system_core): off the main thread's
 * core 0, where its 0x2A priority preempted the game at every tick.
 */
std::vector<std::string> g_focus_prefixes;
bool g_focus_slot[kMaxThreads] = {};
bool g_raw = false;
constexpr size_t kMaxFrameMarks = 1 << 13;  // a ring: 8192 Swaps, 4.5 minutes at 30 fps between two reports
u64 g_frame_marks[kMaxFrameMarks];
std::atomic<u64> g_num_frame_marks{0};
u64 g_frame_marks_read = 0;  // the profiler thread's

std::atomic<u64> g_counters[kCounterCount];

/*
 * Wrapped libnx calls (see the file header): how many, how much time inside and, where it makes
 * sense, how many bytes. They are constant-initialized, so they are valid even if someone calls
 * before the constructors.
 */
enum : unsigned {
  kFenceQuery,     // nvFenceWait with wait 0
  kFenceWait,       // nvFenceWait with wait
  kKickoff,           // nvGpuChannelKickoff
  kNvMapCached,     // nvMapCreate with CPU cache
  kNvMapNoCache,     // nvMapCreate without CPU cache
  kReserveAddress,  // nvAddressSpaceAllocFixed
  kMappingGpu,          // nvioctlNvhostAsGpu_MapBufferEx
  kCacheClean,        // armDCacheClean
  kQueueBuffer,       // nwindowQueueBuffer
  kDequeueBuffer,     // bqDequeueBuffer
  kSleep0,            // svcSleepThread(0)
  kSleepYield,        // svcSleepThread(-1 o -2)
  kSleepShort,        // up to 1 ms
  kSleepLong,        // over 1 ms
  kCallsCount,
};
struct Calls {
  std::atomic<u64> n{0};
  std::atomic<u64> ticks{0};
  std::atomic<u64> bytes{0};
};
Calls g_calls[kCallsCount];

inline void Note(unsigned id, u64 from, u64 bytes = 0) {
  const u64 ticks = armGetSystemTick() - from;
  Calls& l = g_calls[id];
  l.n.fetch_add(1, std::memory_order_relaxed);
  l.ticks.fetch_add(ticks, std::memory_order_relaxed);
  if (bytes) {
    l.bytes.fetch_add(bytes, std::memory_order_relaxed);
  }
}

/*
 * Automatic A/B tests. Each report (10 s) removes one part of the GPU work: those commands (draw or
 * dispatch) stop being recorded, but everything else stays the same, so the state does not break.
 * The image looks wrong while the mode lasts; that is expected. If with "nothing" it is just as
 * slow, the cost is not in the work but in something fixed (submissions, driver).
 */
struct Mode {
  u32 mask;
  const char* name;
};
constexpr Mode kModes[] = {
    {0, "normal"},
    {1, "no draws"},
    {2, "no transfers"},
    {4, "no resolves"},
    {8, "no texture loads"},
    {16, "no presentation effect"},
    {32, "no tile dispatch"},
    {63, "nothing"},
};
constexpr size_t kModeCount = sizeof(kModes) / sizeof(kModes[0]);

/*
 * A/B tests, started by hand
 *
 * They used to be enabled with this constant and rotate on their own from startup. That is no good:
 * the game takes a while to reach a race, and on the way it spent its time in modes with drawing
 * turned off. Once they were left on by mistake and the game did not even reach the title screen.
 *
 * Now the player starts the rotation with L+R+ZL from inside the race, which is the only place where
 * the measurement is useful. From then on it removes one part of the GPU work per report, goes once
 * through the eight modes and returns to "normal".
 *
 * How to read it. If with "nothing" the game is just as slow, the cost is not in the GPU work but
 * in something fixed: submissions, the driver, or the guest itself. If FPS shoots up, the mode where
 * it rises most points to the culprit.
 */
std::atomic<bool> g_ab_active{false};
std::atomic<u32> g_skip_mask{0};

extern "C" void RexSwitchPerfToggleAb(void) {
  const bool new_value = !g_ab_active.load(std::memory_order_relaxed);
  g_ab_active.store(new_value, std::memory_order_relaxed);
  if (!new_value) {
    g_skip_mask.store(0, std::memory_order_relaxed);
  }
}

/*
 * Horizon limits how much memory a process may map (LimitableResource_Memory). Our
 * guest memory model maps each chunk several times (the shadow and once per 360
 * view), so that limit is the real ceiling, not free memory. When it runs out,
 * even committing 4 KB fails with 2001-0103 (resource exhausted).
 */
void LimitOfMapping(u64* used_mb, u64* cap_mb, u64* process_mb, u64* total_mb) {
  *used_mb = *cap_mb = *process_mb = *total_mb = 0;
  u64 v = 0;
  if (R_SUCCEEDED(svcGetInfo(&v, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0))) {
    *process_mb = v >> 20;
  }
  if (R_SUCCEEDED(svcGetInfo(&v, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0))) {
    *total_mb = v >> 20;
  }
  Handle reslimit = INVALID_HANDLE;
  if (R_FAILED(svcGetInfo(&v, InfoType_ResourceLimit, CUR_PROCESS_HANDLE, 0))) {
    return;
  }
  reslimit = static_cast<Handle>(v);
  s64 actual = 0, cap = 0;
  if (R_SUCCEEDED(svcGetResourceLimitCurrentValue(&actual, reslimit, LimitableResource_Memory))) {
    *used_mb = static_cast<u64>(actual) >> 20;
  }
  if (R_SUCCEEDED(svcGetResourceLimitLimitValue(&cap, reslimit, LimitableResource_Memory))) {
    *cap_mb = static_cast<u64>(cap) >> 20;
  }
  svcCloseHandle(reslimit);
}

u64 g_base = 0, g_text_lo = 0, g_text_hi = 0;
Thread g_thread;

void Register(Handle h) {
  if (!h) {
    return;
  }
  for (auto& s : g_slots) {
    u32 expected = 0;
    if (s.handle.compare_exchange_strong(expected, h)) {
      s.name[0] = 0;
      return;
    }
  }
}

void Unregister(Handle h) {
  if (!h) {
    return;
  }
  for (auto& s : g_slots) {
    u32 expected = h;
    if (s.handle.compare_exchange_strong(expected, 0)) {
      return;
    }
  }
}

bool InText(u64 addr) { return addr >= g_text_lo && addr < g_text_hi; }

void PrintAddr(FILE* f, u64 addr) {
  if (InText(addr)) {
    std::fprintf(f, "image+0x%" PRIx64, addr - g_base);
  } else {
    std::fprintf(f, "0x%016" PRIx64, addr);
  }
}

/*
 * Is the pc right after a system call? Then the thread is waiting in the kernel,
 * not using CPU.
 */
bool AfterSvc(u64 pc) {
  if (!InText(pc) || pc < g_text_lo + 4) {
    return false;
  }
  // A thread blocked in the kernel reports either the svc itself or the instruction after it as its pc
  // (on this firmware the svc itself: every thread showed 0 % in the kernel with only the pc - 4 check).
  auto is_svc = [](u32 insn) { return (insn & 0xFFE0001Fu) == 0xD4000001u; };
  return is_svc(*reinterpret_cast<const u32*>(pc - 4)) ||
         (InText(pc + 4) && is_svc(*reinterpret_cast<const u32*>(pc)));
}

struct Count {
  u64 addr;
  u32 n;
};

std::vector<Count> Histogram(std::vector<u64>& addrs) {
  std::sort(addrs.begin(), addrs.end());
  std::vector<Count> out;
  for (u64 a : addrs) {
    if (out.empty() || out.back().addr != a) {
      out.push_back({a, 1});
    } else {
      ++out.back().n;
    }
  }
  std::sort(out.begin(), out.end(), [](const Count& x, const Count& y) { return x.n > y.n; });
  return out;
}

/*
 * Exclusive core (RexSwitchPerfExclusiveCore): once the hottest guest thread ("XThread...", the game's main
 * thread in gameplay) uses more than 60 % of a core, it is pinned to core K alone and every other registered
 * thread loses core K from its mask (threads pinned to K alone are left alone). Re-applied at every report
 * so that threads created later move off K too. Same work, different placement: the main thread no longer
 * shares its core with the ring thread and the C20 worker, which run at a higher priority (0x2C < 0x3B).
 */
void ApplyExclusiveCore(FILE* f, const std::vector<size_t>& order) {
  static u32 pinned = 0;
  const int k = g_exclusive_core.load(std::memory_order_relaxed);
  if (k < 0 || k > 2) return;
  const u64 bit = 1ull << k;
  if (!pinned) {
    for (size_t i : order) {
      const Slot& s = g_slots[i];
      if (std::strncmp(s.name, "XThread", 7) != 0) continue;
      if (s.cpu < 60.0) break;
      if (R_SUCCEEDED(svcSetThreadCoreMask(s.handle.load(), k, bit))) {
        pinned = s.handle.load();
        std::fprintf(f, "-- exclusive core %d for \"%s\" (CPU %.1f%%)\n", k, s.name, s.cpu);
      }
      break;
    }
    if (!pinned) return;
  }
  // 20 + K: also raise the second-hottest guest thread (UE3's render thread, the main thread's critical
  // path since C45) above the ring thread and the C20 worker (0x2C), which preempted it on cores 0-1.
  static u32 raised = 0;
  if (g_core_render.load(std::memory_order_relaxed) && !raised) {
    for (size_t i : order) {
      const Slot& s = g_slots[i];
      if (s.handle.load() == pinned || std::strncmp(s.name, "XThread", 7) != 0) continue;
      if (s.cpu < 35.0) break;
      if (R_SUCCEEDED(svcSetThreadPriority(s.handle.load(), 0x2B))) {
        raised = s.handle.load();
        std::fprintf(f, "-- priority 0x2B for \"%s\" (CPU %.1f%%)\n", s.name, s.cpu);
      }
      break;
    }
  }
  const bool light = g_light_core.load(std::memory_order_relaxed);
  for (size_t i = 0; i < kMaxThreads; ++i) {
    const u32 h = g_slots[i].handle.load();
    if (!h || h == pinned) continue;
    s32 preferred = -1;
    u64 mask = 0;
    if (R_FAILED(svcGetThreadCoreMask(&preferred, &mask, h))) continue;
    // Light guest threads (audio, streaming: under 35 % of a core) may use the main thread's spare time on K,
    // which leaves cores 0-1 to the ring and render threads. Same priority as the main thread (0x3B): they
    // only run on K while it waits.
    if (light && std::strncmp(g_slots[i].name, "XThread", 7) == 0 && g_slots[i].cpu < 35.0) {
      if (mask == 0x6 || mask == 0x5 || mask == 0x3) svcSetThreadCoreMask(h, -3, mask | bit);
      continue;
    }
    if (!(mask & bit) || mask == bit) continue;
    const u64 new_entry = mask & ~bit;
    if (preferred == k || (preferred >= 0 && !(new_entry & (1ull << preferred)))) preferred = -1;
    svcSetThreadCoreMask(h, preferred, new_entry);
  }
}

// ds2-nx (2026-11-23): the focused threads' frames: the words of their host stack, from sp up, that point just after a
// BL (0x94000000) or a BLR (0xD63F0000) in the image. Stale return addresses of earlier calls show up too; the report
// keeps those whose call target matches the function below them (tools/linux/samples_report.py). The thread is paused.
void ScanStack(Sample& out, u64 sp, u64 lo, u64 hi) {
  u64 p = (sp + 7) & ~u64(7);
  if (p < lo) p = lo;
  const u64 end = hi - p > kScanBytes ? p + kScanBytes : hi;
  size_t n = 0;
  for (; p + 8 <= end && n < kFrames; p += 8) {
    const u64 v = *reinterpret_cast<const u64*>(p);
    if ((v & 3) != 0 || v < g_text_lo + 4 || v >= g_text_hi) continue;
    const u32 insn = *reinterpret_cast<const u32*>(v - 4);
    if ((insn & 0xFC000000u) == 0x94000000u || (insn & 0xFFFFFC1Fu) == 0xD63F0000u) {
      out.frames[n++] = u32(v - g_base);
    }
  }
  out.scanned = 1;
}

// ds2-nx (2026-11-23): which slots switch_profile_focus names (the profiler thread only).
void RefreshFocus() {
  for (size_t i = 0; i < kMaxThreads; ++i) {
    bool on = false;
    if (g_slots[i].handle.load()) {
      for (const std::string& p : g_focus_prefixes) {
        if (std::strncmp(g_slots[i].name, p.c_str(), p.size()) == 0) {
          on = true;
          break;
        }
      }
    }
    g_focus_slot[i] = on;
  }
}

/*
 * ds2-nx (2026-11-23): the raw samples of one interval, appended to logs/rex/samples.bin (switch_profile_raw).
 * File header (once): "DS2S", u32 version 1, u64 tick frequency, u64 image base, u64 text end.
 * Record: "IVAL", u32 threads, u32 frame marks, u32 samples, u64 tick now, f32 seconds, then
 *   threads  {u16 slot, u16 0, f32 cpu %, s32 priority, s32 preferred core, u64 mask, char name[32]} (64 bytes each),
 *   marks    u64 ticks (the game thread's Swap releases),
 *   samples  {u16 slot, u8 frames, u8 flags (1 = in a system call, 2 = frames from the stack scan), u32 pc, u32 lr,
 *            u64 tick, u32 frames[]} with image offsets (0xFFFFFFFF outside the image).
 */
void WriteRaw(const std::vector<size_t>& order, const std::vector<Sample>& samples, u64 tick_freq, double seconds) {
  const std::string path = std::string(RexSwitchLogDir()) + "samples.bin";
  static bool header_done = false;
  FILE* f = std::fopen(path.c_str(), header_done ? "ab" : "wb");
  if (!f) return;
  std::vector<u8> buf;
  buf.reserve(64 * order.size() + samples.size() * 64 + 8192);
  const auto put = [&buf](const void* p, size_t n) {
    const u8* b = static_cast<const u8*>(p);
    buf.insert(buf.end(), b, b + n);
  };
  const auto put32 = [&put](u32 v) { put(&v, 4); };
  const auto put64 = [&put](u64 v) { put(&v, 8); };
  if (!header_done) {
    put("DS2S", 4);
    put32(1);
    put64(tick_freq);
    put64(g_base);
    put64(g_text_hi);
    header_done = true;
  }
  // The frame marks since the last record, but the newest two (a Swap may still be writing its slot).
  const u64 marks_end = g_num_frame_marks.load(std::memory_order_acquire);
  u64 marks_from = g_frame_marks_read;
  if (marks_end > kMaxFrameMarks && marks_from < marks_end - kMaxFrameMarks) marks_from = marks_end - kMaxFrameMarks;
  const u64 marks_to = marks_end > 2 ? marks_end - 2 : 0;
  const u32 nmarks = marks_to > marks_from ? u32(marks_to - marks_from) : 0;
  put("IVAL", 4);
  put32(u32(order.size()));
  put32(nmarks);
  put32(u32(samples.size()));
  put64(armGetSystemTick());
  const float secs = float(seconds);
  put(&secs, 4);
  for (size_t i : order) {
    const Slot& s = g_slots[i];
    const u16 slot = u16(i), zero = 0;
    put(&slot, 2);
    put(&zero, 2);
    const float cpu = float(s.cpu);
    put(&cpu, 4);
    s32 priority = -1, preferred = -1;
    u64 mask = 0;
    svcGetThreadPriority(&priority, s.handle.load());
    svcGetThreadCoreMask(&preferred, &mask, s.handle.load());
    put(&priority, 4);
    put(&preferred, 4);
    put64(mask);
    char name[32] = {};
    std::memcpy(name, s.name, sizeof(name) - 1);
    put(name, 32);
  }
  for (u64 m = marks_from; m < marks_to; ++m) put64(g_frame_marks[m % kMaxFrameMarks]);
  if (nmarks) g_frame_marks_read = marks_to;
  const auto off = [](u64 a) -> u32 { return InText(a) ? u32(a - g_base) : 0xFFFFFFFFu; };
  for (const Sample& m : samples) {
    u8 n = 0;
    while (n < kFrames && m.frames[n]) ++n;
    put(&m.slot, 2);
    put(&n, 1);
    const u8 flags = (AfterSvc(m.pc) ? 1 : 0) | (m.scanned ? 2 : 0);
    put(&flags, 1);
    put32(off(m.pc));
    put32(off(m.lr));
    put64(m.tick);
    for (u8 k = 0; k < n; ++k) put32(m.frames[k]);
  }
  std::fwrite(buf.data(), 1, buf.size(), f);
  std::fclose(f);
}

void Report(u64 elapsed_ticks, u64 tick_freq, u64 counters_last[kCounterCount],
            const char* mode) {
  const double seconds = double(elapsed_ticks) / double(tick_freq);

  u64 counters_now[kCounterCount];
  for (unsigned i = 0; i < kCounterCount; ++i) {
    counters_now[i] = g_counters[i].load(std::memory_order_relaxed);
  }

  // CPU of each thread over the interval, as % of one core.
  std::vector<size_t> order;
  for (size_t i = 0; i < kMaxThreads; ++i) {
    Slot& s = g_slots[i];
    const u32 h = s.handle.load();
    if (!h) {
      s.seen = 0;
      continue;
    }
    u64 ticks = 0;
    if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h, UINT64_MAX))) {
      continue;
    }
    if (s.seen != h) {  // new thread: no interval yet
      s.seen = h;
      s.last_ticks = ticks;
      s.busy = true;
      s.cpu = 0.0;
      continue;
    }
    s.cpu = double(ticks - s.last_ticks) * 100.0 / double(elapsed_ticks);
    s.last_ticks = ticks;
    /*
     * All threads are sampled, including those that use no CPU. In a hang caused by
     * a wait, the thread that matters is exactly that one: the stopped one.
     */
    s.busy = true;
    order.push_back(i);
  }
  std::sort(order.begin(), order.end(),
            [](size_t a, size_t b) { return g_slots[a].cpu > g_slots[b].cpu; });

  FILE* f = std::fopen(ReportPath().c_str(), "a");
  if (!f) {
    g_sample_count = 0;
    return;
  }

  ApplyExclusiveCore(f, order);

  u64 lim_used = 0, lim_cap = 0, proc_used = 0, proc_total = 0;
  LimitOfMapping(&lim_used, &lim_cap, &proc_used, &proc_total);

  double total_cpu = 0.0;
  for (size_t i : order) {
    total_cpu += g_slots[i].cpu;
  }
  std::fprintf(f,
               "==== %.1f s | mode: %s | game %.1f fps | CPU total %.0f%% (400%% = 4 cores) | faults/s: "
               "emulated read %.0f, SDK handler %.0f, emulated retry %.0f, SEH %.0f, "
               "physical committed %.0f, views %.0f | guest %zu/%zu MB (backing/mapped) | "
               "mapping limit %llu/%llu MB, process %llu/%llu MB | "
               "samples %zu | watching: %s | samplers: %.0f new/s, %.0f stalls/s\n",
               seconds, mode, double(counters_now[0] - counters_last[0]) / seconds, total_cpu,
               double(counters_now[1] - counters_last[1]) / seconds,
               double(counters_now[2] - counters_last[2]) / seconds,
               double(counters_now[3] - counters_last[3]) / seconds,
               double(counters_now[4] - counters_last[4]) / seconds,
               double(counters_now[17] - counters_last[17]) / seconds,
               double(counters_now[18] - counters_last[18]) / seconds,
               RexGmCommittedBytes() >> 20, RexGmMappedBytes() >> 20,
               (u64)lim_used, (u64)lim_cap, (u64)proc_used, (u64)proc_total, g_sample_count,
                (RexGmProtectionMode() == 1   ? "permissions (readable pages)"
                 : RexGmProtectionMode() == 2 ? "unmapping (every read faults)"
                                              : "untested"),
                double(counters_now[20] - counters_last[20]) / seconds,
                double(counters_now[19] - counters_last[19]) / seconds);
  // Work the game sends to the GPU, per presented frame. One screen is
  // 1280x720 = 921,600 pixels.
  const auto delta = [&](unsigned id) { return double(counters_now[id] - counters_last[id]); };
  const double frames = delta(0);
  // Mix clipping before conversion to 16 bits (21 samples above 1.0, 22 buffers with a peak of 0.98 or
  // more, 23 maximum peak of the interval in ten-thousandths) and the console mode, for the crackling
  // in handheld mode.
  const u64 audio_peak = g_counters[23].exchange(0, std::memory_order_relaxed);
  std::fprintf(f,
               "     audio: %.0f client blocks mixed, %.0f requests without data, "
               "%.0f/%.0f audout buffers with non-zero PCM, %.0f saturated samples (above 1.0 before clipping), "
               "%.0f buffers with a peak of 0.98 or more, maximum peak %.3f | console in %s mode\n",
               delta(24), delta(25), delta(26), delta(27), delta(21), delta(22), double(audio_peak) / 10000.0,
               rex::ui::switch_saltynx::BaseMode(appletGetOperationMode() == AppletOperationMode_Console)
                   ? "docked"
                   : "handheld");
  // Reverse-NX state as is, without interpretation. A whole test session was wasted because its
  // overlay said "Docked" while "Controlled by system" was Yes, and in that case its mode does not
  // rule: it only mirrors the console's. This shows at a glance which of the two is happening.
  {
    const auto reverse = rex::ui::switch_saltynx::ReverseState();
    const bool real = appletGetOperationMode() == AppletOperationMode_Console;
    if (!reverse.has) {
      std::fprintf(f, "     Reverse-NX: no block (console %s, it rules)\n",
                   real ? "docked" : "in hand");
    } else {
      std::fprintf(f,
                   "     Reverse-NX: says %s, rules %s (Controlled by system %s), the game has asked: %s; "
                   "real console %s -> obeying %s\n",
                   reverse.in_base ? "docked" : "handheld", reverse.by_default ? "the console" : "Reverse-NX",
                   reverse.by_default ? "Yes" : "No", reverse.plugin_active ? "yes" : "no",
                   real ? "docked" : "in hand",
                   rex::ui::switch_saltynx::BaseMode(real) ? "docked" : "handheld");
    }
  }
  // Real console clocks (clkrst, 8.0.0+) and the cores the process may use. It tells whether the
  // session ran overclocked and with which CPU limit it was measured: performance tests run without
  // overclock.
  {
    static bool started = false;
    static bool has_clkrst = false;
    static u64 cores_mask = 0;
    if (!started) {
      started = true;
      if (R_FAILED(svcGetInfo(&cores_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) {
        cores_mask = 0;
      }
    }
    // ds2-nx (a difference from sa2-nx's SDK): no clkrst session is kept open. The three sessions used to stay open
    // for the whole run and were read every second. On a console that also runs a clock sysmodule and a status
    // overlay (both clients of pcv), pcv aborted with 2011-0102 (out of session memory) in the middle of a Dark
    // Souls II session and took ptm, Bus and the clock sysmodule with it. Whether this process was what filled
    // pcv's sessions is not known; it no longer holds any: the clocks are read at the first report and once a
    // minute after that, with the sessions opened and closed around the read.
    static u32 hz[3] = {0, 0, 0};
    static unsigned reports = 0;
    if (reports++ % 60 == 0) {
      has_clkrst = false;
      if (R_SUCCEEDED(clkrstInitialize())) {
        static const PcvModuleId modules[3] = {PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC};
        has_clkrst = true;
        for (unsigned i = 0; i < 3; ++i) {
          ClkrstSession session{};
          if (R_SUCCEEDED(clkrstOpenSession(&session, modules[i], 3))) {
            if (R_FAILED(clkrstGetClockRate(&session, &hz[i]))) has_clkrst = false;
            clkrstCloseSession(&session);
          } else {
            has_clkrst = false;
          }
        }
        clkrstExit();
      }
    }
    unsigned cores = 0;
    for (unsigned i = 0; i < 64; ++i) {
      cores += unsigned((cores_mask >> i) & 1);
    }
    // SoC and board temperature (ts service, sessions on [10.0.0+]). The system lowers clocks around
    // 70 degrees and Erista gets there before Mariko: without this, "it is slow" cannot be told apart
    // from "it is hot". On the OLED model the board sensor reads wrong, because it sits next to the
    // charging IC.
    static bool ts_started = false;
    static bool has_ts = false;
    static TsSession ts_soc{}, ts_board{};
    if (!ts_started) {
      ts_started = true;
      if (R_SUCCEEDED(tsInitialize())) {
        has_ts = R_SUCCEEDED(tsOpenSession(&ts_soc, TsDeviceCode_LocationExternal)) &&
                 R_SUCCEEDED(tsOpenSession(&ts_board, TsDeviceCode_LocationInternal));
      }
    }
    float degrees_soc = 0.0f, degrees_board = 0.0f;
    if (has_ts) {
      tsSessionGetTemperature(&ts_soc, &degrees_soc);
      tsSessionGetTemperature(&ts_board, &degrees_board);
    }
    std::fprintf(f,
                 "     clocks: CPU %.1f MHz, GPU %.1f MHz, memory %.1f MHz%s | process cores %u "
                 "(mask 0x%llX) | SoC %.1f C, board %.1f C%s\n",
                 double(hz[0]) / 1.0e6, double(hz[1]) / 1.0e6, double(hz[2]) / 1.0e6,
                 has_clkrst ? "" : " (clkrst not available)", cores,
                 (unsigned long long)cores_mask, double(degrees_soc), double(degrees_board),
                 has_ts ? "" : " (ts not available)");
  }
  // libnx calls: per second, with the ms per second the calling threads spend inside.
  {
    static u64 last[kCallsCount][3];
    double n[kCallsCount], ms[kCallsCount], mb[kCallsCount];
    for (unsigned i = 0; i < kCallsCount; ++i) {
      const u64 vn = g_calls[i].n.load(std::memory_order_relaxed);
      const u64 vt = g_calls[i].ticks.load(std::memory_order_relaxed);
      const u64 vb = g_calls[i].bytes.load(std::memory_order_relaxed);
      n[i] = double(vn - last[i][0]) / seconds;
      ms[i] = double(vt - last[i][1]) * 1000.0 / double(tick_freq) / seconds;
      mb[i] = double(vb - last[i][2]) / 1048576.0 / seconds;
      last[i][0] = vn;
      last[i][1] = vt;
      last[i][2] = vb;
    }
    std::fprintf(f,
                 "     libnx per second (calls and ms inside): fences queried %.0f (%.1f ms), waited %.0f "
                 "(%.1f ms) | kickoff %.0f (%.1f ms) | NvMap new %.1f cached (%.1f MB) and %.1f uncached "
                 "(%.1f MB), %.1f ms | GPU addresses %.1f (%.1f ms), mappings %.1f (%.1f MB, %.1f ms) | "
                 "armDCacheClean %.0f (%.1f MB, %.1f ms) | window queue %.1f (%.1f ms), dequeue buffer %.1f "
                 "(%.1f ms) | svcSleepThread: 0 %.0f, yield %.0f, up to 1 ms %.0f (%.1f ms), more %.0f\n",
                 n[kFenceQuery], ms[kFenceQuery], n[kFenceWait], ms[kFenceWait], n[kKickoff],
                 ms[kKickoff], n[kNvMapCached], mb[kNvMapCached], n[kNvMapNoCache], mb[kNvMapNoCache],
                 ms[kNvMapCached] + ms[kNvMapNoCache], n[kReserveAddress], ms[kReserveAddress],
                 n[kMappingGpu], mb[kMappingGpu], ms[kMappingGpu], n[kCacheClean], mb[kCacheClean], ms[kCacheClean],
                 n[kQueueBuffer], ms[kQueueBuffer], n[kDequeueBuffer], ms[kDequeueBuffer], n[kSleep0],
                 n[kSleepYield], n[kSleepShort], ms[kSleepShort], n[kSleepLong]);
  }
  // Host-runtime overhead (rex/sys_counters.h): wake-ups spent polling and lock stalls, per second.
  std::fprintf(f,
               "     system per second: alertable waits: %.0f poll-slice wakes, %.0f woken by APC hint | "
               "WaitMultiple: %.0f parked, %.0f woken by signal, %.0f safety re-polls, %.0f legacy 1 ms polls | "
               "timestamp timer ticks %.0f | UpdateGuestClock %.0f calls, %.0f contended | ObjectTable lookups "
               "%.0f, %.0f contended | VolumeChangeMask %.0f | vblank thread wakes %.0f | native audio DSP calls "
               "%.0f, %.0f mismatches | critical-section host waits %.0f | signals with nobody blocked (no wake "
               "syscall, thread_signal_skip_idle) %.0f\n",
               delta(40) / seconds, delta(41) / seconds, delta(42) / seconds, delta(43) / seconds,
               delta(44) / seconds, delta(45) / seconds, delta(46) / seconds, delta(47) / seconds,
               delta(48) / seconds, delta(49) / seconds, delta(50) / seconds, delta(51) / seconds,
               delta(52) / seconds, delta(53) / seconds, delta(54) / seconds, delta(55) / seconds,
               delta(56) / seconds);
  if (frames > 0) {
    std::fprintf(f,
                 "     per frame: %.0f draws | scissor %.1f screens | %.1f submits | "
                 "%.1f resolves (%.2f screens) | transfers: %.1f calls, %.1f render "
                 "targets, %.1f draws | %.1f textures loaded | %.2f MB of shared "
                 "memory uploaded | pipelines created in the interval: %.0f\n",
                 delta(5) / frames, delta(6) / frames / 921600.0, delta(7) / frames,
                 delta(9) / frames, delta(10) / frames / 921600.0, delta(11) / frames,
                 delta(12) / frames, delta(13) / frames, delta(14) / frames,
                 delta(15) / frames / 1048576.0, delta(16));
    std::fprintf(f,
                 "     draws by surface width: 1600+ %.0f | 1280-1599 %.0f | "
                 "640-1279 %.0f | 256-639 %.0f | under 256 %.0f\n",
                 delta(28) / frames, delta(29) / frames, delta(30) / frames, delta(31) / frames,
                 delta(32) / frames);
  }

  for (unsigned i = 0; i < kCounterCount; ++i) {
    counters_last[i] = counters_now[i];
  }

  std::vector<Sample> samples;
  if (g_samples) samples.assign(g_samples, g_samples + g_sample_count);
  g_sample_count = 0;
  if (g_raw) WriteRaw(order, samples, tick_freq, seconds);
  std::sort(samples.begin(), samples.end(),
            [](const Sample& a, const Sample& b) { return a.slot < b.slot; });

  // What each thread was doing during the long frames of this interval.
  {
    const u32 nt = std::min<u32>(g_num_hitches.exchange(0), kMaxHitches);
    if (nt && !samples.empty()) {
      std::vector<WindowHitch> v(g_hitches, g_hitches + nt);
      std::sort(v.begin(), v.end(), [](const WindowHitch& a, const WindowHitch& b) { return a.start < b.start; });
      double ms_total = 0.0;
      for (const WindowHitch& w : v) {
        ms_total += double(w.end - w.start) * 1000.0 / double(tick_freq);
      }
      const auto inside = [&v](u64 t) {
        auto it = std::upper_bound(v.begin(), v.end(), t, [](u64 x, const WindowHitch& w) { return x < w.start; });
        return it != v.begin() && t <= (it - 1)->end;
      };
      std::fprintf(f, "\n== during the hitches: %u frames over 45 ms (%.0f ms in total) ==\n", nt, ms_total);
      for (size_t i : order) {
        std::vector<u64> pcs;
        std::vector<const Sample*> all;
        size_t inside_svc = 0;
        for (const Sample& m : samples) {
          if (m.slot != i || !inside(m.tick)) {
            continue;
          }
          all.push_back(&m);
          if (AfterSvc(m.pc)) {
            ++inside_svc;
          } else {
            pcs.push_back(m.pc);
          }
        }
        if (all.size() < 5) {
          continue;
        }
        const Slot& s = g_slots[i];
        std::fprintf(f, "-- thread \"%s\": %zu samples during the hitches, %.0f%% waiting in the kernel\n",
                     s.name[0] ? s.name : "?", all.size(), double(inside_svc) * 100.0 / double(all.size()));
        const auto h = Histogram(pcs);
        for (size_t k = 0; k < h.size() && k < 25; ++k) {
          std::fprintf(f, "   %5.1f%%  pc ", double(h[k].n) * 100.0 / double(all.size()));
          PrintAddr(f, h[k].addr);
          std::fputc('\n', f);
        }
        std::sort(all.begin(), all.end(), [](const Sample* a, const Sample* b) {
          return std::memcmp(a->frames, b->frames, sizeof(a->frames)) < 0;
        });
        std::vector<std::pair<const Sample*, u32>> stack_groups;
        for (const Sample* m : all) {
          if (stack_groups.empty() || std::memcmp(stack_groups.back().first->frames, m->frames, sizeof(m->frames)) != 0) {
            stack_groups.push_back({m, 1});
          } else {
            ++stack_groups.back().second;
          }
        }
        std::sort(stack_groups.begin(), stack_groups.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (size_t k = 0; k < stack_groups.size() && k < 10; ++k) {
          std::fprintf(f, "   %5.1f%%  stack", double(stack_groups[k].second) * 100.0 / double(all.size()));
          for (size_t j = 0; j < kFrames && stack_groups[k].first->frames[j]; ++j) {
            std::fputs(j == 0 ? " " : " <- ", f);
            PrintAddr(f, g_base + stack_groups[k].first->frames[j]);
          }
          std::fputc('\n', f);
        }
      }
    }
  }

  for (size_t i : order) {
    const Slot& s = g_slots[i];
    /*
     * Threads that use no CPU are listed too, with less detail: in a hang their
     * stacks are needed to know what they are waiting for.
     */
    const bool active = s.cpu >= 1.0;
    u64 tid = 0;
    svcGetThreadId(&tid, s.handle.load());
    // Horizon priority, preferred core and allowed cores: who can take the CPU from whom.
    s32 priority = -1;
    s32 preferred = -1;
    u64 mask = 0;
    svcGetThreadPriority(&priority, s.handle.load());
    svcGetThreadCoreMask(&preferred, &mask, s.handle.load());
    std::fprintf(f,
                 "\n-- thread %" PRIu64 " \"%s\": CPU %.1f%% | priority 0x%X, preferred core %d, "
                 "mask 0x%llX\n",
                 tid, s.name[0] ? s.name : "?", s.cpu, static_cast<unsigned>(priority),
                 static_cast<int>(preferred), static_cast<unsigned long long>(mask));

    auto lo = std::lower_bound(samples.begin(), samples.end(), i,
                               [](const Sample& a, size_t v) { return a.slot < v; });
    auto hi = std::upper_bound(samples.begin(), samples.end(), i,
                               [](size_t v, const Sample& a) { return v < a.slot; });
    const size_t n = size_t(hi - lo);
    if (n == 0) {
      std::fprintf(f, "   no samples\n");
      continue;
    }
    std::vector<u64> pcs, lrs;
    size_t in_svc = 0;
    for (auto it = lo; it != hi; ++it) {
      if (AfterSvc(it->pc)) {
        ++in_svc;
        continue;
      }
      pcs.push_back(it->pc);
      lrs.push_back(it->lr);
    }
    std::fprintf(f, "   %zu samples, %.0f%% waiting in the kernel\n", n,
                 double(in_svc) * 100.0 / double(n));
    const auto pc_hist = Histogram(pcs);
    const size_t busy = pcs.size();
    // Every sampled pc with its raw count (" xN"): tools/switch_profile_report.py adds them up per function with
    // the ELF's symbols. All of them for an active thread: the old cap (top 80 plus every pc seen twice) dropped
    // 20-45 % of the main and ring threads' running samples, and not at random. Histogram's std::sort leaves the
    // single-sample pcs in an order that follows their addresses, so the dropped ones were mostly the lowest
    // addresses, where the hot-function ordering (SA2_SWITCH_HOT_ORDER) puts the hottest functions (round 4: the
    // ring's vk_dynamic_graphics_state_copy fell from 12.6 % to 0.4 % of the printed samples while NVK's own
    // stopwatch still timed it at ~1.1 us per draw, as in round 2).
    for (size_t k = 0; k < pc_hist.size() && (active || k < 3u); ++k) {
      std::fprintf(f, "   %5.1f%%  pc ", double(pc_hist[k].n) * 100.0 / double(busy));
      PrintAddr(f, pc_hist[k].addr);
      std::fprintf(f, " x%u\n", unsigned(pc_hist[k].n));
    }
    const auto lr_hist = Histogram(lrs);
    for (size_t k = 0; k < lr_hist.size() && k < (active ? 40u : 3u); ++k) {
      std::fprintf(f, "   %5.1f%%  lr ", double(lr_hist[k].n) * 100.0 / double(busy));
      PrintAddr(f, lr_hist[k].addr);
      std::fputc('\n', f);
    }

    // Full stacks, waits included: they say what the thread is waiting for.
    std::vector<const Sample*> by_stack;
    for (auto it = lo; it != hi; ++it) {
      by_stack.push_back(&*it);
    }
    std::sort(by_stack.begin(), by_stack.end(), [](const Sample* a, const Sample* b) {
      return std::memcmp(a->frames, b->frames, sizeof(a->frames)) < 0;
    });
    struct StackCount {
      const Sample* s;
      u32 n;
    };
    std::vector<StackCount> stacks;
    for (const Sample* s : by_stack) {
      if (stacks.empty() ||
          std::memcmp(stacks.back().s->frames, s->frames, sizeof(s->frames)) != 0) {
        stacks.push_back({s, 1});
      } else {
        ++stacks.back().n;
      }
    }
    std::sort(stacks.begin(), stacks.end(),
              [](const StackCount& a, const StackCount& b) { return a.n > b.n; });
    for (size_t k = 0; k < stacks.size() && k < (active ? 30u : 3u); ++k) {
      std::fprintf(f, "   %5.1f%%  stack", double(stacks[k].n) * 100.0 / double(n));
      for (size_t j = 0; j < kFrames && stacks[k].s->frames[j]; ++j) {
        std::fputs(j == 0 ? " " : " <- ", f);
        PrintAddr(f, g_base + stacks[k].s->frames[j]);
      }
      std::fputc('\n', f);
    }
    // Kernel waits (svc) grouped by their first callers only: full stacks of waits are scattered across many
    // distinct stacks and never reach the list above, so a contended lock had no visible owner.
    if (active && in_svc) {
      struct Wait {
        u32 frames[5];
        u32 n;
      };
      std::vector<Wait> waits;
      for (auto it = lo; it != hi; ++it) {
        if (!AfterSvc(it->pc)) continue;
        Wait e{};
        for (size_t j = 0; j < 5 && j < kFrames; ++j) e.frames[j] = it->frames[j];
        auto same = std::find_if(waits.begin(), waits.end(), [&](const Wait& o) {
          return std::memcmp(o.frames, e.frames, sizeof(e.frames)) == 0;
        });
        if (same == waits.end()) {
          e.n = 1;
          waits.push_back(e);
        } else {
          ++same->n;
        }
      }
      std::sort(waits.begin(), waits.end(), [](const Wait& a, const Wait& b) { return a.n > b.n; });
      for (size_t k = 0; k < waits.size() && k < 12; ++k) {
        std::fprintf(f, "   %5.1f%%  wait", double(waits[k].n) * 100.0 / double(n));
        for (size_t j = 0; j < 5 && waits[k].frames[j]; ++j) {
          std::fputs(j == 0 ? " " : " <- ", f);
          PrintAddr(f, g_base + waits[k].frames[j]);
        }
        std::fputc('\n', f);
      }
    }
  }
  std::fputc('\n', f);
  std::fclose(f);
}

/*
 * The one-second tick for the console overlays, separate from the profile loop.
 *
 * Two loops use it: the warm-up one (from second zero) and the normal one (from kStartDelayNs on).
 * When it lived only in the normal loop there was neither FPS nor resolution until 8 seconds had
 * passed: they appeared with the EA logo instead of with the first splash screen, which comes much
 * earlier.
 *
 * It is cheap: two counter reads and a few bytes in shared memory. Update also re-attaches the
 * block if it is missing, so the overlay can be opened at any time.
 */
struct TicOverlay {
  u64 tic = 0;
  u64 presented = 0;
  double media[10] = {};
  size_t pos = 0;

  void Boot(u64 now) {
    tic = now;
    presented = g_counters[0].load(std::memory_order_relaxed);
    // Publish what is known right away: the resolution is valid from the first instant (g_resolution
    // starts at 1280x720 and the game corrects it when choosing the video mode), so the overlay's RES
    // row can show up even before the first frame.
    const uint32_t res = g_resolution.load(std::memory_order_relaxed);
    rex::ui::switch_saltynx::Update(0.0, 0.0, res >> 16, res & 0xFFFF, presented);
  }

  // Once per second. `with_clocks` turns off the Reverse-NX and clock sysmodule part, which is better
  // left alone during warm-up.
  void Step(u64 now, u64 freq, bool with_clocks) {
    if (now - tic < freq) {
      return;
    }
    const double seconds = double(now - tic) / double(freq);
    const u64 presented_now = g_counters[0].load(std::memory_order_relaxed);
    const double fps = seconds > 0.0 ? double(presented_now - presented) / seconds : 0.0;
    media[pos] = fps;
    pos = (pos + 1) % 10;
    double sum = 0.0;
    size_t how_many = 0;
    for (double v : media) {
      if (v > 0.0) {
        sum += v;
        ++how_many;
      }
    }
    const uint32_t res = g_resolution.load(std::memory_order_relaxed);
    rex::ui::switch_saltynx::Update(fps, how_many ? sum / double(how_many) : fps, res >> 16, res & 0xFFFF,
                                        presented_now);
    // Reverse-NX is also told that the game keeps asking for the mode (its overlay requires it to show
    // the controls) and, if the system rules, the real mode is mirrored.
    // And if requested, the clock sysmodule is asked for its docked clocks.
    if (with_clocks) {
      const bool docked_real = appletGetOperationMode() == AppletOperationMode_Console;
      const bool docked = rex::ui::switch_saltynx::BaseMode(docked_real);
      rex::ui::switch_sysclk::FollowMode(docked, docked_real);
    }
    /*
     * The memory clock is watched here too. It is outside the if above on purpose: the
     * system raises the EMC right after we request the GPU profile, that is, during
     * warm-up, which is when with_clocks is false. It is one clkrst read per second for
     * the first 20 and one every 30 after that; when we have not changed anything it
     * does not even do that.
     */
    RexSwitchApmWatch();
    presented = presented_now;
    tic = now;
  }
};

// sa2-nx, second CPU round (2026-10-12): what one access of FPCR costs on this CPU. The recompiled code switches the
// host's float flush mode with `msr fpcr`, and every choice between "a test in each conversion" and "a switch" (the
// generator's fp_moves_modeless, fp_mode_lookahead and fp_copy_pairs) hangs on that cost, which had never been
// measured on the A57. Four loops of the same shape, the best of five runs each: empty, a read, a write of the
// value already there, a write that toggles FZ (what a real switch does). Run once, for the report's header.
struct FpcrCost {
  double read_ns, write_same_ns, write_toggle_ns;
};
FpcrCost MeasureFpcrCost(u64 tick_freq) {
  constexpr int kCount = 200000;
  u64 saved;
  asm volatile("mrs %0, fpcr" : "=r"(saved));
  const auto loop = [&](int kind) {
    u64 best = ~u64(0);
    for (int run = 0; run < 5; ++run) {
      u64 v = saved;
      const u64 t0 = armGetSystemTick();
      for (int i = 0; i < kCount; ++i) {
        if (kind == 1) {
          asm volatile("mrs %0, fpcr" : "=r"(v));
        } else if (kind == 2) {
          asm volatile("msr fpcr, %0" : : "r"(v));
        } else if (kind == 3) {
          v ^= u64(1) << 24;  // FZ
          asm volatile("msr fpcr, %0" : : "r"(v));
        } else {
          asm volatile("" : "+r"(v));
        }
      }
      const u64 t = armGetSystemTick() - t0;
      if (t < best) best = t;
      asm volatile("msr fpcr, %0" : : "r"(saved));
    }
    return double(best) * 1e9 / double(tick_freq) / double(kCount);
  };
  const double empty = loop(0);
  return {loop(1) - empty, loop(2) - empty, loop(3) - empty};
}

/*
 * ds2-nx (2026-11-24, the user's freeze: the game thread at 100 % of its core for minutes, no frame, no system call,
 * every other game thread idle; the 10 s report had no stacks, so where it looped was lost). The hang watch: once no
 * frame has been presented for switch_hang_watch_s seconds, every thread is sampled kHangRounds times, kHangRoundNs
 * apart (pc, lr, sp, the stack scan of the focus mode; all the registers of the first sample), and the samples go to
 * logs/rex/rex_hang.log with each thread's CPU over that time. One dump a hang (the next present re-arms it), at most
 * kHangDumps a session. tools/linux/hang_report.py names the functions with the build's ELF. The same care as the
 * sampler: between a pause and its resume, system calls and reads of our own memory only (no lock, no allocation).
 */
constexpr size_t kHangRounds = 16;
constexpr u64 kHangRoundNs = 100000000ULL;  // 100 ms: 1.6 s in all
constexpr unsigned kHangDumps = 3;
struct HangSample {
  u64 pc, lr, sp, fp;
  u32 frames[kFrames];
};
struct HangThread {
  u32 handle;
  u64 ticks0, ticks1;
  u32 n;
  bool have_regs;
  ThreadContext regs;
  HangSample s[kHangRounds];
};

void DumpHang(u64 tick_freq, double stalled_s, u64 presents, unsigned number) {
  HangThread* t = new (std::nothrow) HangThread[kMaxThreads];
  if (!t) return;
  for (size_t i = 0; i < kMaxThreads; ++i) {
    t[i].handle = g_slots[i].handle.load();
    t[i].ticks0 = t[i].ticks1 = 0;
    t[i].n = 0;
    t[i].have_regs = false;
    if (t[i].handle && R_FAILED(svcGetInfo(&t[i].ticks0, InfoType_ThreadTickCount, t[i].handle, UINT64_MAX)))
      t[i].handle = 0;
  }
  const u64 t0 = armGetSystemTick();
  for (size_t round = 0; round < kHangRounds; ++round) {
    for (size_t i = 0; i < kMaxThreads; ++i) {
      const u32 h = t[i].handle;
      if (!h || g_slots[i].handle.load() != h) continue;
      if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) continue;
      ThreadContext ctx;
      if (R_SUCCEEDED(svcGetThreadContext3(&ctx, h)) && t[i].n < kHangRounds) {
        HangSample& o = t[i].s[t[i].n++];
        o.pc = ctx.pc.x;
        o.lr = ctx.lr;
        o.sp = ctx.sp;
        o.fp = ctx.fp;
        std::memset(o.frames, 0, sizeof(o.frames));
        if (!t[i].have_regs) {
          t[i].regs = ctx;
          t[i].have_regs = true;
        }
        MemoryInfo smi;
        u32 spi = 0;
        if (R_SUCCEEDED(svcQueryMemory(&smi, &spi, ctx.sp)) && (smi.perm & Perm_R)) {
          Sample tmp{};
          ScanStack(tmp, ctx.sp, smi.addr, smi.addr + smi.size);
          std::memcpy(o.frames, tmp.frames, sizeof(o.frames));
        }
      }
      svcSetThreadActivity(h, ThreadActivity_Runnable);
    }
    __real_svcSleepThread(kHangRoundNs);
  }
  const u64 t1 = armGetSystemTick();
  for (size_t i = 0; i < kMaxThreads; ++i) {
    if (t[i].handle && R_FAILED(svcGetInfo(&t[i].ticks1, InfoType_ThreadTickCount, t[i].handle, UINT64_MAX)))
      t[i].ticks1 = t[i].ticks0;
  }
  RexSwitchEnsureLogDir();
  const std::string path = std::string(RexSwitchLogDir()) + "rex_hang.log";
  if (FILE* f = std::fopen(path.c_str(), number == 1 ? "w" : "a")) {
    const double span = double(t1 - t0) / double(tick_freq);
    std::fprintf(f,
                 "==== hang %u: no frame presented for %.1f s (%" PRIu64 " presents so far); %zu rounds over %.2f s | "
                 "image 0x%016" PRIx64 ", code up to 0x%016" PRIx64 "\n",
                 number, stalled_s, presents, kHangRounds, span, g_base, g_text_hi);
    char refusal[512];
    if (RexGmRefusalText(refusal, sizeof(refusal))) std::fprintf(f, "%s\n", refusal);
    // The busiest first: the thread that loops is the one that matters, then the ones it may wait for.
    std::vector<size_t> order;
    for (size_t i = 0; i < kMaxThreads; ++i)
      if (t[i].handle && t[i].n) order.push_back(i);
    std::sort(order.begin(), order.end(), [t](size_t a, size_t b) {
      return t[a].ticks1 - t[a].ticks0 > t[b].ticks1 - t[b].ticks0;
    });
    for (size_t i : order) {
      const HangThread& h = t[i];
      const double cpu = double(h.ticks1 - h.ticks0) * 100.0 / double(t1 - t0);
      u64 tid = 0;
      s32 priority = -1, preferred = -1;
      u64 mask = 0;
      svcGetThreadId(&tid, h.handle);
      svcGetThreadPriority(&priority, h.handle);
      svcGetThreadCoreMask(&preferred, &mask, h.handle);
      std::fprintf(f, "-- thread %" PRIu64 " \"%s\": CPU %.1f%% | priority 0x%X, preferred core %d, mask 0x%llX\n", tid,
                   g_slots[i].name[0] ? g_slots[i].name : "?", cpu, static_cast<unsigned>(priority),
                   static_cast<int>(preferred), static_cast<unsigned long long>(mask));
      for (u32 k = 0; k < h.n; ++k) {
        const HangSample& s = h.s[k];
        std::fprintf(f, "   s%u pc ", k);
        PrintAddr(f, s.pc);
        std::fprintf(f, " lr ");
        PrintAddr(f, s.lr);
        std::fprintf(f, " sp 0x%" PRIx64 " fp 0x%" PRIx64 "%s | stack", s.sp, s.fp, AfterSvc(s.pc) ? " (in a system call)" : "");
        for (size_t j = 0; j < kFrames && s.frames[j]; ++j) std::fprintf(f, " %x", s.frames[j]);
        std::fprintf(f, "\n");
      }
      // The registers of the first sample of the threads that ran: guest addresses (the arena's base + the address)
      // and the recompiled code's context pointer show up there.
      if (h.have_regs && cpu >= 20.0) {
        std::fprintf(f, "   regs (s0):");
        for (int r = 0; r < 29; ++r) std::fprintf(f, " x%d=%" PRIx64, r, h.regs.cpu_gprs[r].x);
        std::fprintf(f, " fp=%" PRIx64 " lr=%" PRIx64 " sp=%" PRIx64 " pc=%" PRIx64 "\n", h.regs.fp, h.regs.lr,
                     h.regs.sp, h.regs.pc.x);
      }
    }
    std::fclose(f);
  }
  delete[] t;
}

void ProfilerMain(void*) {
  const u64 tick_freq = armGetSystemTickFreq();

  /*
   * The overlay first, without waiting for kStartDelayNs. Those 8 seconds are for stack sampling and
   * the first report (which read the SD and pause threads), not for this: publishing FPS and
   * resolution is a few bytes in shared memory, and it has to show already at the first splash screen.
   * During warm-up the tick keeps running every second, so attaching the block is also retried if
   * SaltyNX is slow.
   */
  TicOverlay overlay;
  const u64 start = armGetSystemTick();
  overlay.Boot(start);
  const u64 warmup = (kStartDelayNs / 1000000ULL) * tick_freq / 1000ULL;
  while (armGetSystemTick() - start < warmup) {
    __real_svcSleepThread(kPassiveIntervalNs);
    overlay.Step(armGetSystemTick(), tick_freq, false);
  }

  // Invasive sampling is only enabled explicitly, for diagnostics.
  // The normal mode keeps FPS, CPU and counters, without stopping the game.
  bool sample_stacks = false;
  if (FILE* flag = std::fopen(StackFlagPath().c_str(), "r")) {
    sample_stacks = true;
    std::fclose(flag);
  }
  // Or the title's cvar switch_profile_stacks: a toml key travels with the configuration, a flag file is easily left
  // behind when only the NRO is copied. Read by name (rex/cvar.h needs include paths this file is not built with).
  // When the configuration sets the cvar, it wins: an explicit false turns sampling off even with an old flag file
  // left on the card (copying a new package over the folder never deletes it), so a verify config stays unsampled.
  // The flag file only decides while the cvar is at its compiled default (or the title has no such cvar).
  {
    const std::string v = rex::cvar::GetFlagByName("switch_profile_stacks");
    const bool set_explicitly = static_cast<int>(rex::cvar::GetFlagSource("switch_profile_stacks")) != 0;
    if (v == "true" || v == "1") {
      sample_stacks = true;
    } else if (set_explicitly) {
      sample_stacks = false;
    }
  }

  // sa2-nx (2026-10-08): the report file only with the title's cvar switch_profile_report on (read by name like the
  // one above; a title without it keeps the report). Off, nothing is written to logs/rex/ and nothing is sampled; the
  // overlay's FPS and resolution keep going.
  const bool report = rex::cvar::GetFlagByName("switch_profile_report") != "false";
  if (!report) sample_stacks = false;

  // ds2-nx (2026-11-23): focus mode and the raw samples (see g_focus_prefixes).
  bool focus = false;
  size_t focus_refresh = 0;
  if (sample_stacks) {
    const std::string list = rex::cvar::GetFlagByName("switch_profile_focus");
    size_t from = 0;
    while (from <= list.size()) {
      size_t to = list.find(',', from);
      if (to == std::string::npos) to = list.size();
      std::string item = list.substr(from, to - from);
      while (!item.empty() && item.front() == ' ') item.erase(item.begin());
      while (!item.empty() && item.back() == ' ') item.pop_back();
      if (!item.empty()) g_focus_prefixes.push_back(item);
      from = to + 1;
    }
    focus = !g_focus_prefixes.empty();
    const std::string raw = rex::cvar::GetFlagByName("switch_profile_raw");
    g_raw = raw == "true" || raw == "1";
    g_sample_cap = focus ? kMaxSamplesFocus : kMaxSamples;
    g_samples = new (std::nothrow) Sample[g_sample_cap];
    if (!g_samples) {
      g_sample_cap = 0;
      sample_stacks = false;
    }
    if (focus) RefreshFocus();
  }
  // ds2-nx (2026-11-23, the CPU study's lead 20): off the process's default core (the main thread's core 0, where its
  // 0x2A priority preempted the game at each wake and each report) onto the fourth core when the process has it.
  {
    u64 cores = 0;
    if (R_SUCCEEDED(svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && (cores & 0x8)) {
      svcSetThreadCoreMask(threadGetCurHandle(), 3, 0x8);
    }
  }

  u64 counters_last[kCounterCount]{};
  for (unsigned i = 0; i < kCounterCount; ++i) {
    counters_last[i] = g_counters[i].load(std::memory_order_relaxed);
  }
  g_report_stacks.store(sample_stacks, std::memory_order_relaxed);
  if (report) RexSwitchEnsureLogDir();
  if (FILE* f = report ? std::fopen(ReportPath().c_str(), "w") : nullptr) {
    std::fprintf(f, "image 0x%016" PRIx64 ", code up to 0x%016" PRIx64 "\n\n", g_base,
                 g_text_hi);
    std::fprintf(f, "Stack sampling: %s\n", sample_stacks ? "active (1 ms)" : "disabled");
    if (focus) {
      std::fprintf(f, "Focus (every tick):");
      for (const std::string& p : g_focus_prefixes) std::fprintf(f, " \"%s\"", p.c_str());
      std::fprintf(f, "; raw samples: %s\n", g_raw ? "logs/rex/samples.bin" : "off");
    }
    const FpcrCost fpcr = MeasureFpcrCost(tick_freq);
    std::fprintf(f,
                 "FPCR on this CPU (per access, loop overhead taken off): read %.1f ns, write of the same value "
                 "%.1f ns, write that toggles the flush mode %.1f ns (one cycle is 0.98 ns at 1020 MHz)\n",
                 fpcr.read_ns, fpcr.write_same_ns, fpcr.write_toggle_ns);
    std::fclose(f);
  }

  // The console overlays read from SaltyNX's shared memory. That is already running from second
  // zero (see the warm-up loop above); only the normal loop continues here.

  // A short first report just to set the starting CPU time.
  u64 report_start = armGetSystemTick();
  if (report) Report(1, tick_freq, counters_last, "startup");
  report_start = armGetSystemTick();

  size_t rr = 0;
  size_t mode_index = 0;
  // ds2-nx (2026-11-24): the hang watch (DumpHang). 0 = off.
  u64 hang_ticks = 0;
  {
    const std::string v = rex::cvar::GetFlagByName("switch_hang_watch_s");
    const long s = v.empty() ? 8 : std::strtol(v.c_str(), nullptr, 10);
    if (s > 0) hang_ticks = u64(s) * tick_freq;
  }
  u64 hang_presents = 0, hang_since = armGetSystemTick();
  bool hang_dumped = false;
  unsigned hang_dumps = 0;
  while (true) {
    __real_svcSleepThread(sample_stacks ? kSampleIntervalNs : kPassiveIntervalNs);

    // ds2-nx (2026-11-23): one pause, read and resume of a thread (the body of the old loop), so that focus mode can
    // sample several threads a tick.
    const auto sample_one = [&](size_t idx) -> bool {
      Slot& s = g_slots[idx];
      const u32 h = s.handle.load();
      if (!h || !s.busy) {
        return false;
      }
      if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) {
        return false;
      }
      ThreadContext ctx;
      const Result rc = svcGetThreadContext3(&ctx, h);
      if (R_SUCCEEDED(rc) && g_sample_count < g_sample_cap) {
        Sample& out = g_samples[g_sample_count++];
        out = {};
        out.pc = ctx.pc.x;
        out.lr = ctx.lr;
        out.slot = static_cast<u16>(idx);
        out.tick = armGetSystemTick();
        // The stack, with the thread still paused: it is our own memory and
        // there are no locks. Only frames within the region of its sp.
        MemoryInfo smi;
        u32 spi = 0;
        if (R_SUCCEEDED(svcQueryMemory(&smi, &spi, ctx.sp)) && (smi.perm & Perm_R)) {
          const u64 lo = smi.addr, hi = smi.addr + smi.size;
          u64 fp = ctx.fp;
          // sa2-nx (2026-10-20, from sasrt-nx): "fp + 16 <= hi" wrapped for a frame pointer near the top of the
          // address space (recompiled code uses x29 as a general register: 0xFFFFFFFFFFFFFFF0 + 16 = 0 passed, and
          // [fp + 8] faulted on this thread). The distance to the region's end, which cannot wrap.
          if (g_focus_slot[idx]) {
            ScanStack(out, ctx.sp, lo, hi);
          } else {
            for (size_t k = 0; k < kFrames && fp >= lo && fp < hi && hi - fp >= 16 && (fp & 7) == 0; ++k) {
              const u64 ret = reinterpret_cast<const u64*>(fp)[1];
              out.frames[k] = InText(ret) ? u32(ret - g_base) : 0xFFFFFFFFu;
              const u64 next = reinterpret_cast<const u64*>(fp)[0];
              if (next <= fp) {
                break;
              }
              fp = next;
            }
          }
        }
      }
      svcSetThreadActivity(h, ThreadActivity_Runnable);
      return true;
    };
    if (sample_stacks && focus) {
      for (size_t idx = 0; idx < kMaxThreads; ++idx) {
        if (g_focus_slot[idx]) sample_one(idx);
      }
    }
    for (size_t tries = 0; sample_stacks && tries < kMaxThreads; ++tries) {
      const size_t idx = rr;
      rr = (rr + 1) % kMaxThreads;
      // Focus mode: the focused threads are already sampled; the others in turn only when they use the CPU.
      if (focus && (g_focus_slot[idx] || g_slots[idx].cpu < 1.0)) {
        continue;
      }
      if (!g_slots[idx].handle.load() || !g_slots[idx].busy) {
        continue;
      }
      sample_one(idx);
      break;
    }
    if (focus && ++focus_refresh >= 500) {  // every half second: threads named after their creation
      focus_refresh = 0;
      RefreshFocus();
    }

    const u64 now = armGetSystemTick();
    // Once per second, FPS and resolution for the overlay (the profile report runs every 10 s).
    overlay.Step(now, tick_freq, true);
    if (hang_ticks) {
      const u64 presents = g_counters[0].load(std::memory_order_relaxed);
      if (presents != hang_presents) {
        hang_presents = presents;
        hang_since = now;
        hang_dumped = false;
      } else if (presents && !hang_dumped && hang_dumps < kHangDumps && now - hang_since >= hang_ticks) {
        hang_dumped = true;
        DumpHang(tick_freq, double(now - hang_since) / double(tick_freq), presents, ++hang_dumps);
      }
    }
    if (report && now - report_start >= kReportSeconds * tick_freq) {
      Report(now - report_start, tick_freq, counters_last, kModes[mode_index].name);
      if (g_ab_active.load(std::memory_order_relaxed)) {
        mode_index = (mode_index + 1) % kModeCount;
        g_skip_mask.store(kModes[mode_index].mask, std::memory_order_relaxed);
        if (mode_index == 0) {
          // Full cycle: it turns itself off and the game looks right again.
          g_ab_active.store(false, std::memory_order_relaxed);
        }
      }
      report_start = armGetSystemTick();
    }
  }
}

/* Priority 102: after switch_crash_hooks.c, before the SDK. */
__attribute__((constructor(102))) void StartProfiler() {
  g_base = reinterpret_cast<u64>(&_start);
  MemoryInfo mi;
  u32 page_info = 0;
  if (R_SUCCEEDED(svcQueryMemory(&mi, &page_info, g_base))) {
    g_text_lo = mi.addr;
    g_text_hi = mi.addr + mi.size;
  }
  Register(envGetMainThreadHandle());
  std::strncpy(g_slots[0].name, "main (UI)", sizeof(g_slots[0].name) - 1);
  // 0x2A: above everything in the game (audio runs at 0x2B), so the samples
  // are taken on time. It sleeps almost all the time.
  if (R_SUCCEEDED(__real_threadCreate(&g_thread, ProfilerMain, nullptr, nullptr, 0x10000, 0x2A,
                                      -2))) {
    threadStart(&g_thread);
  }
}

}  // namespace

/*
 * renut_nx_ultimate_base port 282 (blur-nx's boot crash of 2026-11-23 17:32:19; ds2-nx 2026-11-25): deko3d's
 * dkMemBlockCreate aborts the process when nvMapCreate or the GPU mapping (MapBufferEx) fails, with no failure path for
 * the caller. A failed call is made again after waits of 1, 2, 4 ... 250 ms, for up to switch_nv_map_retry_ms (10000;
 * 0: no second call), and each failure, saved or not, goes to stderr (rex_stderr.log) with the result codes, the calls,
 * the time and the process's unused memory. switch_nv_fail_inject (a test): every Nth call's first try fails here.
 */
static u32 RexNvCvar(const char* name, s64 fallback, std::atomic<s64>& cache) {
  s64 v = cache.load(std::memory_order_relaxed);
  if (v < 0) {
    const std::string str = rex::cvar::GetFlagByName(name);
    v = str.empty() ? fallback : std::strtol(str.c_str(), nullptr, 10);
    if (v < 0) v = 0;
    cache.store(v, std::memory_order_relaxed);
  }
  return static_cast<u32>(v);
}
static std::atomic<s64> g_rex_nv_retry_ms{-1}, g_rex_nv_inject{-1};
static std::atomic<u32> g_rex_nv_inject_calls{0}, g_rex_nv_fail_seq{0};
static bool RexNvInjectFailure() {
  const u32 k = RexNvCvar("switch_nv_fail_inject", 0, g_rex_nv_inject);
  return k > 0 && (g_rex_nv_inject_calls.fetch_add(1, std::memory_order_relaxed) + 1) % k == 0;
}
template <typename Call>
static Result RexNvRetry(const char* what, Result rc, u64 size, u64 addr, Call&& call) {
  const u64 t0 = armGetSystemTick();
  const u32 budget = RexNvCvar("switch_nv_map_retry_ms", 10000, g_rex_nv_retry_ms);
  const Result first = rc;
  u32 calls = 1;
  u64 wait_ms = 1;
  while (R_FAILED(rc)) {
    const u64 spent = armTicksToNs(armGetSystemTick() - t0) / 1000000ULL;
    if (spent >= budget) break;
    __real_svcSleepThread(static_cast<s64>(std::min<u64>(wait_ms, budget - spent)) * 1000000LL);
    wait_ms = std::min<u64>(wait_ms * 2, 250);
    rc = call();
    ++calls;
  }
  u64 total = 0, used = 0;
  svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
  svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
  fprintf(stderr,
          "[nv] failure %u: %s of %" PRIu64 " KiB (0x%" PRIx64 ") failed with 0x%X (%04u-%04u): %s after %u calls in "
          "%u ms (the last 0x%X); process %" PRIu64 " MB unused (switch_nv_map_retry_ms)\n",
          g_rex_nv_fail_seq.fetch_add(1, std::memory_order_relaxed) + 1, what, size >> 10, addr, first,
          2000 + R_MODULE(first), R_DESCRIPTION(first), R_SUCCEEDED(rc) ? "made" : "STILL FAILING", calls,
          static_cast<u32>(armTicksToNs(armGetSystemTick() - t0) / 1000000ULL), rc,
          total > used ? (total - used) >> 20 : 0);
  fflush(stderr);
  return rc;
}

extern "C" {

Result __wrap_threadCreate(Thread* t, ThreadFunc entry, void* arg, void* stack_mem,
                           size_t stack_sz, int prio, int cpuid) {
  const Result rc = __real_threadCreate(t, entry, arg, stack_mem, stack_sz, prio, cpuid);
  if (R_SUCCEEDED(rc) && t) {
    Register(t->handle);
  }
  return rc;
}

Result __wrap_threadClose(Thread* t) {
  if (t) {
    Unregister(t->handle);
  }
  return __real_threadClose(t);
}

/* libnx calls that cost IPC or walk memory. See g_calls. */
Result __wrap_nvFenceWait(NvFence* f, s32 timeout_us) {
  const u64 from = armGetSystemTick();
  const Result rc = __real_nvFenceWait(f, timeout_us);
  Note(timeout_us == 0 ? kFenceQuery : kFenceWait, from);
  return rc;
}

Result __wrap_nvGpuChannelKickoff(NvGpuChannel* c) {
  const u64 from = armGetSystemTick();
  const Result rc = __real_nvGpuChannelKickoff(c);
  Note(kKickoff, from);
  return rc;
}

Result __wrap_nvMapCreate(NvMap* m, void* cpu_addr, u32 size, u32 align, NvKind kind, bool is_cpu_cacheable) {
  const u64 from = armGetSystemTick();
  Result rc = RexNvInjectFailure() ? MAKERESULT(Module_LibnxNvidia, LibnxNvidiaError_Timeout)
                                   : __real_nvMapCreate(m, cpu_addr, size, align, kind, is_cpu_cacheable);
  if (R_FAILED(rc)) {  // port 282
    rc = RexNvRetry("nvMapCreate", rc, size, reinterpret_cast<u64>(cpu_addr),
                    [&] { return __real_nvMapCreate(m, cpu_addr, size, align, kind, is_cpu_cacheable); });
  }
  Note(is_cpu_cacheable ? kNvMapCached : kNvMapNoCache, from, size);
  return rc;
}

Result __wrap_nvAddressSpaceAllocFixed(NvAddressSpace* a, bool sparse, u64 size, iova_t iova) {
  const u64 from = armGetSystemTick();
  const Result rc = __real_nvAddressSpaceAllocFixed(a, sparse, size, iova);
  Note(kReserveAddress, from, size);
  return rc;
}

Result __wrap_nvioctlNvhostAsGpu_MapBufferEx(u32 fd, u32 flags, u32 kind, u32 nvmap_handle, u32 page_size,
                                             u64 buffer_offset, u64 mapping_size, u64 input_offset, u64* offset) {
  const u64 from = armGetSystemTick();
  Result rc = RexNvInjectFailure() ? MAKERESULT(Module_LibnxNvidia, LibnxNvidiaError_Timeout)
                                   : __real_nvioctlNvhostAsGpu_MapBufferEx(fd, flags, kind, nvmap_handle, page_size,
                                                                           buffer_offset, mapping_size, input_offset,
                                                                           offset);
  if (R_FAILED(rc)) {  // port 282
    rc = RexNvRetry("the GPU mapping", rc, mapping_size, nvmap_handle, [&] {
      return __real_nvioctlNvhostAsGpu_MapBufferEx(fd, flags, kind, nvmap_handle, page_size, buffer_offset,
                                                   mapping_size, input_offset, offset);
    });
  }
  Note(kMappingGpu, from, mapping_size);
  return rc;
}

void __wrap_armDCacheClean(void* addr, size_t size) {
  const u64 from = armGetSystemTick();
  __real_armDCacheClean(addr, size);
  Note(kCacheClean, from, size);
}

/*
 * The presentation interval (sa2_interval_swap).
 *
 * It is reapplied on every present, not when the chain is created, on purpose: the WSI sets it to 1
 * when creating the swapchain, and the chain is recreated when switching from docked to handheld.
 * With 0 nothing is touched and the swapchain mode rules (IMMEDIATE -> interval 0).
 *
 * libnx only accepts interval 0 if the NWindow has three or more buffers; the Horizon WSI always
 * configures exactly 3, so the condition holds. 2 is always accepted.
 *
 * Warning: it is 0 and must stay that way. Measured: with the current frame time, setting 2 sends
 * 22 % of the frames to 66.7 ms. It only makes sense with a median frame time below 31 ms.
 */
std::atomic<unsigned> g_interval_swap{0};

Result __wrap_nwindowQueueBuffer(NWindow* nw, s32 slot, const NvMultiFence* fence) {
  const u64 from = armGetSystemTick();
  const unsigned request = g_interval_swap.load(std::memory_order_relaxed);
  if (request != 0 && nw != nullptr && nw->swap_interval != request) {
    nwindowSetSwapInterval(nw, request);
  }
  const Result rc = __real_nwindowQueueBuffer(nw, slot, fence);
  Note(kQueueBuffer, from);
  return rc;
}

Result __wrap_bqDequeueBuffer(Binder* b, bool async, u32 width, u32 height, s32 format, u32 usage, s32* buf,
                              NvMultiFence* fence) {
  const u64 from = armGetSystemTick();
  const Result rc = __real_bqDequeueBuffer(b, async, width, height, format, usage, buf, fence);
  Note(kDequeueBuffer, from);
  return rc;
}

void __wrap_svcSleepThread(s64 nano) {
  const u64 from = armGetSystemTick();
  __real_svcSleepThread(nano);
  Note(nano == 0 ? kSleep0 : nano < 0 ? kSleepYield : nano <= 1000000 ? kSleepShort : kSleepLong, from);
}

/*
 * Counters: 0 = guest present, 1 = read emulated through the shadow,
 * 2 = fault resolved by an SDK handler, 3 = retry emulated through the
 * shadow, 4 = SEH. 28..32 = draws per surface width from IssueDraw
 * (1600 or more, 1280-1599, 640-1279, 256-639, under 256).
 */
// ds2-nx (2026-11-23): the game thread's Swap release, in armGetSystemTick ticks (switch_profile_raw's frame marks).
void RexSwitchPerfFrame(u64 tick) {
  const u64 i = g_num_frame_marks.load(std::memory_order_relaxed);
  g_frame_marks[i % kMaxFrameMarks] = tick;
  g_num_frame_marks.store(i + 1, std::memory_order_release);
}

// A long frame, in armGetSystemTick ticks (see WindowHitch).
void RexSwitchPerfHitch(u64 start, u64 end) {
  const u32 i = g_num_hitches.fetch_add(1);
  if (i < kMaxHitches) {
    g_hitches[i] = {start, end};
  }
}

void RexSwitchPerfExclusiveCore(int core) {
  // 10 + K: core K, light guest threads allowed on it too.
  // 10 + K: light guest threads allowed on K; 20 + K: the render thread raised above the ring thread.
  // Both may be combined: 30 + K.
  if (core < 0) return;
  g_core_render.store(core >= 20, std::memory_order_relaxed);
  g_light_core.store((core % 20) >= 10, std::memory_order_relaxed);
  g_exclusive_core.store(core % 10, std::memory_order_relaxed);
}

void RexSwitchPerfResolution(unsigned w, unsigned h) {
  g_resolution.store(((w & 0xFFFF) << 16) | (h & 0xFFFF), std::memory_order_relaxed);
}

// See g_interval_swap, next to the nwindowQueueBuffer wrapper. 0 = touch nothing (the normal case).
void RexSwitchPerfIntervalSwap(unsigned vblanks) {
  g_interval_swap.store(vblanks, std::memory_order_relaxed);
}

void RexSwitchPerfCount(unsigned id) {
  if (id < kCounterCount) {
    g_counters[id].fetch_add(1, std::memory_order_relaxed);
  }
  if (id == 0) {
    // Counter 0 is presents. The console overlay clears the "alive" mark and the resolution mark and
    // only waits 100 ms, so it has to be answered on every frame, not once per second. It is writing a
    // few bytes to shared memory.
    const uint32_t res = g_resolution.load(std::memory_order_relaxed);
    rex::ui::switch_saltynx::Beat(res >> 16, res & 0xFFFF);
  }
}

/*
 * 5 draws, 6 scissor area of the draws (pixels), 7 queue submissions,
 * 9 resolves, 10 resolve area, 11 render target transfer calls,
 * 12 render targets transferred, 13 transfer draws, 14 textures loaded,
 * 15 shared memory bytes uploaded, 16 pipelines created, 17 physical memory
 * chunks committed on touch, 18 chunks mapped into a view on touch,
 * 21 clipped audio samples, 22 audio buffers with a peak of 0.98 or more.
 */
void RexSwitchPerfAdd(unsigned id, u64 value) {
  if (id < kCounterCount) {
    g_counters[id].fetch_add(value, std::memory_order_relaxed);
  }
}

/* max counter (23 = audio mix peak in ten-thousandths; the report resets it to 0). */
void RexSwitchPerfMax(unsigned id, u64 value) {
  if (id >= kCounterCount) {
    return;
  }
  u64 actual = g_counters[id].load(std::memory_order_relaxed);
  while (value > actual && !g_counters[id].compare_exchange_weak(actual, value, std::memory_order_relaxed)) {
  }
}

/*
 * Bits: 1 draws, 2 transfers, 4 resolves, 8 texture loads,
 * 16 presentation effect, 32 tiled dispatch.
 */
bool RexSwitchPerfSkip(unsigned bit) {
  return (g_skip_mask.load(std::memory_order_relaxed) & bit) != 0;
}

void RexSwitchPerfSetThreadName(u32 handle, const char* name) {
  if (!handle || !name) {
    return;
  }
  for (auto& s : g_slots) {
    if (s.handle.load() == handle) {
      char tmp[sizeof(s.name)]{};
      std::strncpy(tmp, name, sizeof(tmp) - 1);
      std::memcpy(s.name, tmp, sizeof(tmp));
      return;
    }
  }
}

}  // extern "C"
