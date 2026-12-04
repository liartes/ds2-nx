// Dark Souls II: FMOD Ex's SFX reverb (sub_82902110) as native code (ds2-nx, 2026-11-20; ds2_native_reverb.h has what
// it computes and where it comes from). The FMOD mixer thread's largest function.
//
//   ds2_native_reverb = 0: the recompiled function. 1: the native form when it takes the block (else the original).
//   2: verify: every block run by both on the same memory (the object, its state and work vectors, the input and
//   output, the mono buffer and every delay line, saved before and put back between the two), every word compared;
//   the original's result kept; a "[reverb] verify" line every 10 s. Words that are NaN in both count as the same.
//   Rounding: this port's recompiled code keeps fadds / fmuls / fmadds in double between stores (no single rounding:
//   `ctx.f10.f64 = f29.f64 - f0.f64` for fsubs), the native form rounds each to single as the Xenon does (tw2de's
//   form). The two then differ by a few ulps that spread over the block (console run rv: every block). A word is
//   "different" (an error) only when it is an integer or denormal pattern (exponent 0: indices, positions, flags)
//   that differs, or a float off by more than 1e-4 relative and 1e-6 absolute (-120 dB of full scale); the rest is
//   counted as rounding, with the largest relative gap.
#include <atomic>
#include <rex/latched_switch.h>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

REXCVAR_DEFINE_INT32(ds2_native_reverb, 0, "DS2/CPU",
                     "FMOD's SFX reverb (sub_82902110): 0 = recompiled code, 1 = native, 2 = verify it against the "
                     "recompiled code")
    .range(0, 2);

#if defined(__aarch64__)
#include "ds2_native_reverb.h"

REX_EXTERN(__imp__sub_82902110);

namespace {

using ds2::native_reverb::LU;

struct Region {
  uint32_t ea, size;
  std::vector<uint8_t> before, original;
};

struct Verify {
  std::atomic<uint64_t> blocks{0}, words{0}, different{0}, nan_both{0}, declined{0}, bad_blocks{0}, rounding{0};
  std::atomic<uint32_t> worst_rel_bits{0};  // the largest relative gap of a rounding difference, as float bits
  std::atomic<int64_t> last_report{0};
  std::atomic<int> said{0};
} g_verify;

// What the function reads and writes, from the object's fields (ds2_native_reverb.h's names).
bool Regions(uint8_t *base, const PPCContext &ctx, std::vector<Region> &out) {
  const uint32_t self = ctx.r3.u32, in = ctx.r4.u32, o = ctx.r5.u32, len = ctx.r7.u32;
  const int32_t channels = ctx.r6.s32;
  if (channels < 1 || channels > 8 || len > 65536) return false;
  const auto add = [&](uint32_t ea, uint64_t size) {
    if (size == 0 || size > (8u << 20) || uint64_t(ea) + size > 0xE0000000ull) return false;
    out.push_back(Region{ea, uint32_t(size), {}, {}});
    return true;
  };
  bool ok = add(self, 1456) && add(LU(base, self + 500), 32) && add(LU(base, self + 504), 96) &&
            add(in, uint64_t(len) * channels * 4) && add(o, uint64_t(len) * channels * 4) &&
            add(LU(base, self + 4), uint64_t(len) * 4 + 16);
  ok = ok && add(LU(base, self + 1084), uint64_t(LU(base, self + 1216)) * 4 + 4);   // early reflections
  ok = ok && add(LU(base, self + 1396), uint64_t(LU(base, self + 1428)) * 4 + 4);   // all-pass 1
  ok = ok && add(LU(base, self + 1400), uint64_t(LU(base, self + 1432)) * 4 + 4);   // all-pass 2
  ok = ok && add(LU(base, self + 1296), uint64_t(LU(base, self + 1360)) * 4 + 4);   // the eight-tap line
  for (uint32_t i = 0; ok && i < 8; ++i)                                             // the late lines
    ok = add(LU(base, self + 724 + 4 * i), uint64_t(LU(base, self + 788 + 136 + 4 * i)) * 4 + 4);
  return ok;
}

void Report() {
  const int64_t now =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_verify.last_report.load(std::memory_order_relaxed);
  if (now - last >= 10 && g_verify.last_report.compare_exchange_strong(last, now))
  {
    const uint32_t wb = g_verify.worst_rel_bits.load();
    float worst;
    std::memcpy(&worst, &wb, 4);
    REXLOG_INFO("[reverb] verify: {} blocks, {} words compared, {} different in {} blocks, {} rounding differences "
                "(largest relative {:.3g}), {} NaN in both, {} left to the original",
                g_verify.blocks.load(), g_verify.words.load(), g_verify.different.load(), g_verify.bad_blocks.load(),
                g_verify.rounding.load(), worst, g_verify.nan_both.load(), g_verify.declined.load());
  }
}

void VerifyBlock(PPCContext &ctx, uint8_t *base) {
  std::vector<Region> regions;
  if (!Regions(base, ctx, regions)) {
    g_verify.declined.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_82902110(ctx, base);
    return;
  }
  const PPCContext entry = ctx;
  for (Region &r : regions) r.before.assign(base + r.ea, base + r.ea + r.size);
  __imp__sub_82902110(ctx, base);
  const PPCContext after = ctx;
  for (Region &r : regions) r.original.assign(base + r.ea, base + r.ea + r.size);
  for (auto it = regions.rbegin(); it != regions.rend(); ++it) std::memcpy(base + it->ea, it->before.data(), it->size);
  ctx = entry;
  ctx.fpscr.setcsr(ctx.fpscr.csr);  // the hardware mode back to the tracked one
  if (!ds2::native_reverb::Reverb(ctx, base)) {
    g_verify.declined.fetch_add(1, std::memory_order_relaxed);
  } else {
    uint64_t words = 0, diff = 0, nan = 0, rounding = 0;
    float worst = 0.0f;
    for (const Region &r : regions) {
      for (uint32_t k = 0; k + 4 <= r.size; k += 4) {
        uint32_t a, b;
        std::memcpy(&a, r.original.data() + k, 4);
        std::memcpy(&b, base + r.ea + k, 4);
        ++words;
        if (a == b) continue;
        a = __builtin_bswap32(a);
        b = __builtin_bswap32(b);
        if ((a & 0x7F800000u) == 0x7F800000u && (a & 0x7FFFFFu) && (b & 0x7F800000u) == 0x7F800000u &&
            (b & 0x7FFFFFu)) {
          ++nan;
          continue;
        }
        if ((a & 0x7F800000u) != 0 && (b & 0x7F800000u) != 0 && (a & 0x7F800000u) != 0x7F800000u &&
            (b & 0x7F800000u) != 0x7F800000u) {
          float fa, fb;
          std::memcpy(&fa, &a, 4);
          std::memcpy(&fb, &b, 4);
          const float gap = std::fabs(fa - fb), scale = std::fmax(std::fabs(fa), std::fabs(fb));
          if (gap <= 1e-4f * scale || gap <= 1e-6f) {
            ++rounding;
            if (scale > 1e-6f) worst = std::fmax(worst, gap / scale);
            continue;
          }
        }
        if (++diff <= 1 && g_verify.said.fetch_add(1) < 40)
          REXLOG_WARN("[reverb] verify: {:#010x} (region at {:#010x}+{}) original {:08X} native {:08X}; {} channels, "
                      "{} frames, {} lines",
                      r.ea + k, r.ea, k, a, b, entry.r6.s32, entry.r7.u32, LU(base, entry.r3.u32 + 720));
      }
    }
    g_verify.words.fetch_add(words, std::memory_order_relaxed);
    g_verify.nan_both.fetch_add(nan, std::memory_order_relaxed);
    g_verify.rounding.fetch_add(rounding, std::memory_order_relaxed);
    {
      uint32_t wb;
      std::memcpy(&wb, &worst, 4);  // positive floats order as their bits
      uint32_t cur = g_verify.worst_rel_bits.load(std::memory_order_relaxed);
      while (wb > cur && !g_verify.worst_rel_bits.compare_exchange_weak(cur, wb)) {
      }
    }
    if (diff) {
      g_verify.different.fetch_add(diff, std::memory_order_relaxed);
      g_verify.bad_blocks.fetch_add(1, std::memory_order_relaxed);
    }
  }
  // The original's result kept.
  for (const Region &r : regions) std::memcpy(base + r.ea, r.original.data(), r.size);
  ctx = after;
  ctx.fpscr.setcsr(ctx.fpscr.csr);
  g_verify.blocks.fetch_add(1, std::memory_order_relaxed);
  Report();
}

}  // namespace

REX_HOOK_RAW(sub_82902110) {
  static std::atomic<int64_t> mode_latch_{std::numeric_limits<int64_t>::min()};
  const int mode = int(rex::LatchedInt(mode_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_native_reverb)); }));
  if (mode == 1) {
    const int32_t channels = ctx.r6.s32;  // read before the call: the native form passes other arguments in r4-r6
    const uint32_t frames = ctx.r7.u32;
    if (ds2::native_reverb::Reverb(ctx, base)) {
      static std::atomic<bool> said{false};
      if (!said.exchange(true))
        REXLOG_INFO("[reverb] native: the first block has {} channels, {} frames", channels, frames);
      return;
    }
    static std::atomic<bool> refused{false};
    if (!refused.exchange(true))
      REXLOG_WARN("[reverb] a block left to the recompiled function (a shape the native form does not take; said once)");
  } else if (mode == 2) {
    VerifyBlock(ctx, base);
    return;
  }
  __imp__sub_82902110(ctx, base);
}
#endif
