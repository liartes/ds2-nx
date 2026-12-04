// NOT BUILT (2026-11-25): this cache hung the game at its start twice (runs hc1-1125, hd1-1125: the main thread walks a
// linked list of objects that never ends in sub_82F5C5C8, a sign of a block handed to two owners), cause not found;
// and with kernel_critsec_spin = 256 the two small heaps it targets are down to 3.6 % of the waits (run hc0-1125).
// Kept out of app/src so that tools/direct_calls.py does not count its addresses as hooked.
// Dark Souls II: a per-thread cache of small blocks in front of the game heaps' small-block allocator (ds2-nx,
// 2026-11-25, the critical-section census's fourth way, docs/cpu-study-2026-11-24.md "The heaps' locks").
//
// The census (c1e-1124) put 34 % of the critical-section waits on the small-block allocator of two game heaps
// (sections 40100E08 and 407B55C8): its lock object at heap + 288, taken by
//   sub_8251B388 (alloc: sub_826BB780(heap, size)), sub_8251B3E8 (aligned alloc: sub_826BBAE8(heap, size, align),
//   which is sub_826BB780 itself for an alignment up to 16) and sub_8251BAC8 (free: sub_826BB928(heap, block)),
// from the main thread and the three workers at once (morpheme's node updates, the render lists).
//
// The allocator (read from the generated code): segregated bins by log2 size, a bitmap at +0, the heap's range at +4 /
// +8, its free bytes at +12, its block count at +16, the bins at +24 + 8 k. A block's chunk starts 8 bytes before it:
// chunk + 4 is the next chunk's address | 1 (in use) | 2 (the one before is free), the next chunk's +0 points back.
// A request of `size` takes a chunk of r5 = 12 if size <= 12 else ((size + 3) & ~15) + 12 usable bytes (sub_826BB4F0
// gives a block's usable bytes: (next & ~3) - chunk - 4).
//
// ds2_heap_cache = N (0 = off; 4-32): a thread's frees of blocks up to 508 usable bytes are kept in the thread's own
// lists, one per size class ((usable - 12) / 16), up to N blocks a class, and the thread's next allocs of that class
// from that heap are served from them without the lock. A kept block stays allocated in the heap's eyes (its free
// bytes and count do not move): nothing the heap does can hand it out twice. Safety:
// - a list is given back (under one taking of the lock) when its heap has not been used by the thread for 60 frames,
//   when the thread needs a fifth heap, and when an alloc fails (then the alloc is tried again: the out-of-memory
//   handler is never called because of blocks kept here);
// - before a block is served again its chunk is checked (in use, the next chunk after it in the heap's range), and a heap whose header changed (its lock's vtable, its range) has its lists dropped, not given back (a leak
//   rather than a write into a heap made again at the same place); both counted in the 10 s [heap cache] line.
// The alloc wrappers' contract is kept: r3 is the block (or 0), the other volatile registers are what the original
// leaves them (scratch for the callers: the wrappers are called through bl / bctrl only).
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

REXCVAR_DEFINE_INT32(ds2_heap_cache, 0, "DS2/CPU",
                     "The game heaps' small blocks (sub_8251B388 / B3E8 / BAC8, up to 508 bytes) kept per thread and "
                     "size class, up to this many a class, and served again to the same thread without the heap's lock; "
                     "0 = off")
    .range(0, 32)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_8251B388);
REX_EXTERN(__imp__sub_8251B3E8);
REX_EXTERN(__imp__sub_8251BAC8);
REX_EXTERN(__imp__sub_826BB928);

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

constexpr uint32_t kLock = 288;      // the small allocator's lock object (its vtable: +8 take, +16 give back)
constexpr uint32_t kClasses = 32;    // usable 12, 28, ..., 508
constexpr uint32_t kMaxPerClass = 32;
constexpr int kHeaps = 4;
constexpr uint64_t kIdleFrames = 60;

struct HeapCache {
  uint32_t heap = 0, vt_lock = 0, lo = 0, hi = 0, kept = 0;
  uint64_t frame = 0;
  uint8_t n[kClasses] = {};
  uint32_t blocks[kClasses][kMaxPerClass];
};
// Made at a thread's first free (16 KB: kept out of the static TLS block every thread gets).
struct ThreadCache {
  HeapCache heaps[kHeaps];
  uint32_t victim = 0;
};
thread_local ThreadCache* t_lists = nullptr;

struct Counts {
  std::atomic<uint64_t> allocs{0}, served{0}, frees{0}, kept{0}, given{0}, takings{0}, dropped{0}, bad{0},
      retries{0};
  std::atomic<int64_t> last{0};
} g_counts;

inline void Add(std::atomic<uint64_t>& c, uint64_t n = 1) { c.fetch_add(n, std::memory_order_relaxed); }

void Report() {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_counts.last.load(std::memory_order_relaxed);
  if (last == 0) {
    g_counts.last.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 10 || !g_counts.last.compare_exchange_strong(last, now)) return;
  auto take = [](std::atomic<uint64_t>& c) { return c.exchange(0, std::memory_order_relaxed); };
  REXLOG_WARN("[heap cache] {} s: {} allocs, {} served from the threads' lists; {} frees, {} kept; {} given back in {} "
              "lock takings; {} dropped (heap changed), {} refused (chunk changed), {} allocs tried again",
              now - last, take(g_counts.allocs), take(g_counts.served), take(g_counts.frees), take(g_counts.kept),
              take(g_counts.given), take(g_counts.takings), take(g_counts.dropped), take(g_counts.bad),
              take(g_counts.retries));
}

inline uint32_t ClassOfRequest(uint32_t size) {
  if (size > 508) return kClasses;
  const uint32_t r5 = size <= 12 ? 12 : ((size + 3) & ~15u) + 12;
  return (r5 - 12) >> 4;  // >= kClasses: not cached
}

inline bool SameHeap(uint8_t* base, const HeapCache& c) {
  return L32(base, c.heap + kLock) == c.vt_lock && L32(base, c.heap + 4) == c.lo && L32(base, c.heap + 8) == c.hi;
}

void Forget(HeapCache& c) {
  std::memset(c.n, 0, sizeof(c.n));
  c.kept = 0;
  c.heap = 0;
}

// Every kept block back to the heap under one taking of its lock, as sub_8251BAC8 does for one: (lock vtable + 8)(heap
// + 288, -1), sub_826BB928(heap, block) each, (lock vtable + 16)(heap + 288). A frame on the guest stack.
void GiveBack(PPCContext& ctx, uint8_t* base, HeapCache& c) {
  if (c.kept == 0) {
    c.heap = 0;
    return;
  }
  if (!SameHeap(base, c)) {
    Add(g_counts.dropped, c.kept);
    Forget(c);
    return;
  }
  const PPCRegister r3 = ctx.r3, r4 = ctx.r4, r5 = ctx.r5;
  const uint32_t caller_sp = ctx.r1.u32;
  ctx.r1.u32 = caller_sp - 112;
  S32(base, ctx.r1.u32, caller_sp);
  ctx.r3.u64 = c.heap + kLock;
  ctx.r4.s64 = -1;
  Resolve(L32(base, c.vt_lock + 8))(ctx, base);
  for (uint32_t k = 0; k < kClasses; ++k) {
    for (uint32_t i = 0; i < c.n[k]; ++i) {
      ctx.r3.u64 = c.heap;
      ctx.r4.u64 = c.blocks[k][i];
      __imp__sub_826BB928(ctx, base);
    }
  }
  ctx.r3.u64 = c.heap + kLock;
  Resolve(L32(base, L32(base, c.heap + kLock) + 16))(ctx, base);
  ctx.r1.u32 = caller_sp;
  ctx.r3 = r3;
  ctx.r4 = r4;
  ctx.r5 = r5;
  Add(g_counts.given, c.kept);
  Add(g_counts.takings);
  Forget(c);
}

// The thread's lists for `heap`, the idle ones given back first. Null when none is kept (find_only) or made.
HeapCache* Find(PPCContext& ctx, uint8_t* base, uint32_t heap, bool make) {
  if (!t_lists) {
    if (!make) return nullptr;
    t_lists = new ThreadCache();
  }
  HeapCache* const t_cache = t_lists->heaps;
  const uint64_t frame = g_ds2_game_frames.load(std::memory_order_relaxed);
  HeapCache* found = nullptr;
  HeapCache* empty = nullptr;
  for (int i = 0; i < kHeaps; ++i) {
    HeapCache& c = t_cache[i];
    if (c.heap && c.heap != heap && frame - c.frame > kIdleFrames) GiveBack(ctx, base, c);
    if (c.heap == heap) found = &c;
    else if (!c.heap && !empty) empty = &c;
  }
  if (found) {
    if (!SameHeap(base, *found)) {
      Add(g_counts.dropped, found->kept);
      Forget(*found);
      found = nullptr;
    } else {
      found->frame = frame;
      return found;
    }
  }
  if (!make) return nullptr;
  if (!empty) {
    empty = &t_cache[t_lists->victim++ % kHeaps];
    GiveBack(ctx, base, *empty);
  }
  empty->heap = heap;
  empty->vt_lock = L32(base, heap + kLock);
  empty->lo = L32(base, heap + 4);
  empty->hi = L32(base, heap + 8);
  empty->frame = frame;
  return empty;
}

// A kept block still looks as the heap left it: in use, its next chunk after it and in the heap's range. (Not the next
// chunk's back pointer: it is only kept while this chunk is free; an allocated block's last 4 usable bytes are that
// word, which the game writes. The first build checked it, refused good blocks and leaked them: the game hung at its
// start, run hc1-1125.)
inline bool ChunkIntact(uint8_t* base, const HeapCache& c, uint32_t block) {
  const uint32_t chunk = block - 8, word = L32(base, chunk + 4), next = word & ~3u;
  return (word & 1) && next > chunk && next >= c.lo && next <= c.hi;
}

// r3 = a kept block of the request's class, or false (r3 untouched).
bool Serve(PPCContext& ctx, uint8_t* base, uint32_t heap, uint32_t size) {
  const uint32_t k = ClassOfRequest(size);
  if (k >= kClasses) return false;
  HeapCache* c = Find(ctx, base, heap, false);
  if (!c) return false;
  while (c->n[k]) {
    const uint32_t block = c->blocks[k][--c->n[k]];
    --c->kept;
    if (ChunkIntact(base, *c, block)) {
      ctx.r3.u64 = block;
      Add(g_counts.served);
      return true;
    }
    Add(g_counts.bad);  // left as it is: not ours to free any more
  }
  return false;
}

// After an alloc that returned 0: the thread's blocks of that heap back, and the alloc tried again.
template <typename Original>
void Retry(PPCContext& ctx, uint8_t* base, const PPCRegister& r3, const PPCRegister& r4, const PPCRegister& r5,
           Original original) {
  if (ctx.r3.u32 != 0 || !t_lists) return;
  for (HeapCache& c : t_lists->heaps) {
    if (c.heap == r3.u32 && c.kept) {
      GiveBack(ctx, base, c);
      Add(g_counts.retries);
      ctx.r3 = r3;
      ctx.r4 = r4;
      ctx.r5 = r5;
      original(ctx, base);
      return;
    }
  }
}

uint32_t Limit() {
  static const uint32_t limit = uint32_t(REXCVAR_GET(ds2_heap_cache));
  return limit >= 4 ? limit : 0;
}

}  // namespace

REX_HOOK_RAW(sub_8251B388) {
  if (!Limit()) {
    __imp__sub_8251B388(ctx, base);
    return;
  }
  Add(g_counts.allocs);
  if (Serve(ctx, base, ctx.r3.u32, ctx.r4.u32)) return;
  const PPCRegister r3 = ctx.r3, r4 = ctx.r4, r5 = ctx.r5;
  __imp__sub_8251B388(ctx, base);
  Retry(ctx, base, r3, r4, r5, __imp__sub_8251B388);
  Report();
}

REX_HOOK_RAW(sub_8251B3E8) {
  const uint32_t align = ctx.r5.u32;
  // Up to 16 (a power of two) sub_826BBAE8 is sub_826BB780: the same blocks as sub_8251B388's.
  if (!Limit() || align > 16 || (align & (align - 1)) != 0) {
    __imp__sub_8251B3E8(ctx, base);
    return;
  }
  Add(g_counts.allocs);
  if (Serve(ctx, base, ctx.r3.u32, ctx.r4.u32)) return;
  const PPCRegister r3 = ctx.r3, r4 = ctx.r4, r5 = ctx.r5;
  __imp__sub_8251B3E8(ctx, base);
  Retry(ctx, base, r3, r4, r5, __imp__sub_8251B3E8);
}

REX_HOOK_RAW(sub_8251BAC8) {
  const uint32_t limit = Limit();
  const uint32_t heap = ctx.r3.u32, block = ctx.r4.u32;
  if (!limit || block == 0) {
    __imp__sub_8251BAC8(ctx, base);
    return;
  }
  Add(g_counts.frees);
  // Only a block the original would free without complaint: in the heap's range, in use.
  const uint32_t lo = L32(base, heap + 4), hi = L32(base, heap + 8);
  if (block < lo || block > hi || (L32(base, block - 4) & 1) == 0) {
    __imp__sub_8251BAC8(ctx, base);
    return;
  }
  const uint32_t word = L32(base, block - 4);
  const uint32_t usable = (word & ~3u) - (block - 8) - 4;  // sub_826BB4F0
  const uint32_t k = usable >= 12 ? (usable - 12) >> 4 : kClasses;
  if (k >= kClasses) {
    __imp__sub_8251BAC8(ctx, base);
    return;
  }
  HeapCache* c = Find(ctx, base, heap, true);
  if (c->n[k] >= limit) {
    __imp__sub_8251BAC8(ctx, base);
    return;
  }
  c->blocks[k][c->n[k]++] = block;
  ++c->kept;
  Add(g_counts.kept);
  ctx.r3.u64 = 0;  // the unlock's result, as the original returns it
  Report();
}
