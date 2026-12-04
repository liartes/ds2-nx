// Dark Souls II: four hot loops of the main thread in native code, with prefetches (ds2-nx, 2026-11-23, the next hot
// points 7, 8, 9 and 16 of docs/cpu-study-2026-11-23.md, profile p20-1123).
//
// The console's samples put most of each function's own time on one load: the first touch of an object the loop has
// just reached (a cache miss; the main thread waits on memory, the RAM study). Each native here does what the PPC code
// does, in the same order (the same guest loads, stores and calls), and asks for the next objects' lines early, so
// their misses overlap the work on the current one instead of following it.
//
//   9  sub_825A4310(obj, arg, first, count): for `count` circular lists of the array at obj + 4 + first * 8, calls
//      each node's object's virtual method 6 (vtable + 24) with arg; obj + 260 holds the list index while it runs, -1
//      after. 73 % of its samples on the load of the node's vtable. Native: the next node's object is prefetched before
//      the call (the next pointer is still read again after it, as the original does: the call may unlink).
//   8  sub_82FB4328(self, queue): the occlusion query manager's pass over its array of query objects (self + 28 to
//      self + 32): a query in state 2 (issued) posts an event to `queue` (sub_82FB4B70), any other is reset and moved
//      out (sub_826AC788 erases it, sub_826AC360 appends it to the free list at self + 4). 61 % of its samples on the
//      load of the state (+12). Native: the state lines of the next four queries are prefetched.
//   7  sub_829E82D0(query, out, size): Direct3D's GetData. Type 9 (occlusion) is done here: the fence test (with the
//      KickOff when the query's fence is the current one), then per tile the differences of the GPU's little-endian
//      ZPass / ZFail counters summed into out[0..3], and the -275 sentinel of a query not written yet. Its two
//      hottest loads were the query's own first lines (+0, +148): prefetched together at the entry, the two misses
//      overlap. The other types: the recompiled code.
//  16  sub_82FB1690(node, visitor): a quadtree's visit (four children at +48, the objects' list at +32 / +36, 64-bit
//      layer masks at +176 / +184 against the visitor's at +4; the visitor's methods 4, 5 and 6 test a box, visit an
//      object, end a level). A node is four cache lines: the four children's lines are prefetched before the first
//      is visited, the next object records before each object's test.
//
// The guest stack frames are kept (ctx.r1 moves as the original's does) for the guest functions called. The stack
// slots the originals use as scratch (an ld split through 80(r1), a spilled address) are not written: below the
// stack pointer and read by no one.
//
// ds2_native_hot: a bit per function (1 = point 9, 2 = point 8, 4 = point 7, 8 = point 16); 0 = all recompiled.

#include <algorithm>
#include <rex/latched_switch.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>

#include "renut_engine/gpu/ds2_occlusion.h"

REXCVAR_DEFINE_BOOL(ds2_native_hot_verify_getdata, false, "DS2/CPU",
                    "With ds2_native_hot's bit 4: each occlusion GetData run by the recompiled code first, its "
                    "result, output words and query flags kept, then again natively from the same state, and the two "
                    "compared (a log line every 10 s; the recompiled one's result stands)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(ds2_native_hot, 15, "DS2/CPU",
                     "Hot loops of the main thread in native code with prefetches, a bit each: 1 = the objects' "
                     "update lists (sub_825A4310), 2 = the occlusion queries' pass (sub_82FB4328), 4 = Direct3D's "
                     "GetData of occlusion queries (sub_829E82D0), 8 = the quadtree visit (sub_82FB1690); 0 = the "
                     "recompiled code")
    .range(0, 15)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// ds2-nx (2026-12-02): what the occlusion queries answer (diagnostic). The combat session of 2026-11-27 had ~6 % of the
// main thread's running time in them (GetData, the queries' pass, the events).
REXCVAR_DEFINE_BOOL(ds2_occlusion_census, false, "DS2/CPU",
                    "Diagnostic: every 10 s the occlusion queries' passes, the queries in their arrays (in state 2: "
                    "issued), the GetData answers (waiting for the fence, for the counters, done: 0 / 1 (with ds2_occlusion_queries: 1-10) / more)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// ds2-nx (2026-11-24, the CPU study's lead 23): the update lists two objects ahead. The objects' update method
// (sub_8258F790, vtable + 24) loads obj + 32, then that pointer + 568: the second load was 45 % of its own time. Before
// object N's call: object N+2's first line (N+1's next pointer, in N+1's line asked for one object earlier) and the line
// at (N+1's obj + 32) + 568. Exact: reads of the list as it is before the call, and prefetches.
REXCVAR_DEFINE_BOOL(ds2_native_hot_deep, false, "DS2/CPU",
                    "With ds2_native_hot's bit 1: the update lists prefetch two objects ahead, and the line the next "
                    "object's update reads through its +32 pointer (+568)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_825A4310);
REX_EXTERN(__imp__sub_82FB4328);
REX_EXTERN(__imp__sub_829E82D0);
REX_EXTERN(__imp__sub_82FB1690);
REX_EXTERN(sub_82FB4B70);
REX_EXTERN(sub_826AC788);
REX_EXTERN(sub_826AC360);
REX_EXTERN(sub_829D97E8);  // D3D CDevice::KickOff (Renut's KickOff_hook)
REX_EXTERN(sub_82FB2898);
REX_EXTERN(sub_82FB28C8);
REX_EXTERN(sub_82FB1690);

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
inline uint32_t LE32(uint8_t* base, uint32_t address) {  // lwbrx
  uint32_t v;
  std::memcpy(&v, Host(base, address), 4);
  return v;
}
inline uint8_t L8(uint8_t* base, uint32_t address) { return *Host(base, address); }
inline void S32(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(Host(base, address), &value, 4);
}
inline void S8(uint8_t* base, uint32_t address, uint8_t value) { *Host(base, address) = value; }
inline void Prefetch(uint8_t* base, uint32_t address) { __builtin_prefetch(Host(base, address), 0, 3); }

// The indirect call of the generated code (REX_CALL_INDIRECT_FUNC, ds2_pch.h): the module's dispatch table after the
// image, then the dispatcher. The layout is checked once against the dispatcher (Mask() below).
constexpr uint32_t kImageBase = 0x82000000u, kImageSize = 0x16F0000u, kCodeBase = 0x82240000u, kCodeSize = 0x11F8264u,
                   kThunkReserve = 0x10000u;
inline PPCFunc* Lookup(uint8_t* base, uint32_t target) {
  if (target - kCodeBase < kCodeSize + kThunkReserve) {
    PPCFunc* f;
    std::memcpy(&f, base + uint64_t(kImageBase) + kImageSize + uint64_t(target - kCodeBase) * 2, sizeof(f));
    if (f) [[likely]]
      return f;
  }
  return nullptr;
}
inline void CallIndirect(PPCContext& ctx, uint8_t* base, uint32_t target) {
  PPCFunc* f = Lookup(base, target);
  if (!f) [[unlikely]] {
    ctx.last_indirect_target = target;
    f = rex::runtime::ResolveIndirectFunction(target);
  }
  f(ctx, base);
}
// A virtual call: method `slot` of the object at `self` (its vtable at +0), with r3 = self.
inline void CallMethod(PPCContext& ctx, uint8_t* base, uint32_t self, uint32_t slot_offset) {
  const uint32_t fn = L32(base, L32(base, self) + slot_offset);
  ctx.r3.u64 = self;
  CallIndirect(ctx, base, fn);
}

// The enabled bits, once: the table layout must match the dispatcher's for a known function, or every native stays
// off (a regenerated code with another layout).
int32_t Mask(uint8_t* base) {
  static const int32_t mask = [base] {
    const int32_t want = REXCVAR_GET(ds2_native_hot);
    if (!want) return 0;
    const uint32_t probe = 0x82FB4BC8u;  // sub_82FB4BC8, never hooked
    PPCFunc* table = Lookup(base, probe);
    PPCFunc* dispatcher = rex::runtime::ResolveIndirectFunction(probe);
    if (!table || table != dispatcher) {
      REXLOG_WARN("[native hot] the dispatch table layout differs from the dispatcher's: ds2_native_hot off");
      return 0;
    }
    REXLOG_INFO("[native hot] on: {}{}{}{}", (want & 1) ? "update lists " : "", (want & 2) ? "query pass " : "",
                (want & 4) ? "occlusion GetData " : "", (want & 8) ? "quadtree" : "");
    return want;
  }();
  return mask;
}

// ---- 16: the quadtree visit.
void QuadtreeVisit(PPCContext& ctx, uint8_t* base, uint32_t node, uint32_t visitor);

inline bool MasksMeet(uint8_t* base, uint32_t at, uint32_t m_hi, uint32_t m_lo) {
  return (L32(base, at) & m_hi) != 0 && (L32(base, at + 4) & m_lo) != 0;
}

void QuadtreeVisit(PPCContext& ctx, uint8_t* base, uint32_t node, uint32_t visitor) {
  // A node with no objects and its "has children" byte clear: nothing.
  bool any = L8(base, node + 196) != 0;
  if (!any) any = ((L32(base, node + 36) - L32(base, node + 32)) & 0xFFFFFFFCu) != 0;
  if (!any) return;
  ctx.r1.u32 -= 160;
  const uint32_t m_hi = L32(base, visitor + 4), m_lo = L32(base, visitor + 8);
  do {
    if (!MasksMeet(base, node + 184, m_hi, m_lo)) break;
    ctx.r4.u64 = node + 128;
    CallMethod(ctx, base, visitor, 20);  // the node's box
    if ((ctx.r3.u32 & 0xFF) == 0) break;
    uint32_t go = 1;
    const uint32_t saved16 = L32(base, visitor + 16);
    const uint32_t r3 = L32(base, node + 24);
    if (r3 != 0 && L8(base, visitor + 12) != 0) {
      ctx.r3.u64 = r3;
      sub_82FB2898(ctx, base);
      go = ctx.r3.u32;
      ctx.r3.u64 = L32(base, node + 24);
      sub_82FB28C8(ctx, base);
      S32(base, visitor + 16, ctx.r3.u32);
    }
    if ((go & 0xFF) != 0) {
      // The four children's lines, before the first child is visited.
      for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t child = L32(base, node + 48 + i * 4);
        if (child) {
          Prefetch(base, child);
          Prefetch(base, child + 64);
          Prefetch(base, child + 128);
          Prefetch(base, child + 192);
        }
      }
      for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t child = L32(base, node + 48 + i * 4);
        if (child) {
          ctx.r3.u64 = child;
          ctx.r4.u64 = visitor;
          sub_82FB1690(ctx, base);  // through the hook, as the original's bl
        }
      }
      if (((L32(base, node + 36) - L32(base, node + 32)) & 0xFFFFFFFCu) != 0 &&
          MasksMeet(base, node + 176, m_hi, m_lo)) {
        ctx.r4.u64 = node + 96;
        CallMethod(ctx, base, visitor, 20);  // the objects' box
        if ((ctx.r3.u32 & 0xFF) != 0) {
          const uint32_t count = ((L32(base, node + 36) - L32(base, node + 32)) >> 2) & 0x3FFFFFFFu;
          for (uint32_t i = 0; i < count; ++i) {
            const uint32_t list = L32(base, node + 32);
            if (i + 2 < count) {
              // Two records ahead: the record (its object pointer) now, the object's masks once it is known.
              Prefetch(base, L32(base, list + (i + 2) * 4));
              const uint32_t next = L32(base, L32(base, list + (i + 1) * 4));
              Prefetch(base, next + 12);
            }
            const uint32_t object = L32(base, L32(base, list + i * 4));
            if (MasksMeet(base, object + 12, m_hi, m_lo)) {
              ctx.r4.u64 = object;
              CallMethod(ctx, base, visitor, 16);  // visit the object
            }
          }
          CallMethod(ctx, base, visitor, 24);  // only when the objects' box passed (loc_82FB1874)
        }
      }
    }
    S32(base, visitor + 16, saved16);
    CallMethod(ctx, base, visitor, 24);
  } while (false);
  ctx.r1.u32 += 160;
}

}  // namespace

// ---- 9: the objects' update lists.
REX_HOOK_RAW(sub_825A4310) {
  if (!(Mask(base) & 1)) {
    __imp__sub_825A4310(ctx, base);
    return;
  }
  const uint32_t obj = ctx.r3.u32, arg = ctx.r4.u32;
  uint32_t index = ctx.r5.u32, count = ctx.r6.u32;
  ctx.r1.u32 -= 144;
  static std::atomic<int8_t> deep_latch_{0};
  const bool deep = rex::LatchedFlag(deep_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_native_hot_deep)); });
  if (count != 0) {
    uint32_t head = obj + (index << 3) + 4;
    do {
      S32(base, obj + 260, index);
      uint32_t node = L32(base, head + 4);
      while (node != head) {
        // The next node's object (vtable pointer at node - 16) while this one's method runs.
        const uint32_t ahead = L32(base, node + 4);
        Prefetch(base, ahead - 16);
        if (deep && ahead != head) {
          const uint32_t ahead2 = L32(base, ahead + 4);
          if (ahead2 != head) Prefetch(base, ahead2 - 16);
          if (const uint32_t p = L32(base, ahead + 16)) Prefetch(base, p + 568);  // (N+1's obj + 32) + 568
        }
        ctx.r4.u64 = arg;
        CallMethod(ctx, base, node - 16, 24);
        node = L32(base, node + 4);  // read again: the method may have unlinked it
      }
      ++index;
      head += 8;
    } while (--count != 0);
  }
  S32(base, obj + 260, 0xFFFFFFFFu);
  ctx.r1.u32 += 144;
}

// ds2_occlusion_census.
struct OcclusionCensus {
  std::atomic<uint64_t> passes{0}, held{0}, issued{0}, calls{0}, fence{0}, counters{0}, zero{0}, one{0}, more{0};
  std::atomic<int64_t> last{0};
} g_occlusion;
bool OcclusionCensusOn() {
  static std::atomic<int8_t> latch_{0};
  return rex::LatchedFlag(latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_occlusion_census)); });
}
void OcclusionReport() {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_occlusion.last.load(std::memory_order_relaxed);
  if (last == 0) {
    g_occlusion.last.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 10 || !g_occlusion.last.compare_exchange_strong(last, now)) return;
  auto take = [](std::atomic<uint64_t>& v) { return v.exchange(0, std::memory_order_relaxed); };
  REXLOG_WARN("[occlusion census] {} s: {} passes, {} queries in the arrays, {} issued; {} GetData: {} wait for the "
              "fence, {} for the counters, done: {} zero, {} one, {} more; {}", now - last, take(g_occlusion.passes),
              take(g_occlusion.held), take(g_occlusion.issued), take(g_occlusion.calls), take(g_occlusion.fence),
              take(g_occlusion.counters), take(g_occlusion.zero), take(g_occlusion.one), take(g_occlusion.more), ds2::occlusion::Report());
}

// ---- 8: the occlusion queries' pass.
REX_HOOK_RAW(sub_82FB4328) {
  if (!(Mask(base) & 2)) {
    __imp__sub_82FB4328(ctx, base);
    return;
  }
  const uint32_t self = ctx.r3.u32, queue = ctx.r4.u32;
  ctx.r1.u32 -= 128;
  uint32_t it = L32(base, self + 28);
  uint32_t prefetched = it;
  if (OcclusionCensusOn()) [[unlikely]] {
    const uint32_t end = L32(base, self + 32);
    g_occlusion.passes.fetch_add(1, std::memory_order_relaxed);
    g_occlusion.held.fetch_add((end - it) / 4, std::memory_order_relaxed);
    for (uint32_t i = it; i != end; i += 4)
      if (L32(base, L32(base, i) + 12) == 2) g_occlusion.issued.fetch_add(1, std::memory_order_relaxed);
    OcclusionReport();
  }
  while (it != L32(base, self + 32)) {
    // The states of the next four queries (their array is contiguous; an erase only moves it down).
    const uint32_t end = L32(base, self + 32);
    if (prefetched < it) prefetched = it;
    while (prefetched < it + 16 && prefetched < end) {
      Prefetch(base, L32(base, prefetched) + 12);
      prefetched += 4;
    }
    const uint32_t query = L32(base, it);
    ctx.r3.u64 = query;
    if (L32(base, query + 12) == 2) {  // sub_82FB4BC8: state == 2
      ctx.r4.u64 = queue;
      sub_82FB4B70(ctx, base);
      it += 4;
    } else {
      S32(base, query + 12, 0);  // sub_82FB4BB8
      S32(base, query + 16, 0);
      ctx.r3.u64 = self + 24;
      ctx.r4.u64 = it;
      ctx.r5.u64 = it + 4;
      sub_826AC788(ctx, base);
      it = ctx.r3.u32;
      prefetched = it;
      ctx.r3.u64 = self + 4;
      ctx.r4.u64 = 4;
      sub_826AC360(ctx, base);
      S32(base, ctx.r3.u32, query);
    }
  }
  ctx.r1.u32 += 128;
}

// ---- 7: Direct3D's GetData, occlusion queries.
void NativeGetData(PPCContext& ctx, uint8_t* base);

struct VerifyCounts {
  std::atomic<uint64_t> calls{0}, compared{0}, different{0};
  std::atomic<int64_t> last{0};
} g_verify;

REX_HOOK_RAW(sub_829E82D0) {
  const uint32_t query = ctx.r3.u32;
  if (!(Mask(base) & 4) || query < 0x10000u) {
    __imp__sub_829E82D0(ctx, base);
    return;
  }
  static std::atomic<int8_t> verify_latch_{0};
  const bool verify = rex::LatchedFlag(verify_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_native_hot_verify_getdata)); });
  if (!verify) {
    NativeGetData(ctx, base);
    return;
  }
  // The recompiled one first; its effects kept, the state before it put back, the native one run from it, the two
  // compared, then the recompiled one's effects restored. A KickOff may run twice (the fence equals the current one).
  const uint32_t out = ctx.r4.u32, size = ctx.r5.u32;
  const uint32_t words = size >= 16 ? 4 : 1;
  uint32_t out0[4] = {}, out_g[4] = {}, out_n[4] = {};
  for (uint32_t i = 0; i < words; ++i) out0[i] = L32(base, out + i * 4);
  const uint8_t flags0 = L8(base, query + 20);
  PPCContext saved = ctx;
  __imp__sub_829E82D0(ctx, base);
  const uint32_t r_g = ctx.r3.u32;
  for (uint32_t i = 0; i < words; ++i) out_g[i] = L32(base, out + i * 4);
  const uint8_t flags_g = L8(base, query + 20);
  PPCContext after = ctx;
  for (uint32_t i = 0; i < words; ++i) S32(base, out + i * 4, out0[i]);
  S8(base, query + 20, flags0);
  ctx = saved;
  NativeGetData(ctx, base);
  const uint32_t r_n = ctx.r3.u32;
  for (uint32_t i = 0; i < words; ++i) out_n[i] = L32(base, out + i * 4);
  const uint8_t flags_n = L8(base, query + 20);
  ctx = after;
  for (uint32_t i = 0; i < words; ++i) S32(base, out + i * 4, out_g[i]);
  S8(base, query + 20, flags_g);
  g_verify.calls.fetch_add(1, std::memory_order_relaxed);
  const bool type9 = (flags0 & 0x40) && L32(base, query + 4) == 9;
  if (type9) {
    g_verify.compared.fetch_add(1, std::memory_order_relaxed);
    if (r_g != r_n || flags_g != flags_n || std::memcmp(out_g, out_n, sizeof(out_g)) != 0) {
      if (g_verify.different.fetch_add(1, std::memory_order_relaxed) < 8)
        REXLOG_WARN("[native hot] GetData verify: different: result {} / {}, flags {:02X} / {:02X}, out {:08X} {:08X} "
                    "{:08X} {:08X} / {:08X} {:08X} {:08X} {:08X}", r_g, r_n, flags_g, flags_n, out_g[0], out_g[1],
                    out_g[2], out_g[3], out_n[0], out_n[1], out_n[2], out_n[3]);
    }
  }
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_verify.last.load(std::memory_order_relaxed);
  if (last == 0) g_verify.last.compare_exchange_strong(last, now);
  else if (now - last >= 10 && g_verify.last.compare_exchange_strong(last, now))
    REXLOG_INFO("[native hot] GetData verify: {} calls, {} occlusion queries compared, {} different",
                g_verify.calls.load(), g_verify.compared.load(), g_verify.different.load());
}

void NativeGetData(PPCContext& ctx, uint8_t* base) {
  const uint32_t query = ctx.r3.u32;
  Prefetch(base, query + 148);  // with the miss on +0 below: both in flight at once
  const uint8_t flags = L8(base, query + 20);
  if (!(flags & 0x40) || L32(base, query + 4) != 9) {
    __imp__sub_829E82D0(ctx, base);
    return;
  }
  const uint32_t out = ctx.r4.u32, size = ctx.r5.u32;
  const uint32_t device = L32(base, query);
  ctx.r1.u32 -= 240;
  int32_t result = 0;
  const uint32_t fence = L32(base, query + 24);
  bool pending = false;
  // ds2-nx (2026-12-02, ds2_occlusion_queries): Renut's answer; the game's counters are never written there.
  if (ds2::occlusion::Mode() != 0) {
    uint32_t samples = 0;
    const bool in = ds2::occlusion::Read(query, samples) == ds2::occlusion::Answer::kIn;
    if (OcclusionCensusOn()) [[unlikely]] {
      g_occlusion.calls.fetch_add(1, std::memory_order_relaxed);
      (!in ? g_occlusion.counters : samples == 0 ? g_occlusion.zero : samples <= 10 ? g_occlusion.one : g_occlusion.more)
          .fetch_add(1, std::memory_order_relaxed);
    }
    S32(base, out, in ? samples : 1);
    if (size >= 16) {
      S32(base, out + 4, 0);
      S32(base, out + 8, 0);
      S32(base, out + 12, in ? samples : 1);
    }
    if (in) S8(base, query + 20, uint8_t((flags & 0x7F) | 0x80));
    ctx.r1.u32 += 240;
    ctx.r3.u64 = in ? 0 : 1;
    return;
  }
  if (fence != 0) {
    const uint32_t current = L32(base, device + 11036);
    const uint32_t done = L32(base, L32(base, device + 11024));
    if (current - fence < current - done) {
      if (fence == current) {
        ctx.r3.u64 = device;
        sub_829D97E8(ctx, base);  // KickOff
      }
      pending = true;
    }
  }
  const bool waits_fence = pending;
  if (!pending) {
    S32(base, out, 0);
    if (size >= 16) {
      S32(base, out + 4, 0);
      S32(base, out + 8, 0);
      S32(base, out + 12, 0);
    }
    const uint32_t tiles = L32(base, query + 148);
    uint32_t r9 = 0, r10 = 0;
    uint32_t i = 0;
    do {  // at least once, as the original (a do-while on the tile count)
      const uint32_t w = L32(base, query + 28 + i * 4);
      const uint32_t e = ((((w >> 20) & 0xFFFu) + 512u) & 0x1000u) + (w & 0x1FFFFFFFu) + 0xC0000000u;
      if (i + 1 < tiles) {
        const uint32_t w2 = L32(base, query + 28 + (i + 1) * 4);
        const uint32_t e2 = ((((w2 >> 20) & 0xFFFu) + 512u) & 0x1000u) + (w2 & 0x1FFFFFFFu) + 0xC0000000u;
        Prefetch(base, e2);
      }
      r9 = L32(base, e + 20);
      r10 = L32(base, e + 16);
      S32(base, out, L32(base, out) - LE32(base, e + 48) - LE32(base, e + 52) + __builtin_bswap32(r9) +
                         __builtin_bswap32(r10));
      if (size >= 16) {
        const uint32_t o1 = L32(base, out + 4), o2 = L32(base, out + 8), o3 = L32(base, out + 12);
        S32(base, out + 4, o1 - LE32(base, e + 40) - LE32(base, e + 44) + LE32(base, e + 12) + LE32(base, e + 8));
        S32(base, out + 12, o3 - LE32(base, e + 32) - LE32(base, e + 36) + LE32(base, e + 4) + LE32(base, e + 0));
        S32(base, out + 8, o2 - LE32(base, e + 56) - LE32(base, e + 60) + LE32(base, e + 28) + LE32(base, e + 24));
      }
      ++i;
    } while (i < tiles);
    if (L8(base, device + 11069) & 2) {
      r10 = 0;
      r9 = 0;
      S32(base, out, 1);
    }
    if (r10 == 0xFFFFFEEDu && r9 == 0xFFFFFEEDu) {
      pending = true;  // not written yet (-275)
    } else {
      S8(base, query + 20, uint8_t((flags & 0x7F) | 0x80));
      result = 0;
    }
  }
  if (OcclusionCensusOn()) [[unlikely]] {
    g_occlusion.calls.fetch_add(1, std::memory_order_relaxed);
    const uint32_t value = pending ? 0 : L32(base, out);
    auto& kind = waits_fence ? g_occlusion.fence : pending ? g_occlusion.counters
                 : value == 0 ? g_occlusion.zero : value == 1 ? g_occlusion.one : g_occlusion.more;
    kind.fetch_add(1, std::memory_order_relaxed);
  }
  if (pending) {
    S32(base, out, 1);
    if (size >= 16) {
      S32(base, out + 8, 0);
      S32(base, out + 4, 0);
      S32(base, out + 12, 1);
    }
    result = 1;
  }
  ctx.r1.u32 += 240;
  ctx.r3.u64 = uint64_t(int64_t(result));
}

// ---- Direct3D's Issue of a query (ds2_occlusion_queries = 2). Hooked here and not beside its code: direct_calls.py takes
// no raw hook of src/renut_engine for one (2026-12-02: the first run never reached it).
REX_EXTERN(__imp__sub_829E8020);
REX_HOOK_RAW(sub_829E8020) {
  const uint32_t query = ctx.r3.u32, flags = ctx.r4.u32;
  __imp__sub_829E8020(ctx, base);
  ds2::occlusion::Issued(query, flags);
}

// ---- The particles' pixel count (2026-12-03, the user: no ash cloud when sitting at a bonfire, no fire from the enemies that
// spit it). The effects' renderer (sub_82F797B0, sub_82F78D30) counts each frame the samples its particles cover, with its own
// ring of four occlusion queries (sub_83347998: the count at self + 52), and over a share of the screen it draws them all into a
// smaller target (its flag + 152) until 30 frames in a row are under another. That path never ran before
// ds2_occlusion_queries answered the queries, and lost every particle under Renut: it is made with a layer of Renut's own
// (render/draw.cpp, BeginParticleLayerLocked), or never taken (ds2_particle_low_res = false: the count stays 0).
REXCVAR_DEFINE_BOOL(ds2_particle_low_res, false, "DS2/GPU",
                    "With ds2_occlusion_queries = 2: the game's own switch of its particles to a target of half the size on each axis "
                    "while they cover much of the screen (smoke and ash clouds, fire); false = always the full resolution")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REX_EXTERN(__imp__sub_83347998);
REX_HOOK_RAW(sub_83347998) {
  static const bool low_res = REXCVAR_GET(ds2_particle_low_res);
  const uint32_t self = ctx.r3.u32;
  __imp__sub_83347998(ctx, base);
  if (!low_res && ds2::occlusion::Mode() != 0) S32(base, self + 52, 0);
}

// The passes before and after the particles of the smaller target (r5 = 1 and 0): the scene laid out again in the 360's EDRAM: not
// recorded, Renut's layer instead (ds2_occlusion.cpp, when the game plays what it has recorded). Its surfaces are in the renderer's objects at self + 4 (the colour's) and + 8 (the depth's), the one whose size (its
// word + 36) is the object's (+ 36, + 40).
uint32_t LayerSurface(uint8_t* base, uint32_t object) {
  const uint32_t size = ((L32(base, object + 40) - 1) & 0x7FFF) << 3 | ((L32(base, object + 36) - 1) & 0x3FFF) << 18;
  for (uint32_t at = 4; at < 96; at += 4) {
    const uint32_t surface = L32(base, object + at);
    if (surface >= 0x40000000u && surface < 0x50000000u && (surface & 3) == 0 &&
        (L32(base, surface + 36) & 0xFFFFFFF8u) == size)
      return surface;
  }
  return 0;
}
REX_EXTERN(__imp__sub_82F793F0);
REX_HOOK_RAW(sub_82F793F0) {
  static const bool low_res = REXCVAR_GET(ds2_particle_low_res);
  if (!low_res || ds2::occlusion::Mode() == 0) {
    __imp__sub_82F793F0(ctx, base);
    return;
  }
  const uint32_t self = ctx.r3.u32;
  static uint32_t objects[2] = {}, surfaces[2] = {};  // the game's thread
  for (uint32_t i = 0; i < 2; ++i)
    if (const uint32_t object = L32(base, self + 4 + i * 4); object != objects[i] || !surfaces[i]) {
      objects[i] = object;
      surfaces[i] = LayerSurface(base, object);
    }
  if (surfaces[0] && surfaces[1]) ds2::occlusion::SetParticleLayer(surfaces[0], surfaces[1]);
}

// ---- 16: the quadtree visit.
REX_HOOK_RAW(sub_82FB1690) {
  if (!(Mask(base) & 8)) {
    __imp__sub_82FB1690(ctx, base);
    return;
  }
  QuadtreeVisit(ctx, base, ctx.r3.u32, ctx.r4.u32);
}

// ---- 18: Havok's transform to matrix (sub_831A1370), the CPU study of 2026-11-24's lead 18.
//
// sub_831A1370(xform, out): the hkQsTransform at xform (+0 translation, +16 rotation quaternion, +32 scale) as a 4x4
// matrix at out (rows: the rotation's rows scaled, w 0; the translation, w 1). 2.5 % of the main thread's own time
// for 51 instructions plus its three callees (sub_8319B408 the quaternion's 3x3 rotation, sub_8319F238 a 3x3 product,
// sub_8319CC88 the rows' w and the translation), every intermediate through the guest stack (a byte reverse each
// way) and the vector registers of the context. Native: the same single-precision operations in the same order (no
// fused multiply-add: this file is built with -ffp-contract=off as the generated code), in NEON registers, with the
// flush mode the VMX code runs in; the stack scratch the original writes below its frame is left out (dead after it).
// ds2_native_havok_xform: 0 = the recompiled code, 1 = native, 2 = verify (both, the 64 bytes compared, a line
// every 10 s; the recompiled one's result stands).
REXCVAR_DEFINE_INT32(ds2_native_havok_xform, 0, "DS2/CPU",
                     "Havok's transform to 4x4 matrix (sub_831A1370) in native NEON code: 0 = recompiled, 1 = native, "
                     "2 = verify against the recompiled code")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_831A1370);

#if defined(__aarch64__)
#include <arm_neon.h>
namespace {
// A guest vector (lvx128: the address's low four bits ignored) with lane i = the PowerPC's element i.
inline float32x4_t LoadGuestV(uint8_t* base, uint32_t ea) {
  const uint8x16_t raw = vld1q_u8(Host(base, ea & ~0xFu));
  return vreinterpretq_f32_u8(vrev32q_u8(raw));
}
inline void StoreGuestV(uint8_t* base, uint32_t ea, float32x4_t v) {
  vst1q_u8(Host(base, ea & ~0xFu), vrev32q_u8(vreinterpretq_u8_f32(v)));
}

// t, q, sc: the translation, the rotation quaternion and the scale, lane i = the PowerPC's element i.
void NativeXformRegs(float32x4_t t, float32x4_t q, float32x4_t sc, float32x4_t rows[4]);
void NativeXform(uint8_t* base, uint32_t xform, float32x4_t rows[4]) {
  NativeXformRegs(LoadGuestV(base, xform), LoadGuestV(base, xform + 16), LoadGuestV(base, xform + 32), rows);
}
void NativeXformRegs(float32x4_t t, float32x4_t q, float32x4_t sc, float32x4_t rows[4]) {
  // sub_8319B408: the rotation's rows from the quaternion (x, y, z, w).
  const float32x4_t q2 = vaddq_f32(q, q);
  const float32x4_t v6 = vmulq_laneq_f32(q2, q, 0), v5 = vmulq_laneq_f32(q2, q, 1), v4 = vmulq_laneq_f32(q2, q, 2),
                    v3 = vmulq_laneq_f32(q2, q, 3);
  const float a2 = vgetq_lane_f32(v6, 0), a1 = vgetq_lane_f32(v5, 1), a31 = vgetq_lane_f32(v4, 2);
  const float a30 = vgetq_lane_f32(v3, 2), a29 = vgetq_lane_f32(v6, 1), a27 = vgetq_lane_f32(v3, 1);
  const float a25 = vgetq_lane_f32(v6, 2), a23 = vgetq_lane_f32(v3, 0), a22 = vgetq_lane_f32(v5, 2);
  // As vectors (splats), so the arithmetic is the VMX code's lane for lane.
  const float32x4_t s28 = vaddq_f32(vdupq_n_f32(a2), vdupq_n_f32(a1)), s26 = vaddq_f32(vdupq_n_f32(a1), vdupq_n_f32(a31)),
                    s24 = vaddq_f32(vdupq_n_f32(a2), vdupq_n_f32(a31)), s21 = vaddq_f32(vdupq_n_f32(a29), vdupq_n_f32(a30)),
                    s20 = vsubq_f32(vdupq_n_f32(a29), vdupq_n_f32(a30)), s19 = vsubq_f32(vdupq_n_f32(a25), vdupq_n_f32(a27)),
                    s18 = vaddq_f32(vdupq_n_f32(a25), vdupq_n_f32(a27)), s17 = vaddq_f32(vdupq_n_f32(a22), vdupq_n_f32(a23)),
                    s16 = vsubq_f32(vdupq_n_f32(a22), vdupq_n_f32(a23));
  const float32x4_t ones = vdupq_n_f32(1.0f);
  const float32x4_t s15 = vsubq_f32(ones, s28), s14 = vsubq_f32(ones, s26), s63 = vsubq_f32(ones, s24);
  const float32x4_t zero = vreinterpretq_f32_u32(vdupq_n_u32(0));
  float32x4_t m0 = zero, m1 = zero, m2 = zero;
  m0 = vcopyq_laneq_f32(m0, 0, s14, 0); m0 = vcopyq_laneq_f32(m0, 1, s21, 0); m0 = vcopyq_laneq_f32(m0, 2, s19, 0);
  m1 = vcopyq_laneq_f32(m1, 0, s20, 0); m1 = vcopyq_laneq_f32(m1, 1, s63, 0); m1 = vcopyq_laneq_f32(m1, 2, s17, 0);
  m2 = vcopyq_laneq_f32(m2, 0, s18, 0); m2 = vcopyq_laneq_f32(m2, 1, s16, 0); m2 = vcopyq_laneq_f32(m2, 2, s15, 0);
  // sub_831A1370: the scale's rows (1,0,0,0), (0,1,0,0), (0,0,1,0) times the scale, element by element.
  const float32x4_t e0 = vcopyq_laneq_f32(zero, 0, ones, 0), e1 = vcopyq_laneq_f32(zero, 1, ones, 0),
                    e2 = vcopyq_laneq_f32(zero, 2, ones, 0);
  const float32x4_t srow[3] = {vmulq_f32(e0, sc), vmulq_f32(e1, sc), vmulq_f32(e2, sc)};
  // sub_8319F238: row i = m2 * S_i.z + (m1 * S_i.y + m0 * S_i.x).
  for (int i = 0; i < 3; ++i) {
    const float32x4_t t0 = vmulq_laneq_f32(m0, srow[i], 0);
    const float32x4_t t1 = vaddq_f32(vmulq_laneq_f32(m1, srow[i], 1), t0);
    rows[i] = vaddq_f32(vmulq_laneq_f32(m2, srow[i], 2), t1);
    rows[i] = vcopyq_laneq_f32(rows[i], 3, zero, 0);  // sub_8319CC88: w = 0
  }
  rows[3] = vcopyq_laneq_f32(t, 3, ones, 0);  // the translation, w = 1
}

struct XformVerify {
  std::atomic<uint64_t> calls{0}, different{0};
  std::atomic<int64_t> last{0};
} g_xform_verify;
}  // namespace
#endif

REX_HOOK_RAW(sub_831A1370) {
#if defined(__aarch64__)
  static std::atomic<int64_t> mode_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t mode = int32_t(rex::LatchedInt(mode_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_native_havok_xform)); }));
  if (mode == 0) {
    __imp__sub_831A1370(ctx, base);
    return;
  }
  const uint32_t xform = ctx.r3.u32, out = ctx.r4.u32;
  ctx.fpscr.enableFlushMode();  // the VMX code's mode, as the original leaves it
  float32x4_t rows[4];
  NativeXform(base, xform, rows);
  if (mode == 1) {
    for (int i = 0; i < 4; ++i) StoreGuestV(base, out + 16 * i, rows[i]);
    return;
  }
  __imp__sub_831A1370(ctx, base);
  uint8_t mine[64], theirs[64];
  for (int i = 0; i < 4; ++i) {
    vst1q_u8(mine + 16 * i, vrev32q_u8(vreinterpretq_u8_f32(rows[i])));
    std::memcpy(theirs + 16 * i, Host(base, (out & ~0xFu) + 16 * i), 16);
  }
  g_xform_verify.calls.fetch_add(1, std::memory_order_relaxed);
  if (std::memcmp(mine, theirs, 64) != 0 && g_xform_verify.different.fetch_add(1, std::memory_order_relaxed) < 8) {
    uint32_t a[16], b[16];
    std::memcpy(a, mine, 64);
    std::memcpy(b, theirs, 64);
    REXLOG_WARN("[native havok] transform verify: different at {:08X}: native {:08X} {:08X} {:08X} | {:08X} {:08X} "
                "{:08X} | {:08X} {:08X} {:08X} | {:08X} {:08X} {:08X}; recompiled {:08X} {:08X} {:08X} | {:08X} {:08X} "
                "{:08X} | {:08X} {:08X} {:08X} | {:08X} {:08X} {:08X}",
                xform, __builtin_bswap32(a[0]), __builtin_bswap32(a[1]), __builtin_bswap32(a[2]), __builtin_bswap32(a[4]),
                __builtin_bswap32(a[5]), __builtin_bswap32(a[6]), __builtin_bswap32(a[8]), __builtin_bswap32(a[9]),
                __builtin_bswap32(a[10]), __builtin_bswap32(a[12]), __builtin_bswap32(a[13]), __builtin_bswap32(a[14]),
                __builtin_bswap32(b[0]), __builtin_bswap32(b[1]), __builtin_bswap32(b[2]), __builtin_bswap32(b[4]),
                __builtin_bswap32(b[5]), __builtin_bswap32(b[6]), __builtin_bswap32(b[8]), __builtin_bswap32(b[9]),
                __builtin_bswap32(b[10]), __builtin_bswap32(b[12]), __builtin_bswap32(b[13]), __builtin_bswap32(b[14]));
  }
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_xform_verify.last.load(std::memory_order_relaxed);
  if (last == 0) g_xform_verify.last.compare_exchange_strong(last, now);
  else if (now - last >= 10 && g_xform_verify.last.compare_exchange_strong(last, now))
    REXLOG_INFO("[native havok] transform verify: {} calls, {} different", g_xform_verify.calls.load(),
                g_xform_verify.different.load());
#else
  __imp__sub_831A1370(ctx, base);
#endif
}

// ---- 20: the skeletons' bone matrices (sub_82F9C000), the CPU study of 2026-11-24's lead 20.
//
// sub_82F9C000(self, r4, pose): for each of self's skeletons (self + 52, self + 56 of them): the reference transform
// (sub_831A10A8 of self + 64, three vectors on the stack), the pose made current (sub_82F0AF90), then for each bone with
// a pose index (int16 at (skeleton + 4)->44): the bone's transform composed with the reference (the quaternion
// product, the rotated translation, the scale, the quaternion normalised with a Newton step) and turned into its 4x4
// matrix (sub_831A1370) in the skeleton's matrices (+8, 64 bytes a bone); then sub_832AF310(skeleton); last, the
// attachments' second loop (self + 28 / + 32: sub_82F9B3F8, sub_82CFA960) as it was. The single hottest function of the
// main thread's own time (2.6 %, the forest still run). Native: the bone's composition with the same simde operations,
// in the same order, as the generated code (so its dot products, its 1 / sqrt and its rounding are the same), the
// vectors kept in registers instead of the guest stack, and the matrix made by the transform native above without
// its round trip through memory. The calls to the guest helpers are the original's, with the same registers (the second
// loop reads r10 back after sub_82F9B3F8, as the PowerPC code does).
// ds2_native_havok_pose: 0 = the recompiled code, 1 = native, 2 = verify (the recompiled function first, every
// skeleton's matrices kept, put back, then the native one from the same state, the matrices compared; a line every 10 s).
REXCVAR_DEFINE_INT32(ds2_native_havok_pose, 0, "DS2/CPU",
                     "The skeletons' bone matrices (sub_82F9C000) in native code: 0 = recompiled, 1 = native, 2 = verify "
                     "against the recompiled code")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82F9C000);
REX_EXTERN(__imp__sub_831A10A8);
REX_EXTERN(__imp__sub_82F0AF90);
REX_EXTERN(__imp__sub_832AF310);
REX_EXTERN(__imp__sub_82F9B3F8);
REX_EXTERN(__imp__sub_82CFA960);

#if defined(__aarch64__)
namespace {
// A guest vector in the generated code's layout (the 16 bytes reversed: lane 0 = the PowerPC's element 3).
inline simde__m128i LoadGuestS(uint8_t* base, uint32_t ea) {
  const uint8x16_t r = vrev64q_u8(vld1q_u8(Host(base, ea & ~0xFu)));
  return simde__m128i_from_neon_u8(vextq_u8(r, r, 8));
}
// That layout to the PowerPC's element order (lane i = element i).
inline float32x4_t ToElements(simde__m128 v) {
  const float32x4_t r = vrev64q_f32(simde__m128_to_neon_f32(v));
  return vextq_f32(r, r, 2);
}
inline uint16_t L16(uint8_t* base, uint32_t address) {
  uint16_t v;
  std::memcpy(&v, Host(base, address), 2);
  return __builtin_bswap16(v);
}

void NativePose(PPCContext& ctx, uint8_t* base) {
  const uint32_t self = ctx.r3.u32, pose = ctx.r5.u32;
  const uint32_t caller_sp = ctx.r1.u32;
  ctx.r1.u32 = caller_sp - 304;
  S32(base, ctx.r1.u32, caller_sp);  // the back chain (stwu)
  const uint32_t sp = ctx.r1.u32;
  int32_t skeletons = int32_t(L32(base, self + 56));
  if (skeletons > 0) {
    // The constants the PowerPC code loads at every bone (the image's read-only data).
    const simde__m128i c63 = LoadGuestS(base, 0x820EA170u), c62 = LoadGuestS(base, 0x82001730u),
                       c11 = LoadGuestS(base, 0x820EA510u);
    const simde__m128i sign = simde_mm_set1_epi32(int(0x80000000));
    uint32_t r25 = 0;
    do {
      const uint32_t entry = L32(base, self + 52) + r25;
      const uint32_t skeleton = L32(base, entry), r24 = L32(base, entry + 4);
      ctx.r4.u64 = self + 64;
      ctx.r3.u64 = sp + 128;
      __imp__sub_831A10A8(ctx, base);
      ctx.r4.s64 = -1;
      ctx.r3.u64 = pose;
      __imp__sub_82F0AF90(ctx, base);
      int32_t bones = int32_t(L32(base, skeleton + 12));
      const uint32_t r29 = L32(base, pose + 20);
      if (bones > 0) {
        const simde__m128 ref_t = simde_mm_castsi128_ps(LoadGuestS(base, sp + 128));
        const simde__m128i ref_q = LoadGuestS(base, sp + 144);
        const simde__m128 ref_s = simde_mm_castsi128_ps(LoadGuestS(base, sp + 160));
        const uint32_t indices = L32(base, r24 + 44), matrices = L32(base, skeleton + 8);
        for (uint32_t j = 0; bones > 0; --bones, ++j) {
          const int32_t idx = int16_t(L16(base, indices + 2 * j));
          if (idx < 0) continue;
          const uint32_t r11 = uint32_t(idx) * 48u + r29;
          // The generated code's operations, in its order (docs: lead 20).
          simde__m128i v63i = c63;
          const simde__m128i v0i = ref_q;
          simde__m128i v12i = simde_mm_xor_si128(c11, v63i);
          const simde__m128i v13i = simde_mm_shuffle_epi32(v0i, 0x0);
          v63i = simde_mm_shuffle_epi32(v0i, 0x78);
          const simde__m128i v61i = simde_mm_shuffle_epi32(v0i, 0x9C);
          ctx.fpscr.enableFlushMode();
          simde__m128 v9 = simde_mm_add_ps(simde_mm_mul_ps(simde_mm_castsi128_ps(v13i), simde_mm_castsi128_ps(v13i)),
                                           simde_mm_castsi128_ps(v12i));
          const simde__m128i v60i = LoadGuestS(base, r11);
          simde__m128 v10 = simde_mm_dp_ps(simde_mm_castsi128_ps(v0i), simde_mm_castsi128_ps(v60i), 0xEF);
          const simde__m128i v59i = simde_mm_shuffle_epi32(v60i, 0x9C);
          v12i = LoadGuestS(base, r11 + 16);
          const simde__m128i v57i = simde_mm_shuffle_epi32(v60i, 0x78);
          const simde__m128 scale = simde_mm_mul_ps(ref_s, simde_mm_castsi128_ps(c62));
          const simde__m128i v55i = simde_mm_shuffle_epi32(v12i, 0x9C);
          const simde__m128 v58 = simde_mm_dp_ps(simde_mm_castsi128_ps(v0i), simde_mm_castsi128_ps(v12i), 0xEF);
          const simde__m128i v56i = simde_mm_shuffle_epi32(v12i, 0x78);
          const simde__m128 v59 = simde_mm_mul_ps(simde_mm_castsi128_ps(v63i), simde_mm_castsi128_ps(v59i));
          const simde__m128 v57 = simde_mm_mul_ps(simde_mm_castsi128_ps(v61i), simde_mm_castsi128_ps(v57i));
          simde__m128 v8 = simde_mm_mul_ps(simde_mm_castsi128_ps(v60i), v9);
          simde__m128 v63 = simde_mm_mul_ps(simde_mm_castsi128_ps(v63i), simde_mm_castsi128_ps(v55i));
          const simde__m128 v61 = simde_mm_mul_ps(simde_mm_castsi128_ps(v61i), simde_mm_castsi128_ps(v56i));
          v9 = simde_mm_sub_ps(v57, v59);
          v8 = simde_mm_add_ps(simde_mm_mul_ps(simde_mm_castsi128_ps(v0i), v10), v8);
          const simde__m128i v10i = simde_mm_shuffle_epi32(v12i, 0x0);
          simde__m128 v62 = simde_mm_mul_ps(simde_mm_castsi128_ps(v13i), simde_mm_castsi128_ps(v10i));
          v8 = simde_mm_add_ps(simde_mm_mul_ps(v9, simde_mm_castsi128_ps(v13i)), v8);
          v9 = simde_mm_sub_ps(v61, v63);
          v63 = simde_mm_sub_ps(v62, v58);
          v62 = simde_mm_add_ps(v8, v8);
          simde__m128 v13 = simde_mm_add_ps(simde_mm_mul_ps(simde_mm_castsi128_ps(v12i), simde_mm_castsi128_ps(v13i)), v9);
          v62 = simde_mm_add_ps(ref_t, v62);  // the translation
          simde__m128 v0 = simde_mm_add_ps(simde_mm_mul_ps(simde_mm_castsi128_ps(v0i), simde_mm_castsi128_ps(v10i)), v13);
          v0 = simde_mm_blend_ps(v0, simde_mm_permute_ps(v63, 228), 1);
          v63 = simde_mm_dp_ps(v0, v0, 0xFF);
          v13 = simde_mm_div_ps(simde_mm_set1_ps(1), simde_mm_sqrt_ps(v63));
          v10 = simde_mm_mul_ps(v63, simde_mm_castsi128_ps(c11));
          const simde__m128 v12 = simde_mm_mul_ps(v13, v13);
          const simde__m128 v11 = simde_mm_xor_ps(
              simde_mm_sub_ps(simde_mm_mul_ps(v10, v12), simde_mm_castsi128_ps(c11)), simde_mm_castsi128_ps(sign));
          v13 = simde_mm_add_ps(simde_mm_mul_ps(v13, v11), v13);
          v63 = simde_mm_mul_ps(v0, v13);  // the rotation, normalised
          // sub_831A1370 on (v62, v63, scale) into the bone's matrix.
          float32x4_t rows[4];
          NativeXformRegs(ToElements(v62), ToElements(v63), ToElements(scale), rows);
          const uint32_t out = matrices + 64 * j;
          for (int k = 0; k < 4; ++k) StoreGuestV(base, out + 16 * k, rows[k]);
        }
      }
      ctx.r3.u64 = skeleton;
      __imp__sub_832AF310(ctx, base);
      r25 += 8;
    } while (--skeletons != 0);
  }
  // The attachments, as the PowerPC code (loc_82F9C1B8).
  int32_t attachments = int32_t(L32(base, self + 32));
  if (attachments > 0) {
    uint32_t r29 = 0, r28 = 0;
    do {
      const uint32_t list = L32(base, self + 28);
      const uint32_t r31 = r28 + list;
      ctx.r10.u64 = L32(base, r28 + list);
      if (ctx.r10.u32 != 0) {
        ctx.r3.u64 = self;
        ctx.r5.s64 = int8_t(L8(base, r31 + 5));
        ctx.r4.s64 = int8_t(L8(base, r31 + 4));
        __imp__sub_82F9B3F8(ctx, base);
        const uint32_t r30 = ctx.r3.u32;
        const uint32_t r11 = L32(base, L32(base, self + 20) + 32) + r29 + ctx.r3.u32;
        ctx.r4.s64 = int8_t(L8(base, r11 + 4));
        if (ctx.r4.s32 != -1 && ctx.r4.u32 != L32(base, ctx.r10.u32 + 12)) {
          ctx.r3.u64 = ctx.r10.u64;
          __imp__sub_82CFA960(ctx, base);
        }
        S8(base, r31 + 4, uint8_t(r30));
      }
      r28 += 8;
      r29 += 12;
    } while (--attachments != 0);
  }
  ctx.r1.u32 = caller_sp;
}

struct PoseVerify {
  std::atomic<uint64_t> calls{0}, bones{0}, different{0};
  std::atomic<int64_t> last{0};
} g_pose_verify;
}  // namespace
#endif

REX_HOOK_RAW(sub_82F9C000) {
#if defined(__aarch64__)
  static std::atomic<int64_t> mode_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t mode = int32_t(rex::LatchedInt(mode_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_native_havok_pose)); }));
  if (mode == 1) {
    NativePose(ctx, base);
    return;
  }
  if (mode == 2) {
    // The skeletons' matrices: kept after the recompiled function, put back as they were, made again natively.
    const uint32_t self = ctx.r3.u32;
    struct Region {
      uint32_t at, size;
    };
    thread_local std::vector<Region> regions;
    thread_local std::vector<uint8_t> before, theirs;
    regions.clear();
    before.clear();
    const int32_t n = int32_t(L32(base, self + 56));
    for (int32_t i = 0; i < n; ++i) {
      const uint32_t skeleton = L32(base, L32(base, self + 52) + 8u * uint32_t(i));
      const int32_t bones = int32_t(L32(base, skeleton + 12));
      if (bones <= 0) continue;
      const Region r{L32(base, skeleton + 8), uint32_t(bones) * 64u};
      regions.push_back(r);
      before.insert(before.end(), Host(base, r.at), Host(base, r.at) + r.size);
    }
    const PPCContext saved = ctx;
    __imp__sub_82F9C000(ctx, base);
    const PPCContext after = ctx;
    theirs.clear();
    size_t o = 0;
    for (const Region& r : regions) {
      theirs.insert(theirs.end(), Host(base, r.at), Host(base, r.at) + r.size);
      std::memcpy(Host(base, r.at), before.data() + o, r.size);
      o += r.size;
    }
    ctx = saved;
    NativePose(ctx, base);
    o = 0;
    uint64_t bones = 0;
    for (const Region& r : regions) {
      bones += r.size / 64;
      if (std::memcmp(Host(base, r.at), theirs.data() + o, r.size) != 0) {
        for (uint32_t b = 0; b < r.size; b += 64) {
          if (std::memcmp(Host(base, r.at + b), theirs.data() + o + b, 64) == 0) continue;
          if (g_pose_verify.different.fetch_add(1, std::memory_order_relaxed) < 8) {
            uint32_t a[16], t[16];
            std::memcpy(a, Host(base, r.at + b), 64);
            std::memcpy(t, theirs.data() + o + b, 64);
            REXLOG_WARN("[native havok] pose verify: bone matrix at {:08X} differs: native {:08X} {:08X} {:08X} {:08X} "
                        "| {:08X} {:08X} {:08X} | recompiled {:08X} {:08X} {:08X} {:08X} | {:08X} {:08X} {:08X}",
                        r.at + b, __builtin_bswap32(a[0]), __builtin_bswap32(a[1]), __builtin_bswap32(a[2]),
                        __builtin_bswap32(a[4]), __builtin_bswap32(a[12]), __builtin_bswap32(a[13]),
                        __builtin_bswap32(a[14]), __builtin_bswap32(t[0]), __builtin_bswap32(t[1]),
                        __builtin_bswap32(t[2]), __builtin_bswap32(t[4]), __builtin_bswap32(t[12]),
                        __builtin_bswap32(t[13]), __builtin_bswap32(t[14]));
          }
        }
        // The recompiled function's matrices stand.
        std::memcpy(Host(base, r.at), theirs.data() + o, r.size);
      }
      o += r.size;
    }
    ctx = after;
    g_pose_verify.calls.fetch_add(1, std::memory_order_relaxed);
    g_pose_verify.bones.fetch_add(bones, std::memory_order_relaxed);
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = g_pose_verify.last.load(std::memory_order_relaxed);
    if (last == 0) g_pose_verify.last.compare_exchange_strong(last, now);
    else if (now - last >= 10 && g_pose_verify.last.compare_exchange_strong(last, now))
      REXLOG_INFO("[native havok] pose verify: {} calls, {} bone matrices compared, {} different",
                  g_pose_verify.calls.load(), g_pose_verify.bones.load(), g_pose_verify.different.load());
    return;
  }
#endif
  __imp__sub_82F9C000(ctx, base);
}

// ---- 21 (first kernel): a model's bone matrices from its pose (sub_82EF9010), the CPU study of 2026-11-24's lead 21.
//
// sub_82EF9010(self): when self + 152 is set and self + 120 bones exist: the model's 4x4 world matrix (self + 32,
// four rows) transposed into twelve splats, the pose made current (sub_82F0AF90 of self + 112, -1), then for each bone
// its hkQsTransform (L32(self + 132), 48 bytes a bone: translation, rotation quaternion, scale) turned into a 3x4
// matrix (the quaternion's rotation scaled, the translation in the w lanes) and multiplied by the world matrix into
// L32(self + 140) (48 bytes a bone); then sub_82EF89E0(self) and self + 152 cleared. 1.3 % of the main thread's own
// time (forest still run f2-1124). The generated loop loads its fourteen constants from the image's read-only data at
// every bone, byte-reverses them, rebuilds the vperm indices from them, makes each two-source vperm's table pair
// through the stack, round-trips one constant through the guest stack (80(r1)), and stores each bone's 3x4 twice (the
// first, an intermediate, overwritten before anything reads it). Native: the same simde operations in the same order
// (no fused multiply-add, the VMX flush mode), the constants and the table indices made once, the vectors kept in
// registers, the dead stores and the stack scratch left out.
// ds2_native_bone_matrices: 0 = the recompiled code, 1 = native, 2 = verify (the recompiled function first, the
// matrices kept, the output and self + 152 put back, then the native one from the same state; a line every 10 s).
REXCVAR_DEFINE_INT32(ds2_native_bone_matrices, 0, "DS2/CPU",
                     "A model's bone matrices from its pose (sub_82EF9010) in native code: 0 = recompiled, 1 = native, "
                     "2 = verify against the recompiled code")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82EF9010);
REX_EXTERN(__imp__sub_82EF89E0);

#if defined(__aarch64__)
namespace {
// A guest vector stored from the generated code's layout (the inverse of LoadGuestS: the 16 bytes reversed).
inline void StoreGuestS(uint8_t* base, uint32_t ea, simde__m128i v) {
  const uint8x16_t r = vrev64q_u8(simde__m128i_to_neon_u8(v));
  vst1q_u8(Host(base, ea & ~0xFu), vextq_u8(r, r, 8));
}

// The loop's constants (the image's read-only data, the generated code's layout) and vperm table indices, made once.
struct BoneConsts {
  simde__m128i ec90, ea80, ea70, ebc0;                       // and-mask, (1,1,1,0), (0,0,0,1), the w select
  uint8x16_t p_eec0, p_ef80, p_ef30;                         // one-source vperms (a == b): index (c & 15) ^ 15
  uint8x16_t p_f0e0, p_f140, p_f220, p_f200, p_f0c0, p_f210, p_f280;  // two-source: (c & 31) ^ 15
};
inline uint8x16_t Index1(uint8_t* base, uint32_t at) {
  return veorq_u8(vandq_u8(simde__m128i_to_neon_u8(LoadGuestS(base, at)), vdupq_n_u8(0x0F)), vdupq_n_u8(0x0F));
}
inline uint8x16_t Index2(uint8_t* base, uint32_t at) {
  return veorq_u8(vandq_u8(simde__m128i_to_neon_u8(LoadGuestS(base, at)), vdupq_n_u8(0x1F)), vdupq_n_u8(0x0F));
}
const BoneConsts& GetBoneConsts(uint8_t* base) {
  static const BoneConsts c = [base] {
    BoneConsts k;
    k.ec90 = LoadGuestS(base, 0x8202EC90u);
    k.ea80 = LoadGuestS(base, 0x8202EA80u);
    k.ea70 = LoadGuestS(base, 0x8202EA70u);
    k.ebc0 = LoadGuestS(base, 0x8202EBC0u);
    k.p_eec0 = Index1(base, 0x8202EEC0u);
    k.p_ef80 = Index1(base, 0x8202EF80u);
    k.p_ef30 = Index1(base, 0x8202EF30u);
    k.p_f0e0 = Index2(base, 0x8202F0E0u);
    k.p_f140 = Index2(base, 0x8202F140u);
    k.p_f220 = Index2(base, 0x8202F220u);
    k.p_f200 = Index2(base, 0x8202F200u);
    k.p_f0c0 = Index2(base, 0x8202F0C0u);
    k.p_f210 = Index2(base, 0x8202F210u);
    k.p_f280 = Index2(base, 0x8202F280u);
    return k;
  }();
  return c;
}
inline simde__m128i Perm1(simde__m128i a, uint8x16_t index) {
  return simde__m128i_from_neon_u8(vqtbl1q_u8(simde__m128i_to_neon_u8(a), index));
}
inline simde__m128i Perm2(simde__m128i a, simde__m128i b, uint8x16_t index) {
  const uint8x16x2_t t = {{simde__m128i_to_neon_u8(a), simde__m128i_to_neon_u8(b)}};
  return simde__m128i_from_neon_u8(vqtbl2q_u8(t, index));
}
// vsel d = (a & ~m) | (b & m).
inline simde__m128i Sel(simde__m128i a, simde__m128i b, simde__m128i m) {
  return simde__m128i_from_neon_u8(
      vbslq_u8(simde__m128i_to_neon_u8(m), simde__m128i_to_neon_u8(b), simde__m128i_to_neon_u8(a)));
}
inline simde__m128 F(simde__m128i v) { return simde_mm_castsi128_ps(v); }
inline simde__m128i I(simde__m128 v) { return simde_mm_castps_si128(v); }

void NativeBoneMatrices(PPCContext& ctx, uint8_t* base) {
  const uint32_t self = ctx.r3.u32;
  if (L8(base, self + 152) == 0) return;
  const uint32_t count = L32(base, self + 120);
  if (count == 0) return;
  const uint32_t caller_sp = ctx.r1.u32;
  ctx.r1.u32 = caller_sp - 272;
  S32(base, ctx.r1.u32, caller_sp);  // the back chain (stwu)
  // The world matrix transposed (vmrghw / vmrglw as the generated code's unpacks), before the call as the original.
  simde__m128i v63 = LoadGuestS(base, self + 32), v62 = LoadGuestS(base, self + 48);
  const simde__m128i v61 = LoadGuestS(base, self + 64), v60 = LoadGuestS(base, self + 80);
  const simde__m128i v59 = simde_mm_unpackhi_epi32(v61, v63);
  v63 = simde_mm_unpacklo_epi32(v61, v63);
  const simde__m128i v58 = simde_mm_unpackhi_epi32(v60, v62);
  v62 = simde_mm_unpacklo_epi32(v60, v62);
  const simde__m128i v127 = simde_mm_unpackhi_epi32(v58, v59);
  const simde__m128i v126 = simde_mm_unpacklo_epi32(v58, v59);
  const simde__m128i v125 = simde_mm_unpackhi_epi32(v62, v63);
  ctx.r3.u64 = self + 112;
  ctx.r4.s64 = -1;
  __imp__sub_82F0AF90(ctx, base);
  const uint32_t out0 = L32(base, self + 140);
  uint32_t in = L32(base, self + 132);
  const BoneConsts& k = GetBoneConsts(base);
  const simde__m128 s59 = F(simde_mm_shuffle_epi32(v127, 0xFF)), s31 = F(simde_mm_shuffle_epi32(v127, 0xAA)),
                    s30 = F(simde_mm_shuffle_epi32(v127, 0x55)), s29 = F(simde_mm_shuffle_epi32(v127, 0x00));
  const simde__m128 s58 = F(simde_mm_shuffle_epi32(v126, 0xFF)), s28 = F(simde_mm_shuffle_epi32(v126, 0xAA)),
                    s27 = F(simde_mm_shuffle_epi32(v126, 0x55)), s26 = F(simde_mm_shuffle_epi32(v126, 0x00));
  const simde__m128 s57 = F(simde_mm_shuffle_epi32(v125, 0xFF)), s25 = F(simde_mm_shuffle_epi32(v125, 0xAA)),
                    s24 = F(simde_mm_shuffle_epi32(v125, 0x55)), s23 = F(simde_mm_shuffle_epi32(v125, 0x00));
  ctx.fpscr.enableFlushMode();
  uint32_t out = out0;
  for (uint32_t n = count; n != 0; --n, in += 48, out += 48) {
    // The generated loop (loc_82EF9158), operation by operation; the names are its registers.
    const simde__m128i q = LoadGuestS(base, in + 16);
    simde__m128 a62 = simde_mm_add_ps(F(q), F(q));
    simde__m128i a56 = simde_mm_shuffle_epi32(q, 0x0);
    simde__m128i a55 = Perm1(q, k.p_eec0);
    const simde__m128i sc = LoadGuestS(base, in + 32);
    simde__m128i a60 = simde_mm_and_si128(sc, k.ec90);
    const simde__m128i a61c = k.ea80;
    simde__m128 a63 = simde_mm_mul_ps(F(q), a62);
    const simde__m128i a53 = Perm1(I(a62), k.p_ef80);
    const simde__m128i a52 = Perm1(I(a62), k.p_ef30);
    const simde__m128 a51 = simde_mm_add_ps(F(a60), F(k.ea70));
    const simde__m128i t = LoadGuestS(base, in);
    const simde__m128i t12 = simde_mm_shuffle_epi32(t, 0xFF);
    simde__m128 f60 = simde_mm_mul_ps(F(a55), F(a53));
    const simde__m128 f56 = simde_mm_mul_ps(F(a56), F(a52));
    const simde__m128i t10 = simde_mm_shuffle_epi32(t, 0xAA);
    const simde__m128i t8 = simde_mm_shuffle_epi32(t, 0x55);
    simde__m128i p62 = Perm2(I(a63), a61c, k.p_f0e0);
    simde__m128i p63 = Perm2(I(a63), a61c, k.p_f140);
    const simde__m128 f55 = simde_mm_sub_ps(F(a61c), F(p62));
    const simde__m128 f61 = simde_mm_sub_ps(f60, f56);
    const simde__m128 f62 = simde_mm_add_ps(f60, f56);
    const simde__m128 f63 = simde_mm_sub_ps(f55, F(p63));
    const simde__m128i b60 = Perm2(I(f62), I(f61), k.p_f220);
    const simde__m128i b62 = Perm2(I(f62), I(f61), k.p_f200);
    const simde__m128i c13 = Perm2(I(f63), b60, k.p_f0c0);
    const simde__m128i c9 = Perm2(I(f63), b62, k.p_f210);
    const simde__m128i c11 = Perm2(I(f63), b60, k.p_f280);
    const simde__m128i d7 = Sel(c13, t12, k.ebc0);
    const simde__m128i d13 = Sel(c11, t10, k.ebc0);
    const simde__m128i d0 = Sel(c9, t8, k.ebc0);
    const simde__m128 r63 = simde_mm_mul_ps(F(d7), a51);
    const simde__m128 r62 = simde_mm_mul_ps(F(d13), a51);
    const simde__m128 r61 = simde_mm_mul_ps(F(d0), a51);
    simde__m128 e11 = simde_mm_mul_ps(r63, s59);
    simde__m128 e10 = simde_mm_mul_ps(r63, s58);
    simde__m128 e9 = simde_mm_mul_ps(r63, s57);
    const simde__m128 c12 = F(k.ea70);
    e11 = simde_mm_add_ps(simde_mm_mul_ps(r62, s31), e11);
    e10 = simde_mm_add_ps(simde_mm_mul_ps(r62, s28), e10);
    simde__m128 e0 = simde_mm_add_ps(simde_mm_mul_ps(r62, s25), e9);
    e11 = simde_mm_add_ps(simde_mm_mul_ps(r61, s30), e11);
    e10 = simde_mm_add_ps(simde_mm_mul_ps(r61, s27), e10);
    e0 = simde_mm_add_ps(simde_mm_mul_ps(r61, s24), e0);
    const simde__m128 o0 = simde_mm_add_ps(simde_mm_mul_ps(c12, s29), e11);
    const simde__m128 o1 = simde_mm_add_ps(simde_mm_mul_ps(c12, s26), e10);
    const simde__m128 o2 = simde_mm_add_ps(simde_mm_mul_ps(c12, s23), e0);
    StoreGuestS(base, out, I(o0));
    StoreGuestS(base, out + 16, I(o1));
    StoreGuestS(base, out + 32, I(o2));
  }
  ctx.r3.u64 = self;
  __imp__sub_82EF89E0(ctx, base);
  S8(base, self + 152, 0);
  ctx.r1.u32 = caller_sp;
}

struct BoneVerify {
  std::atomic<uint64_t> calls{0}, bones{0}, different{0};
  std::atomic<int64_t> last{0};
} g_bone_verify;
}  // namespace
#endif

REX_HOOK_RAW(sub_82EF9010) {
#if defined(__aarch64__)
  static std::atomic<int64_t> mode_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t mode = int32_t(rex::LatchedInt(mode_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_native_bone_matrices)); }));
  if (mode == 1) {
    NativeBoneMatrices(ctx, base);
    return;
  }
  if (mode == 2) {
    const uint32_t self = ctx.r3.u32;
    const uint8_t flag = L8(base, self + 152);
    const uint32_t count = L32(base, self + 120), at = L32(base, self + 140);
    if (flag == 0 || count == 0 || count > 4096) {
      __imp__sub_82EF9010(ctx, base);
      return;
    }
    const uint32_t size = count * 48u;
    thread_local std::vector<uint8_t> before, theirs;
    before.assign(Host(base, at), Host(base, at) + size);
    const PPCContext saved = ctx;
    __imp__sub_82EF9010(ctx, base);
    const PPCContext after = ctx;
    theirs.assign(Host(base, at), Host(base, at) + size);
    std::memcpy(Host(base, at), before.data(), size);
    S8(base, self + 152, flag);
    ctx = saved;
    NativeBoneMatrices(ctx, base);
    if (std::memcmp(Host(base, at), theirs.data(), size) != 0) {
      for (uint32_t b = 0; b < size; b += 48) {
        if (std::memcmp(Host(base, at + b), theirs.data() + b, 48) == 0) continue;
        if (g_bone_verify.different.fetch_add(1, std::memory_order_relaxed) < 8) {
          uint32_t a[12], t[12];
          std::memcpy(a, Host(base, at + b), 48);
          std::memcpy(t, theirs.data() + b, 48);
          REXLOG_WARN("[native bones] verify: bone matrix at {:08X} differs: native {:08X} {:08X} {:08X} {:08X} | "
                      "{:08X} {:08X} {:08X} {:08X} | recompiled {:08X} {:08X} {:08X} {:08X} | {:08X} {:08X} {:08X} "
                      "{:08X}",
                      at + b, __builtin_bswap32(a[0]), __builtin_bswap32(a[1]), __builtin_bswap32(a[2]),
                      __builtin_bswap32(a[3]), __builtin_bswap32(a[8]), __builtin_bswap32(a[9]),
                      __builtin_bswap32(a[10]), __builtin_bswap32(a[11]), __builtin_bswap32(t[0]),
                      __builtin_bswap32(t[1]), __builtin_bswap32(t[2]), __builtin_bswap32(t[3]),
                      __builtin_bswap32(t[8]), __builtin_bswap32(t[9]), __builtin_bswap32(t[10]),
                      __builtin_bswap32(t[11]));
        }
      }
      std::memcpy(Host(base, at), theirs.data(), size);  // the recompiled function's matrices stand
    }
    ctx = after;
    g_bone_verify.calls.fetch_add(1, std::memory_order_relaxed);
    g_bone_verify.bones.fetch_add(count, std::memory_order_relaxed);
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = g_bone_verify.last.load(std::memory_order_relaxed);
    if (last == 0) g_bone_verify.last.compare_exchange_strong(last, now);
    else if (now - last >= 10 && g_bone_verify.last.compare_exchange_strong(last, now))
      REXLOG_INFO("[native bones] verify: {} calls, {} bone matrices compared, {} different",
                  g_bone_verify.calls.load(), g_bone_verify.bones.load(), g_bone_verify.different.load());
    return;
  }
#endif
  __imp__sub_82EF9010(ctx, base);
}

// ---- 21 (second kernel): a skinned model's palette, A x B x C for every bone (sub_82D13330), lead 21.
//
// sub_82D13330(r3, r4, desc, r6): count = L32(desc + 12) bones; a buffer of count 4x4 matrices (64 bytes each) is taken
// from the frame allocator (L32(PCR + 1416): the bump pointer at +12, sub_82C6A0B8 when it does not fit), then for
// every bone k: O_k = A_k x B_k x C, A = L32(r3 + 16), B = L32(desc + 8) (both 64 bytes a bone), C = the matrix at
// r6 + 160, each product an affine one (rows 0-2: x * M0 + y * M1 + z * M2, row 3 adds M3); then
// sub_82D12828(r3 + 36, r4, O, r6) uses the palette and the buffer is given back (sub_82C6A3E0 when it is not the
// allocator's last block). Two profiler markers (L32(PCR + 1420)) around the matrices, as the original. 0.7 % of the
// main thread's own time (f2-1124). The generated loop does 16 bones an iteration with the PowerPC's 128 vector
// registers: its loads and splats hoisted far ahead, it spills ~1,800 times an iteration on the host (1,080 ldr,
// 762 str, 428 dup not folded into the multiplies). Native: one bone at a time, the splats as multiplies by a lane, every
// output the same expression (the same multiplies and adds in the same nesting, checked on the generated code's 64
// stores), so the same bits; one flush mode switch for the whole call.
// ds2_native_skin_matrices: 0 = the recompiled code, 1 = native, 2 = verify (the recompiled function first, its
// palette kept, then the native one from the same state, the palettes compared; a line every 10 s).
REXCVAR_DEFINE_INT32(ds2_native_skin_matrices, 0, "DS2/CPU",
                     "A skinned model's palette A x B x C (sub_82D13330) in native code: 0 = recompiled, 1 = native, "
                     "2 = verify against the recompiled code")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82D13330);
REX_EXTERN(__imp__sub_82D12828);
REX_EXTERN(sub_82D12828);
REX_EXTERN(__imp__sub_82C6A0B8);
REX_EXTERN(__imp__sub_82C6A3E0);

#if defined(__aarch64__)
namespace {
// One affine row: x * m0 + y * m1 + z * m2 (+ m3 for row 3), nested as the original: z * m2 + (y * m1 + (x * m0 [+ m3])).
template <bool kLast>
inline float32x4_t AffineRow(float32x4_t a, float32x4_t m0, float32x4_t m1, float32x4_t m2, float32x4_t m3) {
  float32x4_t x = vmulq_laneq_f32(m0, a, 0);
  if constexpr (kLast) x = vaddq_f32(x, m3);
  return vaddq_f32(vmulq_laneq_f32(m2, a, 2), vaddq_f32(vmulq_laneq_f32(m1, a, 1), x));
}

void SkinPalette(uint8_t* base, uint32_t out, uint32_t a, uint32_t b, uint32_t c, uint32_t count) {
  const float32x4_t c0 = LoadGuestV(base, c), c1 = LoadGuestV(base, c + 16), c2 = LoadGuestV(base, c + 32),
                    c3 = LoadGuestV(base, c + 48);
  for (uint32_t k = 0; k < count; ++k, a += 64, b += 64, out += 64) {
    const float32x4_t b0 = LoadGuestV(base, b), b1 = LoadGuestV(base, b + 16), b2 = LoadGuestV(base, b + 32),
                      b3 = LoadGuestV(base, b + 48);
    for (uint32_t r = 0; r < 3; ++r) {
      const float32x4_t t = AffineRow<false>(LoadGuestV(base, a + 16 * r), b0, b1, b2, b3);
      StoreGuestV(base, out + 16 * r, AffineRow<false>(t, c0, c1, c2, c3));
    }
    const float32x4_t t = AffineRow<true>(LoadGuestV(base, a + 48), b0, b1, b2, b3);
    StoreGuestV(base, out + 48, AffineRow<true>(t, c0, c1, c2, c3));
  }
}

// A profiler marker of the original (the record { tag, time base low word } at the buffer's write pointer, if room).
inline void ProfileMark(uint8_t* base, uint32_t pcr_block, uint32_t tag) {
  const uint32_t prof = L32(base, pcr_block + 1420);
  const uint32_t at = L32(base, prof + 4);
  if (at < L32(base, prof + 12)) {
    S32(base, at, tag);
    S32(base, at + 4, uint32_t(rex::chrono::Clock::QueryGuestTickCount()));
    S32(base, prof + 4, at + 12);
  }
}

void NativeSkinMatrices(PPCContext& ctx, uint8_t* base) {
  const uint32_t self = ctx.r3.u32, arg4 = ctx.r4.u32, desc = ctx.r5.u32, model = ctx.r6.u32;
  const uint32_t caller_sp = ctx.r1.u32, sp = caller_sp - 704;
  S32(base, sp, caller_sp);  // the back chain (stwu)
  ctx.r1.u32 = sp;
  const uint32_t count = L32(base, desc + 12);
  S32(base, sp + 724, self);
  S32(base, sp + 732, arg4);
  S32(base, sp + 748, model);
  const uint32_t pcr_block = L32(base, ctx.r13.u32);
  const uint32_t size = ((count << 6) + 127) & 0xFFFFFF80u;
  uint32_t out = 0;
  if (count != 0) {
    const uint32_t alloc = L32(base, pcr_block + 1416);
    const uint32_t top = L32(base, alloc + 12), end = top + size;
    if (int32_t(size) <= int32_t(L32(base, alloc + 8)) && end <= L32(base, alloc + 16)) {
      S32(base, alloc + 12, end);
      out = top;
    } else {
      ctx.r3.u64 = alloc;
      ctx.r4.u64 = size;
      ctx.r10.u64 = end;
      const auto s_r11 = ctx.r11, s_r12 = ctx.r12;
      ctx.r11.u64 = top;
      ctx.r12.u64 = caller_sp - 160;
      __imp__sub_82C6A0B8(ctx, base);
      ctx.r11 = s_r11;
      ctx.r12 = s_r12;
      out = ctx.r3.u32;
    }
  }
  const uint32_t r28 = count | 0x80000000u;
  S32(base, sp + 88, r28);
  ProfileMark(base, pcr_block, 0x820F18C4u);
  if (count != 0) {
    ctx.fpscr.enableFlushMode();
    SkinPalette(base, out, L32(base, self + 16), L32(base, desc + 8), model + 160, count);
  }
  ProfileMark(base, pcr_block, 0x820EB654u);
  ctx.r6.u64 = model;
  ctx.r4.u64 = L32(base, sp + 732);
  ctx.r5.u64 = out;
  ctx.r3.u64 = self + 36;
  sub_82D12828(ctx, base);  // through its hook (ds2_native_vertex_skin)
  // The buffer given back: the bump pointer moved back when it is the allocator's last block, else sub_82C6A3E0.
  const uint32_t alloc = L32(base, pcr_block + 1416);
  ctx.r3.u64 = alloc;
  ctx.r5.u64 = (size + 15) & 0xFFFFFFF0u;
  if (int32_t(size) <= int32_t(L32(base, alloc + 8)) && ctx.r5.u32 + out == L32(base, alloc + 12) &&
      L32(base, alloc + 20) != out) {
    S32(base, alloc + 12, out);
  } else {
    ctx.r4.u64 = out;
    __imp__sub_82C6A3E0(ctx, base);
  }
  if ((L32(base, sp + 88) & 0x80000000u) == 0) {  // never: r28 has the bit (the original's test kept)
    const uint32_t obj = 0x834868C4u;
    ctx.r5.u64 = uint32_t(r28 << 6);
    ctx.r3.u64 = obj;
    ctx.r4.u64 = out;
    CallIndirect(ctx, base, L32(base, L32(base, obj) + 16));
  }
  ctx.r1.u32 = caller_sp;
}

struct SkinVerify {
  std::atomic<uint64_t> calls{0}, matrices{0}, different{0}, skipped{0};
  std::atomic<int64_t> last{0};
} g_skin_verify;
}  // namespace
#endif

REX_HOOK_RAW(sub_82D13330) {
#if defined(__aarch64__)
  static std::atomic<int64_t> mode_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t mode = int32_t(rex::LatchedInt(mode_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_native_skin_matrices)); }));
  if (mode == 1) {
    NativeSkinMatrices(ctx, base);
    return;
  }
  if (mode == 2) {
    // The palette's place: the allocator's bump pointer, when the block fits (else the recompiled code alone).
    const uint32_t count = L32(base, ctx.r5.u32 + 12);
    const uint32_t alloc = L32(base, L32(base, ctx.r13.u32) + 1416);
    const uint32_t size = ((count << 6) + 127) & 0xFFFFFF80u, top = L32(base, alloc + 12);
    if (count == 0 || count > 1024 || int32_t(size) > int32_t(L32(base, alloc + 8)) ||
        top + size > L32(base, alloc + 16)) {
      g_skin_verify.skipped.fetch_add(1, std::memory_order_relaxed);
      __imp__sub_82D13330(ctx, base);
      return;
    }
    const uint32_t bytes = count * 64u;
    thread_local std::vector<uint8_t> theirs;
    const PPCContext saved = ctx;
    __imp__sub_82D13330(ctx, base);
    const PPCContext after = ctx;
    theirs.assign(Host(base, top), Host(base, top) + bytes);
    if (L32(base, alloc + 12) != top) {  // the block not given back: no second run from the same state
      g_skin_verify.skipped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    std::memset(Host(base, top), 0xCD, bytes);
    ctx = saved;
    NativeSkinMatrices(ctx, base);
    const bool same_sp = ctx.r1.u32 == after.r1.u32;
    if (!same_sp || std::memcmp(Host(base, top), theirs.data(), bytes) != 0) {
      for (uint32_t m = 0; m < bytes; m += 64) {
        if (same_sp && std::memcmp(Host(base, top + m), theirs.data() + m, 64) == 0) continue;
        if (g_skin_verify.different.fetch_add(1, std::memory_order_relaxed) < 8) {
          uint32_t n[4], t[4];
          std::memcpy(n, Host(base, top + m), 16);
          std::memcpy(t, theirs.data() + m, 16);
          REXLOG_WARN("[native skin] verify: palette matrix {} of {} at {:08X} differs (sp {}): native {:08X} {:08X} "
                      "{:08X} {:08X} | recompiled {:08X} {:08X} {:08X} {:08X}",
                      m / 64, count, top + m, same_sp ? "same" : "DIFFERENT", __builtin_bswap32(n[0]),
                      __builtin_bswap32(n[1]), __builtin_bswap32(n[2]), __builtin_bswap32(n[3]),
                      __builtin_bswap32(t[0]), __builtin_bswap32(t[1]), __builtin_bswap32(t[2]),
                      __builtin_bswap32(t[3]));
        }
      }
      ctx = saved;  // the recompiled function's results stand
      __imp__sub_82D13330(ctx, base);
    }
    ctx = after;
    g_skin_verify.calls.fetch_add(1, std::memory_order_relaxed);
    g_skin_verify.matrices.fetch_add(count, std::memory_order_relaxed);
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = g_skin_verify.last.load(std::memory_order_relaxed);
    if (last == 0) g_skin_verify.last.compare_exchange_strong(last, now);
    else if (now - last >= 10 && g_skin_verify.last.compare_exchange_strong(last, now))
      REXLOG_INFO("[native skin] verify: {} calls, {} palette matrices compared, {} different, {} skipped",
                  g_skin_verify.calls.load(), g_skin_verify.matrices.load(), g_skin_verify.different.load(),
                  g_skin_verify.skipped.load());
    return;
  }
#endif
  __imp__sub_82D13330(ctx, base);
}

// ---- 21 (third kernel): the vertex skinning (sub_82D12828), lead 21.
//
// sub_82D12828(mesh, in, palette, outs): count = L32(mesh + 52) batches of 16 vertices; batch b's type byte
// L8(L32(mesh + 48) + b) t = 0..3 is its bone count k = 4 - t (any other type: the batch skipped, nothing advanced).
// Each type has its own index block P (L32(mesh + 0 / 12 / 24 / 36), moved on by 224 / 176 / 128 / 64 a batch):
// 16 vertex ids (u16 at P + 2v), then k bone indices a vertex (u16 at P + 32 + 2kv + 2i), then k weight bytes a
// vertex (P + 32 + 32k + kv + i, scaled by the float at 0x82000F9C; none for one bone). The input (moved on by 512 a
// batch) holds four streams of 16 packed vectors: 8 bytes each (in + 128s + 8v), three big-endian s16 and the high
// half of a float that scales them: e_j = float(h_j << 16) * asfloat(h3 << 16). The blended matrix B, row by row:
// ((w0 M0 + w1 M1) + w2 M2) + w3 M3 (M_i = the palette's matrix at palette + (index_i << 6)); stream 0 is a position
// (z * B2 + (y * B1 + (x * B0 + B3))), streams 1-3 directions (z * B2 + (y * B1 + x * B0)), written to
// L32(d_s) + L8(d_s + 8) * id for the four descriptors d_s = outs + 8 / 36 / 52 / 68. Profiler markers at the entry and
// the end, as the original. Checked on the generated code: the 16 stores of its four loops (one vertex each, symbolic
// evaluation) are exactly these expressions. 0.9 % of the main thread's own time (f2-1124).
// The generated loops: the unaligned loads as lvlx / lvrx emulations (a table shuffle each), the splats as DUP, the
// four weights and the decode through integer unpacks. Native: an 8-byte load and a widening shift per stream, the
// splats as multiplies by a lane, the weights as scalar floats. The lvlx loads read nothing past their 16-byte block:
// the native's plain loads give the same values when the input is 4-aligned, type 0's index block 4-aligned and
// type 2's 2-aligned (type 1 gathers its bytes in a way exact at any address); otherwise the recompiled function runs.
// ds2_native_vertex_skin: 0 = the recompiled code, 1 = native, 2 = verify (the recompiled function first, every
// output vector kept, put back, then the native one, the outputs compared; a line every 10 s).
REXCVAR_DEFINE_INT32(ds2_native_vertex_skin, 0, "DS2/CPU",
                     "The vertex skinning (sub_82D12828) in native code: 0 = recompiled, 1 = native, 2 = verify "
                     "against the recompiled code")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if defined(__aarch64__)
namespace {
struct VertexStream {
  uint32_t base, stride;
};
constexpr uint32_t kSkinStep[4] = {224, 176, 128, 64};
constexpr uint32_t kSkinOutDesc[4] = {8, 36, 52, 68};

// A packed input vector: three big-endian s16 scaled by the float whose high half is the fourth.
inline float32x4_t DecodePacked(uint8_t* base, uint32_t at) {
  const int16x4_t h = vreinterpret_s16_u8(vrev16_u8(vld1_u8(Host(base, at))));
  const int32x4_t wide = vshll_n_s16(h, 16);
  return vmulq_laneq_f32(vcvtq_f32_s32(wide), vreinterpretq_f32_s32(wide), 3);
}

template <int K>
void SkinBatch(uint8_t* base, uint32_t p, uint32_t in, uint32_t palette, const VertexStream (&out)[4], float scale) {
  for (uint32_t v = 0; v < 16; ++v) {
    const uint32_t id = L16(base, p + 2 * v);
    float32x4_t b[4];
    const uint32_t m0 = palette + (uint32_t(L16(base, p + 32 + 2 * K * v)) << 6);
    if constexpr (K == 1) {
      for (int r = 0; r < 4; ++r) b[r] = LoadGuestV(base, m0 + 16 * r);
    } else {
      uint32_t m[K];
      float w[K];
      m[0] = m0;
      for (int i = 1; i < K; ++i) m[i] = palette + (uint32_t(L16(base, p + 32 + 2 * K * v + 2 * i)) << 6);
      for (int i = 0; i < K; ++i) w[i] = float(L8(base, p + 32 + 32 * K + K * v + i)) * scale;
      for (int r = 0; r < 4; ++r) {
        float32x4_t acc = vaddq_f32(vmulq_n_f32(LoadGuestV(base, m[0] + 16 * r), w[0]),
                                    vmulq_n_f32(LoadGuestV(base, m[1] + 16 * r), w[1]));
        for (int i = 2; i < K; ++i) acc = vaddq_f32(acc, vmulq_n_f32(LoadGuestV(base, m[i] + 16 * r), w[i]));
        b[r] = acc;
      }
    }
    float32x4_t in_v[4];  // the four inputs read before the four outputs are written, as the original
    for (uint32_t s = 0; s < 4; ++s) in_v[s] = DecodePacked(base, in + 128 * s + 8 * v);
    for (uint32_t s = 0; s < 4; ++s) {
      const float32x4_t e = in_v[s];
      float32x4_t x = vmulq_laneq_f32(b[0], e, 0);
      if (s == 0) x = vaddq_f32(x, b[3]);
      const float32x4_t o = vaddq_f32(vmulq_laneq_f32(b[2], e, 2), vaddq_f32(vmulq_laneq_f32(b[1], e, 1), x));
      StoreGuestV(base, out[s].base + out[s].stride * id, o);
    }
  }
}

struct SkinMesh {
  uint32_t types, count, ptr[4];
  VertexStream out[4];
};
inline SkinMesh ReadSkinMesh(uint8_t* base, uint32_t mesh, uint32_t outs) {
  SkinMesh m;
  m.types = L32(base, mesh + 48);
  m.count = L32(base, mesh + 52);
  for (int t = 0; t < 4; ++t) m.ptr[t] = L32(base, mesh + 12 * t);
  for (int s = 0; s < 4; ++s) m.out[s] = {L32(base, outs + kSkinOutDesc[s]), L8(base, outs + kSkinOutDesc[s] + 8)};
  return m;
}
// The plain loads read what the lvlx emulations read (see above).
inline bool SkinAligned(const SkinMesh& m, uint32_t in) { return (in & 3) == 0 && (m.ptr[0] & 3) == 0 && (m.ptr[2] & 1) == 0; }

void NativeVertexSkin(PPCContext& ctx, uint8_t* base) {
  const uint32_t mesh = ctx.r3.u32, palette = ctx.r5.u32;
  uint32_t in = ctx.r4.u32;
  const uint32_t pcr_block = L32(base, ctx.r13.u32);
  ProfileMark(base, pcr_block, 0x820F18ACu);
  SkinMesh m = ReadSkinMesh(base, mesh, ctx.r6.u32);
  if (int32_t(m.count) > 0) {
    uint32_t scale_bits = L32(base, 0x82000F9Cu);
    float scale;
    std::memcpy(&scale, &scale_bits, 4);
    bool flush = false;
    for (uint32_t b = 0; b < m.count; ++b) {
      const uint32_t t = L8(base, m.types + b);
      if (t > 3) continue;
      if (!flush) {
        ctx.fpscr.enableFlushMode();
        flush = true;
      }
      switch (t) {
        case 0: SkinBatch<4>(base, m.ptr[0], in, palette, m.out, scale); break;
        case 1: SkinBatch<3>(base, m.ptr[1], in, palette, m.out, scale); break;
        case 2: SkinBatch<2>(base, m.ptr[2], in, palette, m.out, scale); break;
        default: SkinBatch<1>(base, m.ptr[3], in, palette, m.out, scale); break;
      }
      m.ptr[t] += kSkinStep[t];
      in += 512;
    }
  }
  ProfileMark(base, pcr_block, 0x820EB654u);
}

struct VertexSkinVerify {
  std::atomic<uint64_t> calls{0}, vectors{0}, different{0}, fallback{0};
  std::atomic<int64_t> last{0};
} g_vskin_verify;
}  // namespace
#endif

REX_HOOK_RAW(sub_82D12828) {
#if defined(__aarch64__)
  static std::atomic<int64_t> mode_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t mode = int32_t(rex::LatchedInt(mode_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_native_vertex_skin)); }));
  if (mode != 0) {
    const SkinMesh m = ReadSkinMesh(base, ctx.r3.u32, ctx.r6.u32);
    if (!SkinAligned(m, ctx.r4.u32) || int32_t(m.count) > 4096) {
      if (mode == 2) g_vskin_verify.fallback.fetch_add(1, std::memory_order_relaxed);
      __imp__sub_82D12828(ctx, base);
      return;
    }
    if (mode == 1) {
      NativeVertexSkin(ctx, base);
      return;
    }
    // Verify: the output vectors' addresses in write order, their contents before, the recompiled results.
    thread_local std::vector<uint32_t> at;
    thread_local std::vector<uint8_t> before, theirs;
    at.clear();
    for (uint32_t b = 0; b < m.count; ++b) {
      const uint32_t t = L8(base, m.types + b);
      if (t > 3) continue;
      uint32_t p = m.ptr[t];
      for (uint32_t i = 0; i < b; ++i)  // the block of type t at batch b: moved on by the earlier batches of type t
        if (L8(base, m.types + i) == t) p += kSkinStep[t];
      for (uint32_t v = 0; v < 16; ++v)
        for (int s = 0; s < 4; ++s) at.push_back((m.out[s].base + m.out[s].stride * L16(base, p + 2 * v)) & ~0xFu);
    }
    before.resize(at.size() * 16);
    for (size_t i = 0; i < at.size(); ++i) std::memcpy(&before[i * 16], Host(base, at[i]), 16);
    const PPCContext saved = ctx;
    __imp__sub_82D12828(ctx, base);
    const PPCContext after = ctx;
    theirs.resize(at.size() * 16);
    for (size_t i = 0; i < at.size(); ++i) std::memcpy(&theirs[i * 16], Host(base, at[i]), 16);
    for (size_t i = at.size(); i-- > 0;) std::memcpy(Host(base, at[i]), &before[i * 16], 16);
    ctx = saved;
    NativeVertexSkin(ctx, base);
    bool differs = false;
    for (size_t i = 0; i < at.size(); ++i) {
      if (std::memcmp(Host(base, at[i]), &theirs[i * 16], 16) == 0) continue;
      differs = true;
      if (g_vskin_verify.different.fetch_add(1, std::memory_order_relaxed) < 8) {
        uint32_t n[4], t[4];
        std::memcpy(n, Host(base, at[i]), 16);
        std::memcpy(t, &theirs[i * 16], 16);
        REXLOG_WARN("[native vskin] verify: output vector {} (stream {}) at {:08X} differs: native {:08X} {:08X} "
                    "{:08X} {:08X} | recompiled {:08X} {:08X} {:08X} {:08X}",
                    i / 4, i % 4, at[i], __builtin_bswap32(n[0]), __builtin_bswap32(n[1]), __builtin_bswap32(n[2]),
                    __builtin_bswap32(n[3]), __builtin_bswap32(t[0]), __builtin_bswap32(t[1]),
                    __builtin_bswap32(t[2]), __builtin_bswap32(t[3]));
      }
    }
    if (differs)  // the recompiled function's results stand
      for (size_t i = 0; i < at.size(); ++i) std::memcpy(Host(base, at[i]), &theirs[i * 16], 16);
    ctx = after;
    g_vskin_verify.calls.fetch_add(1, std::memory_order_relaxed);
    g_vskin_verify.vectors.fetch_add(at.size(), std::memory_order_relaxed);
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = g_vskin_verify.last.load(std::memory_order_relaxed);
    if (last == 0) g_vskin_verify.last.compare_exchange_strong(last, now);
    else if (now - last >= 10 && g_vskin_verify.last.compare_exchange_strong(last, now))
      REXLOG_INFO("[native vskin] verify: {} calls, {} output vectors compared, {} different, {} recompiled (alignment)",
                  g_vskin_verify.calls.load(), g_vskin_verify.vectors.load(), g_vskin_verify.different.load(),
                  g_vskin_verify.fallback.load());
    return;
  }
#endif
  __imp__sub_82D12828(ctx, base);
}

// ---- 21 (fourth kernel): a skeleton's bounding box (sub_82F277F0), lead 21.
//
// sub_82F277F0(skel, out, world, xf): for each of the L32(skel + 12) bones whose box (L32(skel + 16) + 48k: min at +0,
// max at +16) is not empty on x, y, z: the bone's hkQsTransform (xf + 48k: translation, rotation quaternion, scale) as
// three scaled rotation rows and a translation, each through the world matrix (world + 0 / 16 / 32 / 48), the box's
// min corner through that (the center O) and the box's extent split in its negative and positive parts per axis; the
// bounds O + NEG / O + POS folded into a running min / max (w kept at 1.0); out = min then max (32 bytes, the
// original's two doubleword copies from its stack). Checked lane by lane on the generated loop (scratchpad lane.py:
// every lane's scalar tree): the same multiplies and adds in the same nesting here, the rotation's scalars on the FPU,
// the rest as NEON vectors in element order. 1.1 % of the main thread's own time (f2-1124).
// ds2_native_skeleton_box: 0 = the recompiled code, 1 = native, 2 = verify (the recompiled function first, out kept,
// put back, then the native one, the 32 bytes compared; a line every 10 s).
REXCVAR_DEFINE_INT32(ds2_native_skeleton_box, 0, "DS2/CPU",
                     "A skeleton's bounding box (sub_82F277F0) in native code: 0 = recompiled, 1 = native, 2 = verify "
                     "against the recompiled code")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82F277F0);

#if defined(__aarch64__)
namespace {
// 16 bytes in guest order at any address (the original's 8-byte copies).
inline void StoreGuestBytes(uint8_t* base, uint32_t at, float32x4_t v) {
  vst1q_u8(Host(base, at), vrev32q_u8(vreinterpretq_u8_f32(v)));
}

void NativeSkeletonBox(PPCContext& ctx, uint8_t* base) {
  const uint32_t skel = ctx.r3.u32, out = ctx.r4.u32, world = ctx.r5.u32;
  uint32_t xf = ctx.r6.u32;
  float32x4_t mn = vreinterpretq_f32_u32(vdupq_n_u32(0x7F7FFFFFu)), mx = vreinterpretq_f32_u32(vdupq_n_u32(0xFF7FFFFFu));
  const int32_t count = int32_t(L32(base, skel + 12));
  if (count > 0) {
    ctx.fpscr.enableFlushMode();
    uint32_t box = L32(base, skel + 16);
    const float32x4_t w0 = LoadGuestV(base, world), w1 = LoadGuestV(base, world + 16),
                      w2 = LoadGuestV(base, world + 32), w3 = LoadGuestV(base, world + 48);
    const uint32x4_t xyz = {~0u, ~0u, ~0u, 0u};
    const float32x4_t unit_w = {0.0f, 0.0f, 0.0f, 1.0f};
    const float one = 1.0f;
    for (int32_t k = 0; k < count; ++k, box += 48, xf += 48) {
      const float32x4_t bmin = LoadGuestV(base, box), bmax = LoadGuestV(base, box + 16);
      const uint32x4_t empty = vcgtq_f32(bmin, bmax);
      if (vgetq_lane_u32(empty, 0) | vgetq_lane_u32(empty, 1) | vgetq_lane_u32(empty, 2)) continue;
      const float32x4_t q = LoadGuestV(base, xf + 16), s = LoadGuestV(base, xf + 32);
      const float32x4_t t = vaddq_f32(vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(LoadGuestV(base, xf)), xyz)),
                                      unit_w);
      const float qx = vgetq_lane_f32(q, 0), qy = vgetq_lane_f32(q, 1), qz = vgetq_lane_f32(q, 2),
                  qw = vgetq_lane_f32(q, 3);
      const float sx = vgetq_lane_f32(s, 0), sy = vgetq_lane_f32(s, 1), sz = vgetq_lane_f32(s, 2);
      const float x2 = qx + qx, y2 = qy + qy, z2 = qz + qz;
      const float xx = qx * x2, yy = qy * y2, zz = qz * z2, yz = qy * z2, xy = qx * y2, xz = qx * z2;
      const float wx = qw * x2, wz = qw * z2, wy = qw * y2;
      const float one_xx = one - xx, one_yy = one - yy;
      const float zero = vgetq_lane_f32(unit_w, 0);
      // The three scaled rotation rows and the translation through the world matrix: a3 W3 + (a2 W2 + (a1 W1 + a0 W0)).
      auto through = [&](float a0, float a1, float a2, float a3) {
        return vaddq_f32(vmulq_n_f32(w3, a3),
                         vaddq_f32(vmulq_n_f32(w2, a2), vaddq_f32(vmulq_n_f32(w1, a1), vmulq_n_f32(w0, a0))));
      };
      const float32x4_t r0 = through((one_yy - zz) * sx, (xy + wz) * sx, (xz - wy) * sx, zero * sx);
      const float32x4_t r1 = through((xy - wz) * sy, (one_xx - zz) * sy, (yz + wx) * sy, zero * sy);
      const float32x4_t r2 = through((xz + wy) * sz, (yz - wx) * sz, (one_xx - yy) * sz, zero * sz);
      const float32x4_t tr = through(vgetq_lane_f32(t, 0), vgetq_lane_f32(t, 1), vgetq_lane_f32(t, 2),
                                     vgetq_lane_f32(t, 3));
      // The box's min corner (w = 1): (1 T + z R2) + (y R1 + x R0).
      const float32x4_t o = vaddq_f32(vaddq_f32(vmulq_n_f32(tr, one), vmulq_laneq_f32(r2, bmin, 2)),
                                      vaddq_f32(vmulq_laneq_f32(r1, bmin, 1), vmulq_laneq_f32(r0, bmin, 0)));
      const float32x4_t d = vsubq_f32(bmax, bmin);
      const float32x4_t e0 = vmulq_laneq_f32(r0, d, 0), e1 = vmulq_laneq_f32(r1, d, 1), e2 = vmulq_laneq_f32(r2, d, 2);
      const uint32x4_t n0 = vcltzq_f32(e0), n1 = vcltzq_f32(e1), n2 = vcltzq_f32(e2);
      auto keep = [](float32x4_t v, uint32x4_t m) {
        return vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(v), m));
      };
      auto drop = [](float32x4_t v, uint32x4_t m) {
        return vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(v), m));
      };
      const float32x4_t neg = vaddq_f32(vaddq_f32(keep(e0, n0), keep(e1, n1)), keep(e2, n2));
      const float32x4_t pos = vaddq_f32(vaddq_f32(drop(e0, n0), drop(e1, n1)), drop(e2, n2));
      const float32x4_t ow = vsetq_lane_f32(1.0f, o, 3);
      float32x4_t lo = simde__m128_to_neon_f32(
          simde_mm_min_ps(simde__m128_from_neon_f32(ow), simde__m128_from_neon_f32(vaddq_f32(o, neg))));
      float32x4_t hi = simde__m128_to_neon_f32(
          simde_mm_max_ps(simde__m128_from_neon_f32(ow), simde__m128_from_neon_f32(vaddq_f32(o, pos))));
      lo = vsetq_lane_f32(1.0f, lo, 3);
      hi = vsetq_lane_f32(1.0f, hi, 3);
      mn = simde__m128_to_neon_f32(simde_mm_min_ps(simde__m128_from_neon_f32(lo), simde__m128_from_neon_f32(mn)));
      mx = simde__m128_to_neon_f32(simde_mm_max_ps(simde__m128_from_neon_f32(hi), simde__m128_from_neon_f32(mx)));
    }
  }
  StoreGuestBytes(base, out, mn);
  StoreGuestBytes(base, out + 16, mx);
}

struct SkeletonBoxVerify {
  std::atomic<uint64_t> calls{0}, different{0};
  std::atomic<int64_t> last{0};
} g_sbox_verify;
}  // namespace
#endif

REX_HOOK_RAW(sub_82F277F0) {
#if defined(__aarch64__)
  static std::atomic<int64_t> mode_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t mode = int32_t(rex::LatchedInt(mode_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_native_skeleton_box)); }));
  if (mode == 1) {
    NativeSkeletonBox(ctx, base);
    return;
  }
  if (mode == 2) {
    const uint32_t out = ctx.r4.u32;
    uint8_t before[32], theirs[32];
    std::memcpy(before, Host(base, out), 32);
    const PPCContext saved = ctx;
    __imp__sub_82F277F0(ctx, base);
    const PPCContext after = ctx;
    std::memcpy(theirs, Host(base, out), 32);
    std::memcpy(Host(base, out), before, 32);
    ctx = saved;
    NativeSkeletonBox(ctx, base);
    if (std::memcmp(Host(base, out), theirs, 32) != 0) {
      if (g_sbox_verify.different.fetch_add(1, std::memory_order_relaxed) < 8) {
        uint32_t n[8], t[8];
        std::memcpy(n, Host(base, out), 32);
        std::memcpy(t, theirs, 32);
        REXLOG_WARN("[native sbox] verify: box at {:08X} ({} bones) differs: native {:08X} {:08X} {:08X} {:08X} / "
                    "{:08X} {:08X} {:08X} {:08X} | recompiled {:08X} {:08X} {:08X} {:08X} / {:08X} {:08X} {:08X} {:08X}",
                    out, L32(base, saved.r3.u32 + 12), __builtin_bswap32(n[0]), __builtin_bswap32(n[1]),
                    __builtin_bswap32(n[2]), __builtin_bswap32(n[3]), __builtin_bswap32(n[4]),
                    __builtin_bswap32(n[5]), __builtin_bswap32(n[6]), __builtin_bswap32(n[7]),
                    __builtin_bswap32(t[0]), __builtin_bswap32(t[1]), __builtin_bswap32(t[2]),
                    __builtin_bswap32(t[3]), __builtin_bswap32(t[4]), __builtin_bswap32(t[5]),
                    __builtin_bswap32(t[6]), __builtin_bswap32(t[7]));
      }
      std::memcpy(Host(base, out), theirs, 32);  // the recompiled function's box stands
    }
    ctx = after;
    g_sbox_verify.calls.fetch_add(1, std::memory_order_relaxed);
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = g_sbox_verify.last.load(std::memory_order_relaxed);
    if (last == 0) g_sbox_verify.last.compare_exchange_strong(last, now);
    else if (now - last >= 10 && g_sbox_verify.last.compare_exchange_strong(last, now))
      REXLOG_INFO("[native sbox] verify: {} skeleton boxes compared, {} different", g_sbox_verify.calls.load(),
                  g_sbox_verify.different.load());
    return;
  }
#endif
  __imp__sub_82F277F0(ctx, base);
}

// ---- 21 (fifth kernel): a distance constraint solver pass (sub_832B8230), lead 21.
//
// sub_832B8230(solver, positions): L32(solver + 20) batches of 16 constraints, the batch records from L32(solver + 16)
// (256 bytes each: 16 rest lengths at +0, 16 weights at +64 and at +128, the 16 first particles' u16 indices at +192,
// the second particles' at +224); a particle is 16 bytes at positions + 16i. Two 256-byte blocks from the frame
// allocator (given back in the reverse order) and profiler markers, as the original. Per batch: (1) the 16 squared
// lengths L = dp3(B - A) (simde's dp_ps 0xEF order: (0 + zz) + (yy + xx)); (2) y = 1 / sqrt(L) refined once,
// y' = y * -((L * 0.5) * (y * y) - 0.5) + y, zero where L <= 0; (3) four groups of four constraints, in order: the
// eight positions read, n = (B - A) * y', s = L * y' - rest, then A' = n * (s * w64) + A for the four, then
// B' = n * (s * w128) + B (stores in that order: a particle in two constraints of a group keeps the last one, as the
// original). The same operations in the same nesting as the generated loops (read lane by lane). 0.4 % of the main
// thread's own time (f2-1124). The generated loops: u16 index loads, the position loads' byte reversals and address
// masks, the splats; native: element-order vectors, the transposes for the squared lengths, multiplies by a lane.
// The blocks' contents (scratch) are not written: the lengths and factors stay in registers.
// ds2_native_distance_solve: 0 = the recompiled code, 1 = native, 2 = verify (the recompiled function first, every
// position the batches name kept, put back, then the native one, the positions compared; a line every 10 s).
REXCVAR_DEFINE_INT32(ds2_native_distance_solve, 0, "DS2/CPU",
                     "A distance constraint solver pass (sub_832B8230) in native code: 0 = recompiled, 1 = native, "
                     "2 = verify against the recompiled code")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_832B8230);

#if defined(__aarch64__)
namespace {
// The frame allocator's 256-byte block, as the original takes it (sub_82C6A0B8 when it does not fit).
uint32_t FrameAlloc256(PPCContext& ctx, uint8_t* base, uint32_t pcr_block) {
  const uint32_t alloc = L32(base, pcr_block + 1416);
  const uint32_t top = L32(base, alloc + 12);
  if (int32_t(L32(base, alloc + 8)) >= 256 && top + 256 <= L32(base, alloc + 16)) {
    S32(base, alloc + 12, top + 256);
    return top;
  }
  ctx.r3.u64 = alloc;
  ctx.r4.u64 = 256;
  const auto s_r11 = ctx.r11, s_r12 = ctx.r12;
  ctx.r11.u64 = top + 256;
  ctx.r12.u64 = ctx.lr;
  __imp__sub_82C6A0B8(ctx, base);
  ctx.r11 = s_r11;
  ctx.r12 = s_r12;
  return ctx.r3.u32;
}
void FrameFree256(PPCContext& ctx, uint8_t* base, uint32_t pcr_block, uint32_t block) {
  const uint32_t alloc = L32(base, pcr_block + 1416);
  ctx.r3.u64 = alloc;
  if (int32_t(L32(base, alloc + 8)) >= 256 && block + 256 == L32(base, alloc + 12) && L32(base, alloc + 20) != block) {
    S32(base, alloc + 12, block);
    return;
  }
  ctx.r4.u64 = block;
  ctx.r5.u64 = 256;
  __imp__sub_82C6A3E0(ctx, base);
}
inline void Transpose4(float32x4_t& a, float32x4_t& b, float32x4_t& c, float32x4_t& d) {
  const float32x4_t ab0 = vzip1q_f32(a, b), ab1 = vzip2q_f32(a, b), cd0 = vzip1q_f32(c, d), cd1 = vzip2q_f32(c, d);
  a = vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(ab0), vreinterpretq_f64_f32(cd0)));
  b = vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(ab0), vreinterpretq_f64_f32(cd0)));
  c = vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(ab1), vreinterpretq_f64_f32(cd1)));
  d = vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(ab1), vreinterpretq_f64_f32(cd1)));
}

void NativeDistanceSolve(PPCContext& ctx, uint8_t* base) {
  const uint32_t solver = ctx.r3.u32, pos = ctx.r4.u32;
  const uint32_t caller_sp = ctx.r1.u32, sp = caller_sp - 240;
  S32(base, sp, caller_sp);  // the back chain (stwu)
  ctx.r1.u32 = sp;
  const uint32_t pcr_block = L32(base, ctx.r13.u32);
  const uint32_t count = L32(base, solver + 20);
  uint32_t rec = L32(base, solver + 16);
  ProfileMark(base, pcr_block, 0x8219022Cu);
  const uint32_t factors = FrameAlloc256(ctx, base, pcr_block);
  const uint32_t lengths = FrameAlloc256(ctx, base, pcr_block);
  if (count != 0) {
    ctx.fpscr.enableFlushMode();
    const float32x4_t half = LoadGuestV(base, 0x820EA510u), one = vdupq_n_f32(1.0f), zero = vdupq_n_f32(0.0f);
    const uint32x4_t sign = vdupq_n_u32(0x80000000u);
    auto P = [&](uint32_t index_at) { return pos + (uint32_t(L16(base, index_at)) << 4); };
    for (uint32_t b = 0; b < count; ++b, rec += 256) {
      float32x4_t len2[4], fac[4];
      for (int g = 0; g < 4; ++g) {
        float32x4_t d[4];
        for (int j = 0; j < 4; ++j)
          d[j] = vsubq_f32(LoadGuestV(base, P(rec + 224 + 8 * g + 2 * j)), LoadGuestV(base, P(rec + 192 + 8 * g + 2 * j)));
        float32x4_t x = vmulq_f32(d[0], d[0]), y = vmulq_f32(d[1], d[1]), z = vmulq_f32(d[2], d[2]),
                    w = vmulq_f32(d[3], d[3]);
        Transpose4(x, y, z, w);  // x = the four constraints' xx, y their yy, z their zz
        len2[g] = vaddq_f32(vaddq_f32(zero, z), vaddq_f32(y, x));
      }
      for (int g = 0; g < 4; ++g) {
        const float32x4_t l = len2[g];
        const float32x4_t r = vdivq_f32(one, vsqrtq_f32(l));
        const float32x4_t t = vreinterpretq_f32_u32(veorq_u32(
            vreinterpretq_u32_f32(vsubq_f32(vmulq_f32(vmulq_f32(l, half), vmulq_f32(r, r)), half)), sign));
        const float32x4_t refined = vaddq_f32(vmulq_f32(r, t), r);
        fac[g] = vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(refined), vcgeq_f32(zero, l)));
      }
      for (int g = 0; g < 4; ++g) {
        uint32_t at_a[4], at_b[4];
        float32x4_t a[4], bb[4];
        for (int j = 0; j < 4; ++j) {
          at_a[j] = P(rec + 192 + 8 * g + 2 * j);
          at_b[j] = P(rec + 224 + 8 * g + 2 * j);
          a[j] = LoadGuestV(base, at_a[j]);
          bb[j] = LoadGuestV(base, at_b[j]);
        }
        const float32x4_t len = vmulq_f32(len2[g], fac[g]);
        const float32x4_t s = vsubq_f32(len, LoadGuestV(base, rec + 16 * g));
        const float32x4_t sa = vmulq_f32(s, LoadGuestV(base, rec + 64 + 16 * g)),
                          sb = vmulq_f32(s, LoadGuestV(base, rec + 128 + 16 * g));
        float32x4_t n[4];
        n[0] = vmulq_laneq_f32(vsubq_f32(bb[0], a[0]), fac[g], 0);
        n[1] = vmulq_laneq_f32(vsubq_f32(bb[1], a[1]), fac[g], 1);
        n[2] = vmulq_laneq_f32(vsubq_f32(bb[2], a[2]), fac[g], 2);
        n[3] = vmulq_laneq_f32(vsubq_f32(bb[3], a[3]), fac[g], 3);
        StoreGuestV(base, at_a[0], vaddq_f32(vmulq_laneq_f32(n[0], sa, 0), a[0]));
        StoreGuestV(base, at_a[1], vaddq_f32(vmulq_laneq_f32(n[1], sa, 1), a[1]));
        StoreGuestV(base, at_a[2], vaddq_f32(vmulq_laneq_f32(n[2], sa, 2), a[2]));
        StoreGuestV(base, at_a[3], vaddq_f32(vmulq_laneq_f32(n[3], sa, 3), a[3]));
        StoreGuestV(base, at_b[0], vaddq_f32(vmulq_laneq_f32(n[0], sb, 0), bb[0]));
        StoreGuestV(base, at_b[1], vaddq_f32(vmulq_laneq_f32(n[1], sb, 1), bb[1]));
        StoreGuestV(base, at_b[2], vaddq_f32(vmulq_laneq_f32(n[2], sb, 2), bb[2]));
        StoreGuestV(base, at_b[3], vaddq_f32(vmulq_laneq_f32(n[3], sb, 3), bb[3]));
      }
    }
  }
  FrameFree256(ctx, base, pcr_block, lengths);
  FrameFree256(ctx, base, pcr_block, factors);
  ProfileMark(base, pcr_block, 0x820EB654u);
  ctx.r1.u32 = caller_sp;
}

struct DistanceVerify {
  std::atomic<uint64_t> calls{0}, positions{0}, different{0};
  std::atomic<int64_t> last{0};
} g_dist_verify;
}  // namespace
#endif

REX_HOOK_RAW(sub_832B8230) {
#if defined(__aarch64__)
  static std::atomic<int64_t> mode_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t mode = int32_t(rex::LatchedInt(mode_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_native_distance_solve)); }));
  if (mode == 1) {
    NativeDistanceSolve(ctx, base);
    return;
  }
  if (mode == 2) {
    const uint32_t count = L32(base, ctx.r3.u32 + 20), rec0 = L32(base, ctx.r3.u32 + 16), pos = ctx.r4.u32;
    if (count == 0 || count > 4096) {
      __imp__sub_832B8230(ctx, base);
      return;
    }
    uint32_t top = 0;
    for (uint32_t b = 0; b < count; ++b)
      for (uint32_t i = 0; i < 32; ++i) top = std::max<uint32_t>(top, L16(base, rec0 + 256 * b + 192 + 2 * i));
    const uint32_t bytes = (top + 1) * 16, at = pos & ~0xFu;
    thread_local std::vector<uint8_t> before, theirs;
    before.assign(Host(base, at), Host(base, at) + bytes);
    const PPCContext saved = ctx;
    __imp__sub_832B8230(ctx, base);
    const PPCContext after = ctx;
    theirs.assign(Host(base, at), Host(base, at) + bytes);
    std::memcpy(Host(base, at), before.data(), bytes);
    ctx = saved;
    NativeDistanceSolve(ctx, base);
    if (std::memcmp(Host(base, at), theirs.data(), bytes) != 0) {
      for (uint32_t p = 0; p < bytes; p += 16) {
        if (std::memcmp(Host(base, at + p), theirs.data() + p, 16) == 0) continue;
        if (g_dist_verify.different.fetch_add(1, std::memory_order_relaxed) < 8) {
          uint32_t n[4], t[4];
          std::memcpy(n, Host(base, at + p), 16);
          std::memcpy(t, theirs.data() + p, 16);
          REXLOG_WARN("[native dist] verify: particle {} of {} at {:08X} differs: native {:08X} {:08X} {:08X} {:08X} | "
                      "recompiled {:08X} {:08X} {:08X} {:08X}",
                      p / 16, top + 1, at + p, __builtin_bswap32(n[0]), __builtin_bswap32(n[1]),
                      __builtin_bswap32(n[2]), __builtin_bswap32(n[3]), __builtin_bswap32(t[0]),
                      __builtin_bswap32(t[1]), __builtin_bswap32(t[2]), __builtin_bswap32(t[3]));
        }
      }
      std::memcpy(Host(base, at), theirs.data(), bytes);  // the recompiled function's positions stand
    }
    ctx = after;
    g_dist_verify.calls.fetch_add(1, std::memory_order_relaxed);
    g_dist_verify.positions.fetch_add(top + 1, std::memory_order_relaxed);
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = g_dist_verify.last.load(std::memory_order_relaxed);
    if (last == 0) g_dist_verify.last.compare_exchange_strong(last, now);
    else if (now - last >= 10 && g_dist_verify.last.compare_exchange_strong(last, now))
      REXLOG_INFO("[native dist] verify: {} calls, {} particle positions compared, {} different",
                  g_dist_verify.calls.load(), g_dist_verify.positions.load(), g_dist_verify.different.load());
    return;
  }
#endif
  __imp__sub_832B8230(ctx, base);
}

// ---- The spatial tree's node collapse, guarded (sub_82FB12D8; ds2-nx 2026-12-01, the Lite crashes of 11-29 and 12-01).
//
// sub_82FB12D8(node): for each of its four children (node + 48 .. + 60) that is set: the child's destructor (its
// vtable's slot 0, r4 = 0), then the node's allocator (L32(node + 16), read before the destructor as the original)
// frees it (its vtable's slot 52, r4 = the child), and the child pointer is cleared; then node + 196 (has children)
// is cleared. Both Lite crashes were here on the main thread (the update task): a child already freed or overwritten,
// its vtable word garbage (11-29: the read of the vtable faulted; 12-01: a call to 0x00411382). The cause is not
// known yet (a race or a double collapse on the tree; docs/linux-build.md, 2026-12-01).
// ds2_tree_collapse_guard (on): the same calls in the same order, but a child whose vtable or destructor is not in
// the game's image is not destroyed nor freed (its pointer cleared, the rest as the original), and the first ones are
// logged with the node's state: no crash there, at worst a leak of what that child was.
REXCVAR_DEFINE_BOOL(ds2_tree_collapse_guard, true, "DS2/CPU",
                    "The spatial tree's node collapse (sub_82FB12D8): a child whose vtable is not the game's is left "
                    "alone (logged) instead of called (the Lite crashes of 2026-11-29 and 12-01)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82FB12D8);

namespace {
inline bool InImage(uint32_t a) { return a - kImageBase < kImageSize; }
inline bool InCode(uint32_t a) { return a - kCodeBase < kCodeSize; }
// A heap object's address as the game's allocators hand them out (the virtual heap, the physical one), aligned: only
// such an address is read (a garbage one may be unmapped: the 11-29 crash was that read).
inline bool HeapObject(uint32_t a) {
  return (a & 3) == 0 && ((a >= 0x40000000u && a < 0x80000000u) || (a >= 0xA0000000u && a < 0xE0000000u));
}
std::atomic<uint32_t> g_collapse_bad{0};
}  // namespace

REX_HOOK_RAW(sub_82FB12D8) {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) {
    return bool(REXCVAR_GET(ds2_tree_collapse_guard));
  });
  if (!on) {
    __imp__sub_82FB12D8(ctx, base);
    return;
  }
  const uint32_t node = ctx.r3.u32;
  const uint32_t caller_sp = ctx.r1.u32, sp = caller_sp - 144;
  S32(base, sp, caller_sp);  // the back chain (stwu)
  ctx.r1.u32 = sp;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t slot = node + 48 + 4 * i;
    const uint32_t child = L32(base, slot);
    if (child == 0) continue;
    const uint32_t alloc = L32(base, node + 16);
    const uint32_t vt = HeapObject(child) ? L32(base, child) : 0;
    const uint32_t dtor = InImage(vt) ? L32(base, vt) : 0;
    if (!InImage(vt) || !InCode(dtor)) {
      const uint32_t n = g_collapse_bad.fetch_add(1, std::memory_order_relaxed);
      if (n < 16)
        REXLOG_WARN("[tree guard] node {:08X} child {} = {:08X}: vtable {:08X}, destructor {:08X}: not the game's, "
                    "left alone (#{}); node: alloc {:08X}, +24 {:08X}, children {:08X} {:08X} {:08X} {:08X}, "
                    "objects {:08X}..{:08X}, has children {}",
                    node, i, child, vt, dtor, n + 1, alloc, L32(base, node + 24), L32(base, node + 48),
                    L32(base, node + 52), L32(base, node + 56), L32(base, node + 60), L32(base, node + 32),
                    L32(base, node + 36), L8(base, node + 196));
      S32(base, slot, 0);
      continue;
    }
    ctx.r4.u64 = 0;
    ctx.r3.u64 = child;
    CallIndirect(ctx, base, dtor);
    const uint32_t alloc_vt = HeapObject(alloc) ? L32(base, alloc) : 0;
    const uint32_t free_fn = InImage(alloc_vt) ? L32(base, alloc_vt + 52) : 0;
    if (!InCode(free_fn)) {
      if (g_collapse_bad.fetch_add(1, std::memory_order_relaxed) < 16)
        REXLOG_WARN("[tree guard] node {:08X} child {} = {:08X}: its allocator {:08X} (vtable {:08X}, free {:08X}) "
                    "is not the game's: the child destroyed, not freed",
                    node, i, child, alloc, alloc_vt, free_fn);
      S32(base, slot, 0);
      continue;
    }
    ctx.r4.u64 = child;
    ctx.r3.u64 = alloc;
    CallIndirect(ctx, base, free_fn);
    S32(base, slot, 0);
  }
  S8(base, node + 196, 0);
  ctx.r1.u32 = caller_sp;
}
