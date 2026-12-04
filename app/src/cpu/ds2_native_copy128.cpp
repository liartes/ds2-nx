// Dark Souls II: the game's 128-byte block copy in native code (ds2-nx, 2026-11-23, the CPU study's lead 2).
//
// sub_829C7CD0 (r3 = dst, r4 = src, r5 = n) copies n bytes in 128-byte blocks: while 1,024 or more are left, eight
// blocks loaded (lvx128: each load at its address rounded down to 16) then stored (stvlx128), with dcbt / dcbf; then
// block by block while n > 0 (cmplwi: n is taken as unsigned). It is on the main thread in the long frames of the
// console profile (docs/cpu-study-2026-11-23.md: under the resource streaming, sub_826A4620 -> ... -> sub_826D9558)
// and about 1 % of the main thread over a session; the recompiled form is 128 vector loads and stores with byte swaps a
// kilobyte.
//
// What the original does that matters here:
//   * src is read rounded down to 16 bytes (lvx ignores the low four bits, and the steps are multiples of 16);
//   * dst must be 16-byte aligned for stvlx to store whole vectors; n must be a non-zero multiple of 128 (n = 0 or a
//     remainder makes the block loop run on through a wrapped count): the native version declines anything else, and
//     overlapping ranges (eight blocks are loaded before they are stored);
//   * dcbt / dcbf are cache hints / flushes with no effect on the memory's contents;
//   * it returns r3 = dst + n, r4 = src + n, r5 = 0 and leaves r6-r12 = 16, 32, ... 112 (set again here; its callers
//     keep nothing in them, and it is not in the non-argument keep list).
//
// ds2_native_copy128: 0 = the recompiled code; 1 = native (default); 2 = verify (the source copied aside, the original
// run, its destination compared).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>

REXCVAR_DEFINE_INT32(ds2_native_copy128, 1, "DS2/CPU",
                     "The game's 128-byte block copy (sub_829C7CD0, VMX lvx/stvlx with dcbf): 0 = recompiled code, 1 = "
                     "native (memcpy; unaligned, partial or overlapping copies left to the original), 2 = verify")
    .range(0, 2);

REX_EXTERN(__imp__sub_829C7CD0);

namespace {

inline uint8_t* Host(uint8_t* base, uint32_t address) {
#if REX_PLATFORM_WIN32
  return base + address + (address >= 0xE0000000u ? 0x1000u : 0u);
#else
  return base + address;
#endif
}

inline bool Takes(uint32_t dst, uint32_t src, uint32_t n) {
  if (n == 0 || (n & 127u) != 0 || (dst & 15u) != 0) return false;
  const uint64_t d = dst, s = src;
  if (d + n > 0x100000000ull || s + n > 0x100000000ull) return false;
  if (d < s + n && s < d + n) return false;
  if ((d < 0xE0000000u) != (d + n <= 0xE0000000u) || (s < 0xE0000000u) != (s + n <= 0xE0000000u)) return false;
  return true;
}

struct Verify {
  std::atomic<uint64_t> calls{0}, bytes{0}, mismatches{0}, declined{0};
  std::atomic<int64_t> last_report{0};
};
Verify g_verify;

void Report() {
  const int64_t now =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_verify.last_report.load(std::memory_order_relaxed);
  if (now - last >= 10 && g_verify.last_report.compare_exchange_strong(last, now))
    REXLOG_INFO("[copy128] verify: {} calls, {} bytes, {} different, {} left to the original", g_verify.calls.load(),
                g_verify.bytes.load(), g_verify.mismatches.load(), g_verify.declined.load());
}

}  // namespace

REX_HOOK_RAW(sub_829C7CD0) {
  const int32_t mode = REXCVAR_GET(ds2_native_copy128);
  const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, n = ctx.r5.u32;
  const uint32_t from = src & ~15u;
  if (mode == 0 || !Takes(dst, from, n)) {
    if (mode == 2) g_verify.declined.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_829C7CD0(ctx, base);
    return;
  }
  if (mode == 2) {
    thread_local std::vector<uint8_t> copy;
    copy.assign(Host(base, from), Host(base, from) + n);
    __imp__sub_829C7CD0(ctx, base);
    g_verify.calls.fetch_add(1, std::memory_order_relaxed);
    g_verify.bytes.fetch_add(n, std::memory_order_relaxed);
    if (std::memcmp(Host(base, dst), copy.data(), n) != 0 &&
        g_verify.mismatches.fetch_add(1, std::memory_order_relaxed) < 8)
      REXLOG_WARN("[copy128] verify: {} bytes {:#010x} -> {:#010x}: the original's destination is not the source", n,
                  src, dst);
    if (ctx.r3.u32 != dst + n || ctx.r4.u32 != src + n || ctx.r5.u32 != 0)
      REXLOG_WARN("[copy128] verify: r3 r4 r5 came back {:#x} {:#x} {:#x}", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
    Report();
    return;
  }
  std::memcpy(Host(base, dst), Host(base, from), n);
  ctx.r3.u64 = dst + n;
  ctx.r4.u64 = uint32_t(src + n);
  ctx.r5.u64 = 0;
  ctx.r6.u64 = 16;
  ctx.r7.u64 = 32;
  ctx.r8.u64 = 48;
  ctx.r9.u64 = 64;
  ctx.r10.u64 = 80;
  ctx.r11.u64 = 96;
  ctx.r12.u64 = 112;
}
