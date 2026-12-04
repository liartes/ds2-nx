// Dark Souls II: localized copies of hot guest functions (ds2-nx, 2026-12-01, lead 21's Havok functions).
//
// A localized copy (tools/localize_native.py) is the recompiled function's own C++ with its guest registers in C++
// locals: loaded from ctx at the entry, written back at every return and synced with ctx only around the calls that
// can reach them. Its small leaf helpers are inlined into it (tools/localize_inline.py): their calls become their
// bodies, the registers shared through the caller's locals, so a loop that called them keeps its vectors in host
// registers instead of the PPCContext. The same operations as the generated code, by construction. The copies in
// hot/ are snapshots of the generated code: tools/linux/hot_localize.sh makes them again after a codegen change.
//
//   1  sub_82CA2258 (0.8 % of the main thread's own time, f2-1124): a Havok loop of 1,124 VMX operations that called
//      four vector helpers (sub_8319E408 / sub_8319E3D0 / sub_8319B408 / sub_8319D930) seven times an iteration:
//      all inlined, the loop has no call left.
//   2  sub_82C97B00 (0.65 %): Havok, 45 registers, 16 calls (virtual ones, the frame allocator); sub_831DCA38 inlined.
//   4  sub_832451E0 (0.5 %): Havok, recursive, 41 registers, 11 calls.
//   8  sub_8324F4C8 (0.5 %): Havok, recursive, 39 registers, 13 calls; sub_832160F0 (a promoted virtual call) inlined.
//  16  sub_832775B8 (1.2 %): Havok, 25 registers, 7 calls; sub_82C9D650 (a promoted virtual call) inlined.
//
// ds2_localized_hot: a bit per function; 0 = all recompiled.

#include "ds2_pch.h"
#include <rex/latched_switch.h>

#include <rex/cvar.h>
#include <rex/hook.h>

REXCVAR_DEFINE_INT32(ds2_localized_hot, 0, "DS2/CPU",
                     "Localized copies of hot guest functions (a bit each: 1 = sub_82CA2258, 2 = sub_82C97B00, 4 = "
                     "sub_832451E0, 8 = sub_8324F4C8, 16 = sub_832775B8); 0 = recompiled")
    .range(0, 31)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#include "cpu/hot/n_82CA2258.h"
#include "cpu/hot/n_82C97B00.h"
#include "cpu/hot/n_832451E0.h"
#include "cpu/hot/n_8324F4C8.h"
#include "cpu/hot/n_832775B8.h"

namespace {
int32_t Mask() {
  static std::atomic<int64_t> mask_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t mask = int32_t(rex::LatchedInt(mask_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_localized_hot)); }));
  return mask;
}
}  // namespace

REX_EXTERN(__imp__sub_82CA2258);
REX_HOOK_RAW(sub_82CA2258) {
  if (Mask() & 1) {
    ds2::hot::n_82CA2258::Native(ctx, base);
    return;
  }
  __imp__sub_82CA2258(ctx, base);
}

REX_EXTERN(__imp__sub_82C97B00);
REX_HOOK_RAW(sub_82C97B00) {
  if (Mask() & 2) {
    ds2::hot::n_82C97B00::Native(ctx, base);
    return;
  }
  __imp__sub_82C97B00(ctx, base);
}

REX_EXTERN(__imp__sub_832451E0);
REX_HOOK_RAW(sub_832451E0) {
  if (Mask() & 4) {
    ds2::hot::n_832451E0::Native(ctx, base);
    return;
  }
  __imp__sub_832451E0(ctx, base);
}

REX_EXTERN(__imp__sub_8324F4C8);
REX_HOOK_RAW(sub_8324F4C8) {
  if (Mask() & 8) {
    ds2::hot::n_8324F4C8::Native(ctx, base);
    return;
  }
  __imp__sub_8324F4C8(ctx, base);
}

REX_EXTERN(__imp__sub_832775B8);
REX_HOOK_RAW(sub_832775B8) {
  if (Mask() & 16) {
    ds2::hot::n_832775B8::Native(ctx, base);
    return;
  }
  __imp__sub_832775B8(ctx, base);
}
