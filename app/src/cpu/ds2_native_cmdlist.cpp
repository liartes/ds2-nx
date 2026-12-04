// Dark Souls II: the render command list interpreter in native code (ds2-nx, 2026-11-23, the CPU study's lead 13).
//
// sub_82F42028(r3 = the context, r4 = the list) replays a list of packed render command records on the game's
// DrawCommandThread (from sub_82F421F8, sub_82F03A70, sub_82F30258, sub_82F4E288): the main thread writes the records
// (sub_82F41xxx), this one calls a handler per record (sub_82F42608 sets a texture, ...). The console profile
// (docs/cpu-study-2026-11-23.md) found the loop, inlined in sub_82F421F8, at ~10 % of the DrawCommandThread: per
// record a byte load, two field extractions, a handler table load and an indirect call through the dispatch table.
//
// The records (big-endian words): byte 0 the type, byte 1 a parameter; the first word's bits 11-15 the header size h
// and bits 2-10 the record size n (bytes). Type 255 ends the list; type 254 continues it at the address stored at
// record + h + 4. Any other type calls the handler at 0x8348E408 + type * 8 with r3 = the context, r4 = the parameter,
// r5 = record + h + 4 (0 when n - h - 4 is 0), then the next record is at record + n (the word read again after the
// call, as the original does). The list starts at the word at list + 8.
//
// Native: the same walk, with each type's host function looked up once (cached by the handler's guest address, read
// from the table at every record as the original reads it). r3 comes back as the last handler left it (the original
// leaves it so), r4 / r5 as the last call's arguments.
//
// ds2_native_cmdlist: 0 = the recompiled code; 1 = native (default).

#include <atomic>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>

REXCVAR_DEFINE_INT32(ds2_native_cmdlist, 1, "DS2/CPU",
                     "The game's render command list replay (sub_82F42028, the DrawCommandThread): 0 = recompiled code, "
                     "1 = native (the same walk, the handlers' host functions looked up once)")
    .range(0, 1)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82F42028);

namespace {

constexpr uint32_t kHandlers = 0x8348E408;  // lis r10,-31927; addi r30,r10,-7160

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

struct Cached {
  uint32_t guest = 0;
  PPCFunc* host = nullptr;
};
// One per type, written by the DrawCommandThread only (the only caller); a stale entry is detected by its guest
// address, so a race could only cost a second lookup.
Cached g_handlers[256];

PPCFunc* Handler(uint8_t* base, uint32_t type) {
  const uint32_t guest = Load32(base, kHandlers + type * 8);
  Cached& c = g_handlers[type];
  if (c.guest != guest || !c.host) {
    c.host = rex::runtime::ResolveIndirectFunction(guest);
    c.guest = guest;
  }
  return c.host;
}

}  // namespace

REX_HOOK_RAW(sub_82F42028) {
  static const bool native = REXCVAR_GET(ds2_native_cmdlist) != 0;
  if (!native) {
    __imp__sub_82F42028(ctx, base);
    return;
  }
  const uint32_t context = ctx.r3.u32;
  uint32_t record = Load32(base, ctx.r4.u32 + 8);
  uint32_t type = *Host(base, record);
  while (type != 255) {
    const uint32_t w = Load32(base, record);
    const uint32_t header = (w >> 11) & 31u;
    if (type == 254) {
      record = Load32(base, record + header + 4);
    } else {
      const uint32_t n = (w >> 2) & 0x1FFu;
      const uint32_t data = n - header - 4 != 0 ? record + header + 4 : 0;
      PPCFunc* f = Handler(base, type);
      ctx.r3.u64 = context;
      ctx.r4.u64 = *Host(base, record + 1);
      ctx.r5.u64 = data;
      f(ctx, base);
      record += (Load32(base, record) >> 2) & 0x1FFu;
    }
    type = *Host(base, record);
  }
}
