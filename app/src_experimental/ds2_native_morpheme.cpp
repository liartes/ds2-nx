// Dark Souls II: morpheme's network walk and attribute lookup in native code (ds2-nx, 2026-12-02; the CPU study of
// 2026-11-24's lead 15, the profile pf2-1201: forest bonfire, Erista).
//
// NaturalMotion's morpheme updates each character's animation network every frame, on the main thread and the three
// MtTaskWorkers. Most of it is flat code; what stands out:
//
//   1  sub_82DDD3A8(net, node id): the walk that ages every node's attribute data (2.6 % of the workers' running
//      samples, 0.7 % of the main thread's, a third of them on the first touch of an attribute). A node's bin is 24 bytes
//      at L32(net + 12) + id * 24: the attribute list's head at +4, the frame it was aged at +8, a word cleared at
//      +12. Each attribute's 16-bit lifespan (+32, 65535 = for ever) goes down by one; at 0 its data are released
//      (sub_82DEACF8), it is unlinked and given back to its allocator (+28, method 2). Then the node's children
//      (definition at L32(L32(net + 16) + id * 4): ids at +4, their number at +10). Native: the same loads, stores and
//      calls in the same order, the children's bins, definitions and first attributes asked for ahead.
//   2  sub_82DDDC70(net, request): the attribute a node asks for (1.3 % / 0.8 %; 72 call sites): the node's list searched
//      (sub_8265EFF0), then the node's own function for it (sub_82DDCCE0), then the definition's table (sub_826605D8).
//      Native: both searches inline and in registers.
//   4  sub_82DE05D0(net, ...): a network's update (0.9 % / 0.3 %, 40-60 % of it on one byte a node): the nodes it and the
//      walk are about to touch asked for at the start, then the recompiled code.
//
// ds2_native_morpheme: a bit each; 8 = bit 2's answers checked against the two recompiled searches (pure reads).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/latched_switch.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>

REXCVAR_DEFINE_INT32(ds2_native_morpheme, 0, "DS2/CPU",
                     "morpheme's animation networks in native code, a bit each: 1 = the walk that ages the nodes' "
                     "attributes (prefetches), 2 = the attribute lookup, 4 = a network's nodes prefetched at its "
                     "update's start, 8 = bit 2 checked against the recompiled searches; 0 = the recompiled code")
    .range(0, 15)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82DDD3A8);
REX_EXTERN(__imp__sub_82DDDC70);
REX_EXTERN(__imp__sub_82DE05D0);
REX_EXTERN(sub_82DEACF8);
REX_EXTERN(sub_82DDCCE0);
REX_EXTERN(sub_8265EFF0);
REX_EXTERN(sub_826605D8);

namespace {
// The generated code's REX_PHYS_HOST_OFFSET is 0 on the Switch; elsewhere the physical views sit 4 KB higher.
inline uint8_t* Host(uint8_t* base, uint32_t address) {
#if defined(_WIN32)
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
inline uint32_t L16(uint8_t* base, uint32_t address) {
  uint16_t v;
  std::memcpy(&v, Host(base, address), 2);
  return __builtin_bswap16(v);
}
inline uint32_t L8(uint8_t* base, uint32_t address) { return *Host(base, address); }
inline void S32(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(Host(base, address), &value, 4);
}
inline void S16(uint8_t* base, uint32_t address, uint32_t value) {
  const uint16_t v = __builtin_bswap16(uint16_t(value));
  std::memcpy(Host(base, address), &v, 2);
}
inline void Prefetch(uint8_t* base, uint32_t address) { __builtin_prefetch(Host(base, address), 1, 3); }

// The indirect call of the generated code (REX_CALL_INDIRECT_FUNC, ds2_pch.h), as ds2_native_hot.cpp's, through the
// dispatcher only: an attribute's end of life is rare.
inline void CallIndirect(PPCContext& ctx, uint8_t* base, uint32_t target) {
  ctx.last_indirect_target = target;
  rex::runtime::ResolveIndirectFunction(target)(ctx, base);
}

int Bits() {
  static std::atomic<int> latched{-1};
  const int v = latched.load(std::memory_order_relaxed);
  if (__builtin_expect(v >= 0, 1)) return v;
  const int now = REXCVAR_GET(ds2_native_morpheme);
  latched.store(now, std::memory_order_relaxed);
  REXLOG_INFO("[native morpheme] bits {}", now);
  return now;
}

void AgeNode(PPCContext& ctx, uint8_t* base, uint32_t net, uint32_t id) {
  const uint32_t bin = L32(base, net + 12) + id * 24;
  const uint32_t frame = L32(base, net + 20);
  if (L32(base, bin + 8) == frame) return;
  S32(base, bin + 12, 0);
  uint32_t link = bin + 4;
  for (uint32_t attribute = L32(base, link); attribute != 0; attribute = L32(base, link)) {
    if (const uint32_t next = L32(base, attribute)) Prefetch(base, next + 32);
    const uint32_t life = L16(base, attribute + 32);
    if (life != 0xFFFF) {
      S16(base, attribute + 32, life - 1);
      if (((life - 1) & 0xFFFF) == 0) {
        ctx.r3.u64 = attribute;
        sub_82DEACF8(ctx, base);
        const uint32_t dead = L32(base, link);
        S32(base, link, L32(base, dead));
        const uint32_t allocator = L32(base, dead + 28);
        const uint32_t fn = L32(base, L32(base, allocator) + 8);
        ctx.r3.u64 = allocator;
        ctx.r4.u64 = dead;
        CallIndirect(ctx, base, fn);
        continue;
      }
    }
    link = attribute;
  }
  S32(base, bin + 8, frame);

  uint32_t node = L32(base, L32(base, net + 16) + id * 4);
  uint32_t count = L16(base, node + 10);
  if (count == 0) return;
  {
    // The children's bins and definitions: their lines overlap instead of following one another.
    const uint32_t bins = L32(base, net + 12), table = L32(base, net + 16), ids = L32(base, node + 4);
    const uint32_t ahead = count < 16 ? count : 16;
    for (uint32_t i = 0; i < ahead; ++i) {
      const uint32_t child = L16(base, ids + i * 2);
      Prefetch(base, bins + child * 24 + 8);
      Prefetch(base, L32(base, table + child * 4));
    }
  }
  uint32_t i = 0;
  do {
    const uint32_t ids = L32(base, node + 4);
    if (i + 1 < count) {  // the next child's first attribute
      const uint32_t first = L32(base, L32(base, net + 12) + L16(base, ids + i * 2 + 2) * 24 + 4);
      if (first) Prefetch(base, first + 32);
    }
    AgeNode(ctx, base, net, L16(base, ids + i * 2));
    node = L32(base, L32(base, net + 16) + id * 4);  // read again, as the original does after the call
    count = L16(base, node + 10);
    ++i;
  } while (i < count);
}

// sub_8265EFF0(bin, semantic, owner, frame, instance): the first attribute of the bin's list that answers, or 0.
inline uint32_t FindAttribute(uint8_t* base, uint32_t bin, uint32_t semantic, uint32_t owner, uint32_t valid,
                              uint32_t instance) {
  for (uint32_t a = L32(base, bin + 4); a != 0; a = L32(base, a)) {
    if (L16(base, a + 20) != semantic) continue;
    if (owner != 0xFFFF) {
      const uint32_t o = L16(base, a + 18);
      if (o != owner && o != 0xFFFF) continue;
    }
    const uint32_t v = L32(base, a + 24);
    if (v != valid && v != 0xFFFFFFFFu && valid != 0xFFFFFFFDu) continue;
    const uint32_t n = L16(base, a + 22);
    if (n == instance || n == 0xFFFF || instance == 0xFFFF) return a;
  }
  return 0;
}

// sub_826605D8(definitions, semantic, id, instance): the definition table's entry, or 0.
inline uint32_t FindDefinition(uint8_t* base, uint32_t definitions, uint32_t semantic, uint32_t id, uint32_t instance) {
  const uint32_t node = L32(base, L32(base, definitions + 84) + id * 4);
  const uint32_t map = L32(base, node + 68);
  const uint32_t first = L8(base, L32(base, map + 8) + semantic);
  if (first == 255) return 0;
  const uint32_t index = L8(base, map + 4) * instance + first;
  if (index == 255) return 0;
  return L32(base, node + 32) + index * 12;
}

std::atomic<uint64_t> g_checked{0}, g_different{0};
std::atomic<int64_t> g_last{0};
void Check(uint32_t native, uint32_t recompiled, const char* what) {
  g_checked.fetch_add(1, std::memory_order_relaxed);
  if (native != recompiled && g_different.fetch_add(1, std::memory_order_relaxed) < 8)
    REXLOG_WARN("[native morpheme] verify: {} differs: {:08X} / {:08X}", what, native, recompiled);
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_last.load(std::memory_order_relaxed);
  if (last == 0) g_last.compare_exchange_strong(last, now);
  else if (now - last >= 10 && g_last.compare_exchange_strong(last, now))
    REXLOG_WARN("[native morpheme] verify: {} lookups compared, {} different", g_checked.load(), g_different.load());
}
}  // namespace

REX_HOOK_RAW(sub_82DDD3A8) {
  if (!(Bits() & 1)) {
    __imp__sub_82DDD3A8(ctx, base);
    return;
  }
  // One frame for the whole walk: the guest functions called write below r1 only.
  const uint32_t net = ctx.r3.u32, id = ctx.r4.u32 & 0xFFFF;
  ctx.r1.u32 -= 256;
  AgeNode(ctx, base, net, id);
  ctx.r1.u32 += 256;
}

REX_HOOK_RAW(sub_82DDDC70) {
  const int bits = Bits();
  if (!(bits & 2)) {
    __imp__sub_82DDDC70(ctx, base);
    return;
  }
  const uint32_t net = ctx.r3.u32, request = ctx.r4.u32;
  const uint32_t id = L16(base, request), owner = L16(base, request + 2), semantic = L16(base, request + 4),
                 instance = L16(base, request + 6), valid = L32(base, request + 8);
  const uint32_t bin = L32(base, net + 12) + id * 24;
  const uint32_t found = FindAttribute(base, bin, semantic, owner, valid, instance);
  if (bits & 8) [[unlikely]] {
    ctx.r3.u64 = bin;
    ctx.r4.u64 = semantic;
    ctx.r5.u64 = owner;
    ctx.r6.u64 = valid;
    ctx.r7.u64 = instance;
    sub_8265EFF0(ctx, base);
    Check(found, ctx.r3.u32, "the attribute");
  }
  uint32_t from = found + 4;
  if (found == 0) {
    const uint32_t definitions = L32(base, net);
    const uint32_t node = L32(base, L32(base, definitions + 84) + id * 4);
    if (L32(base, L32(base, node + 40) + semantic * 4) != 0) {
      ctx.r1.u32 -= 144;
      ctx.r3.u64 = net;
      ctx.r4.u64 = request;
      sub_82DDCCE0(ctx, base);
      ctx.r1.u32 += 144;
      ctx.r3.u64 = 1;
      return;
    }
    from = FindDefinition(base, definitions, semantic, id, instance == 0xFFFF ? 0 : instance);
    if (bits & 8) [[unlikely]] {
      ctx.r3.u64 = definitions;
      ctx.r4.u64 = semantic;
      ctx.r5.u64 = id;
      ctx.r6.u64 = instance == 0xFFFF ? 0 : instance;
      sub_826605D8(ctx, base);
      Check(from, ctx.r3.u32, "the definition");
    }
  }
  S32(base, request + 20, L32(base, from));
  S32(base, request + 24, L32(base, from + 4));
  S32(base, request + 28, L32(base, from + 8));
  ctx.r3.u64 = 1;
}

REX_HOOK_RAW(sub_82DE05D0) {
  if (Bits() & 4) {
    const uint32_t net = ctx.r3.u32;
    const uint32_t list = L32(base, L32(base, net) + 104), table = L32(base, net + 16);
    const uint32_t count = L32(base, list), ids = L32(base, list + 4);
    const uint32_t ahead = count < 256 ? count : 256;
    for (uint32_t i = 0; i < ahead; ++i)
      if (const uint32_t node = L32(base, table + L16(base, ids + i * 2) * 4)) Prefetch(base, node);
  }
  __imp__sub_82DE05D0(ctx, base);
}
