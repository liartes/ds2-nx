// ds2-nx (2026-12-02, the CPU studies' lead 10): the game's critical sections entered and left in the generated code
// when nothing is in the way; tools/inline_critsec.py puts these macros at the 313 call sites of the two exports.
//
// The free enter (lock_count -1 -> 0, then the owner and a recursion of 1) and the last leave with no waiter (the owner
// and the recursion cleared, then 0 -> -1) are what RtlEnterCriticalSection_raw / RtlLeaveCriticalSection_raw
// (xboxkrnl_rtl.cpp) do in those cases, without the call, the latched settings and the census's two thread-local stores.
// Everything else (recursion, a held lock, a waiter) is the export's, from the state it would have found. The orders
// are the lock's: acquire to take, release to give back (the 360's own isync / lwsync), as kernel_critsec_acq_rel.
// X_RTL_CRITICAL_SECTION: lock_count +16 (host order), recursion_count +20, owning_thread +24 (big-endian); the owner is
// the PCR's (r13) PRCB's current thread, +256 (static_asserts in xboxkrnl_rtl.cpp).
#pragma once

DECLARE_REX_FUNC(__imp__RtlEnterCriticalSection);
DECLARE_REX_FUNC(__imp__RtlLeaveCriticalSection);

#if defined(__SWITCH__) && !defined(DS2_NO_INLINE_CRITSEC)

[[gnu::always_inline]] inline void Ds2CsEnter(PPCContext& ctx, uint8_t* base) {
  uint8_t* cs = REX_RAW_ADDR(ctx.r3.u32);
  auto* lock = reinterpret_cast<int32_t*>(cs + 16);
  int32_t free_lock = -1;
  if (__builtin_expect(__atomic_load_n(lock, __ATOMIC_RELAXED) == -1 &&
                           __atomic_compare_exchange_n(lock, &free_lock, 0, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED),
                       1)) {
    *reinterpret_cast<volatile uint32_t*>(cs + 24) =
        *reinterpret_cast<const volatile uint32_t*>(REX_RAW_ADDR(ctx.r13.u32 + 256));
    *reinterpret_cast<volatile uint32_t*>(cs + 20) = 0x01000000u;
    asm volatile("" ::: "memory");
    return;
  }
  __imp__RtlEnterCriticalSection(ctx, base);
}

[[gnu::always_inline]] inline void Ds2CsLeave(PPCContext& ctx, uint8_t* base) {
  asm volatile("" ::: "memory");
  uint8_t* cs = REX_RAW_ADDR(ctx.r3.u32);
  auto* lock = reinterpret_cast<int32_t*>(cs + 16);
  auto* recursion = reinterpret_cast<volatile uint32_t*>(cs + 20);
  auto* owner = reinterpret_cast<volatile uint32_t*>(cs + 24);
  if (__builtin_expect(*recursion == 0x01000000u && __atomic_load_n(lock, __ATOMIC_RELAXED) == 0, 1)) {
    const uint32_t mine = *owner;
    *recursion = 0;
    *owner = 0;
    int32_t held = 0;
    if (__builtin_expect(__atomic_compare_exchange_n(lock, &held, -1, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED), 1))
      return;
    // A waiter came in between: the lock is still ours, the fields back as they were, and the export wakes it.
    *owner = mine;
    *recursion = 0x01000000u;
  }
  __imp__RtlLeaveCriticalSection(ctx, base);
}
#define DS2_CS_ENTER(ctx, base) Ds2CsEnter(ctx, base)
#define DS2_CS_LEAVE(ctx, base) Ds2CsLeave(ctx, base)

#else
#define DS2_CS_ENTER(ctx, base) __imp__RtlEnterCriticalSection(ctx, base)
#define DS2_CS_LEAVE(ctx, base) __imp__RtlLeaveCriticalSection(ctx, base)
#endif
