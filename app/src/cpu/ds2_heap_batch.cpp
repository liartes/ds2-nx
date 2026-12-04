// Dark Souls II: the game heaps' frees given back in batches (ds2-nx, 2026-11-24, the critical-section census).
//
// The census (kernel_critsec_census, run c1e-1124) put 65 % of the critical-section waits on three heap locks, taken
// through sub_8251B060 (the locked free: lock object at heap + 28, its vtable's +8 takes it, sub_826BDB18 frees, +16
// gives it back) and the locked allocs sub_8251B3E8 / sub_8251B388: morpheme's node updates and the render lists
// allocate and free there from the main thread and the three workers at once.
//
// ds2_heap_free_batch = N (2-32; 0 = off): a thread's frees to one heap are kept in a small thread-local list and
// given back N at a time under one taking of the lock, so the frees take the lock N times less often. What an alloc
// may return does not change: a block kept here is still allocated in the heap's eyes. A list is given back early
// when a frame has gone by since its first block (at the thread's next free), so a block waits about a frame at most
// (a thread that stops freeing keeps at most N - 1 blocks a heap). A list whose heap's header changed meanwhile (its
// vtable, its lock object's vtable: the heap destroyed) is not given back but dropped and counted (a leak rather
// than a free into a dead heap); a line every 10 s says how many were batched, given back and dropped.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>

REXCVAR_DEFINE_INT32(ds2_heap_free_batch, 0, "DS2/CPU",
                     "The game heaps' locked frees (sub_8251B060) kept per thread and given back this many at a time "
                     "under one taking of the heap's lock (at the latest a frame later); 0 = off")
    .range(0, 32)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_8251B060);
REX_EXTERN(__imp__sub_826BDB18);

extern std::atomic<uint64_t> g_ds2_game_frames;  // src/ds2_capture.cpp

namespace {

inline uint8_t* Host(uint8_t* base, uint32_t address) {
#if REX_PLATFORM_WIN32
  return base + address + (address >= 0xE0000000u ? 0x1000u : 0u);
#else
  return base + address;
#endif
}
inline uint32_t L32(uint8_t* base, uint32_t address) {
  uint32_t v;
  std::memcpy(&v, Host(base, address), 4);
  return __builtin_bswap32(v);
}
inline void S32(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(Host(base, address), &value, 4);
}

inline PPCFunc* Resolve(uint32_t target) { return rex::runtime::ResolveIndirectFunction(target); }

constexpr int kSlots = 4;
constexpr int kMaxBatch = 32;
struct Pending {
  uint32_t heap = 0, vt_heap = 0, vt_lock = 0, n = 0;
  uint64_t frame = 0;
  uint32_t blocks[kMaxBatch];
};
thread_local Pending t_pending[kSlots];
thread_local uint32_t t_next_victim = 0;

struct Counts {
  std::atomic<uint64_t> frees{0}, batched{0}, given{0}, dropped{0}, lock_takings{0};
  std::atomic<int64_t> last{0};
} g_counts;

void Report() {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_counts.last.load(std::memory_order_relaxed);
  if (last == 0) {
    g_counts.last.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 10 || !g_counts.last.compare_exchange_strong(last, now)) return;
  REXLOG_INFO("[heap batch] {} frees, {} kept, {} given back in {} lock takings, {} dropped (heap gone)",
              g_counts.frees.load(), g_counts.batched.load(), g_counts.given.load(), g_counts.lock_takings.load(),
              g_counts.dropped.load());
}

// The original's steps for every kept block, under one taking of the lock: (lock vtable + 8)(heap + 28, -1), then
// sub_826BDB18(heap, block) each, then (lock vtable + 16)(heap + 28). A frame on the guest stack, as the original's.
void GiveBack(PPCContext& ctx, uint8_t* base, Pending& p) {
  if (p.n == 0) return;
  const uint32_t heap = p.heap;
  if (L32(base, heap) != p.vt_heap || L32(base, heap + 28) != p.vt_lock) {
    g_counts.dropped.fetch_add(p.n, std::memory_order_relaxed);
    p.n = 0;
    return;
  }
  const PPCRegister r3 = ctx.r3, r4 = ctx.r4;
  const uint32_t caller_sp = ctx.r1.u32;
  ctx.r1.u32 = caller_sp - 112;
  S32(base, ctx.r1.u32, caller_sp);
  ctx.r3.u64 = heap + 28;
  ctx.r4.s64 = -1;
  Resolve(L32(base, p.vt_lock + 8))(ctx, base);
  for (uint32_t i = 0; i < p.n; ++i) {
    ctx.r3.u64 = heap;
    ctx.r4.u64 = p.blocks[i];
    __imp__sub_826BDB18(ctx, base);
  }
  ctx.r3.u64 = heap + 28;
  Resolve(L32(base, L32(base, heap + 28) + 16))(ctx, base);
  ctx.r1.u32 = caller_sp;
  ctx.r3 = r3;
  ctx.r4 = r4;
  g_counts.given.fetch_add(p.n, std::memory_order_relaxed);
  g_counts.lock_takings.fetch_add(1, std::memory_order_relaxed);
  p.n = 0;
}

}  // namespace

REX_HOOK_RAW(sub_8251B060) {
  static const uint32_t batch = uint32_t(REXCVAR_GET(ds2_heap_free_batch));
  const uint32_t heap = ctx.r3.u32, block = ctx.r4.u32;
  if (batch < 2 || block == 0) {
    __imp__sub_8251B060(ctx, base);
    return;
  }
  g_counts.frees.fetch_add(1, std::memory_order_relaxed);
  const uint64_t frame = g_ds2_game_frames.load(std::memory_order_relaxed);
  Pending* slot = nullptr;
  for (Pending& p : t_pending) {
    if (p.n && p.heap == heap) {
      slot = &p;
      break;
    }
  }
  if (slot && slot->frame != frame) GiveBack(ctx, base, *slot);  // a frame has gone by: the kept ones go first
  if (!slot || slot->n == 0) {
    if (!slot) {
      for (Pending& p : t_pending) {
        if (p.n == 0) {
          slot = &p;
          break;
        }
      }
      if (!slot) {  // four heaps already kept from: the oldest list goes back
        slot = &t_pending[t_next_victim++ % kSlots];
        GiveBack(ctx, base, *slot);
      }
    }
    slot->heap = heap;
    slot->vt_heap = L32(base, heap);
    slot->vt_lock = L32(base, heap + 28);
    slot->frame = frame;
  }
  slot->blocks[slot->n++] = block;
  g_counts.batched.fetch_add(1, std::memory_order_relaxed);
  if (slot->n >= batch) GiveBack(ctx, base, *slot);
  ctx.r3.u64 = 0;  // the unlock's result, as the original returns it
  Report();
}
