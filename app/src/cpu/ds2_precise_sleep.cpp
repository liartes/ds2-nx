// Dark Souls II: the game's microsecond sleep (sub_826D3D18) at the microsecond (ds2-nx, 2026-11-20).
//
// sub_826D3D18(r3 = microseconds) rounds up to whole milliseconds and calls SleepEx(ms, FALSE) (sub_829C5C28): a
// request for 100 us sleeps 1 ms. Its 11 call sites ask for 100 us (3), 300 us, 1000 us (2), 16666 us (3) and 0. The
// one that matters is the wait before Swap (sub_83022188): while the device's swaps issued minus swaps retired
// (sub_829EB1F0, device +16968 - +16976) is 1 or more, Sleep 100 us. On the console (out/console/stk5, 480p fixed,
// stack sampling) the main thread was asleep there 7.8 % of its time, ~1.6 ms a frame, in steps of a whole
// millisecond after the frame it waited for had already gone.
//
// Off by default: no gain on the console (ps1 against rk / rk2, docs/linux-build.md).
// ds2_precise_sleep = true: the host sleeps the microseconds asked for (non-alertable, as SleepEx(.., FALSE); 0 or
// less returns at once, as the original). false: the game's function.
#include <chrono>
#include <rex/latched_switch.h>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/ppc.h>
#include <rex/thread.h>

REXCVAR_DEFINE_BOOL(ds2_precise_sleep, false, "DS2/CPU",
                    "The game's microsecond sleep (sub_826D3D18) at the microsecond instead of rounded up to whole "
                    "milliseconds (its wait before Swap polls every 100 us, not every 1 ms)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_826D3D18);

REX_HOOK_RAW(sub_826D3D18) {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_precise_sleep)); });
  if (!on) {
    __imp__sub_826D3D18(ctx, base);
    return;
  }
  const int32_t us = ctx.r3.s32;
  if (us > 0)
    rex::thread::Sleep(std::chrono::microseconds(us));
  ctx.r3.u64 = 0;  // SleepEx's result for a sleep that ran out
}
