// Dark Souls II: the game's CRT memcpy in native code (ds2-nx, 2026-11-19).
//
// sub_829C3438 is the XDK CRT's VMX memcpy (r3 = dst, r4 = src, r5 = n; returns r3 = dst): a byte head, 8- and 4-byte
// paths under 16 bytes, then lvx/vperm/stvx blocks of 16 and 128 bytes with dcbt prefetches and dcbzl zeroing the
// destination line 128 bytes ahead. It is the second hottest game function of the console stack profile
// (out/console/stk1: 2.1 % of the game threads' samples; 1,091 call sites). The recompiled form is a long chain of
// 16-byte loads, vperm emulation and stores with byte swaps; the host's memcpy does the same job.
//
// What the original does that matters here:
//   * all sizes and addresses are 32-bit (cmplwi, rlwinm), r3 comes back unchanged (mr r3,r26 / the saved r3);
//   * for ranges that do not overlap the memory effect is exactly memcpy's: the dcbzl lines lie inside the destination
//     and are written again by the copy (it zeroes the line at dst + 128 only while more than 256 bytes are left), and
//     the lvx that reads past src + n only fills bytes vperm throws away;
//   * for overlapping ranges the forward copy and the dcbzl zeroing can give something else than memmove: the native
//     version declines and the original runs;
//   * the byte tail loop subtracts a word of .data (0x8346B504, 1 in the image) from the count each byte: if it is
//     ever anything but 1 the native version declines.
// Registers: an assembly-style CRT routine, its callers keep nothing in r4-r12, ctr or the vector registers across
// it; the native writes none.
//
// ds2_native_memcpy: 0 = the recompiled code; 1 = native (default); 2 = verify: the source bytes are copied aside,
// the original runs and the destination is compared with them; a report every 10 s.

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

REXCVAR_DEFINE_INT32(ds2_native_memcpy, 1, "DS2/CPU",
                     "The game's CRT memcpy (sub_829C3438): 0 = recompiled code, 1 = native (the host's memcpy; "
                     "overlapping ranges left to the original), 2 = verify it against the recompiled code")
    .range(0, 2);

REX_EXTERN(__imp__sub_829C3438);

namespace {

constexpr uint32_t kTailStep = 0x8346B504;  // lis r10,-31929; lwz r10,-19196(r10)

// The generated code's REX_PHYS_HOST_OFFSET: the physical views above 0xE0000000 sit 4 KB higher on Windows.
inline uint8_t* Host(uint8_t* base, uint32_t address) {
#if REX_PLATFORM_WIN32
  return base + address + (address >= 0xE0000000u ? 0x1000u : 0u);
#else
  return base + address;
#endif
}

inline uint32_t Load32(uint8_t* base, uint32_t address) {
  uint32_t v;
  std::memcpy(&v, Host(base, address), 4);
  return __builtin_bswap32(v);
}

// The ranges the native version takes: no overlap, no wrap around 4 GB, not across the 0xE0000000 views.
inline bool Takes(uint32_t dst, uint32_t src, uint32_t n) {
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
    REXLOG_INFO("[memcpy] verify: {} calls, {} bytes, {} different, {} left to the original", g_verify.calls.load(),
                g_verify.bytes.load(), g_verify.mismatches.load(), g_verify.declined.load());
}

}  // namespace

REX_HOOK_RAW(sub_829C3438) {
  const int32_t mode = REXCVAR_GET(ds2_native_memcpy);
  const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, n = ctx.r5.u32;
  if (mode == 0) {
    __imp__sub_829C3438(ctx, base);
    return;
  }
  if (n == 0) return;  // every loop of the original is skipped
  if (!Takes(dst, src, n) || Load32(base, kTailStep) != 1) {
    if (mode == 2) g_verify.declined.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_829C3438(ctx, base);
    return;
  }
  if (mode == 2) {
    thread_local std::vector<uint8_t> copy;
    copy.assign(Host(base, src), Host(base, src) + n);
    __imp__sub_829C3438(ctx, base);
    g_verify.calls.fetch_add(1, std::memory_order_relaxed);
    g_verify.bytes.fetch_add(n, std::memory_order_relaxed);
    if (std::memcmp(Host(base, dst), copy.data(), n) != 0 &&
        g_verify.mismatches.fetch_add(1, std::memory_order_relaxed) < 8)
      REXLOG_WARN("[memcpy] verify: {} bytes {:#010x} -> {:#010x}: the original's destination is not the source",
                  n, src, dst);
    if (ctx.r3.u32 != dst) REXLOG_WARN("[memcpy] verify: r3 came back {:#010x}, not {:#010x}", ctx.r3.u32, dst);
    Report();
    return;
  }
  std::memcpy(Host(base, dst), Host(base, src), n);
}
