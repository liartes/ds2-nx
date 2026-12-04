// Dark Souls II: the game's CRC-64 update in native code (ds2-nx, 2026-11-19).
//
// sub_82F24890 is the hottest function of the game's main thread with an identifiable job (console stack profile
// out/console/stk1, Things Betwixt: 2.1 % of the main thread's samples, 1.3 % of the game threads'). It is a reflected
// table-driven CRC-64, one byte at a time:
//
//     void crc64_update(uint64_t* crc /* r3 */, const uint8_t* data /* r4 */, uint32_t length /* r5 */)
//       for each byte b: *crc = table[(b ^ *crc) & 0xFF] ^ (*crc >> 8)       table: 256 u64 at 0x8348DAE0
//
// The recompiled code reloads and stores the 64-bit state in guest memory (with its byte swaps) on every byte. Here the
// state stays in a register and the bytes go eight at a time through slicing-by-8 tables derived from the game's
// table. The tables are built once, after checking that the game's table is the one its polynomial makes (entry 128 of
// a reflected table is the polynomial); if not, or before the game has filled it, the recompiled code runs.
//
// ds2_native_crc64: 0 = the recompiled code; 1 = native (default); 2 = verify: the native result is computed apart,
// the recompiled code runs and the two states are compared (the game keeps the recompiled one), a report every 10 s.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>

REXCVAR_DEFINE_INT32(ds2_native_crc64, 1, "DS2/CPU",
                     "The game's CRC-64 update (sub_82F24890): 0 = recompiled code, 1 = native (slicing-by-8, same "
                     "result), 2 = verify the native result against the recompiled code (a report every 10 s)")
    .range(0, 2);

REX_EXTERN(__imp__sub_82F24890);

namespace {

constexpr uint32_t kTable = 0x8348DAE0;  // lis r10,-31927; addi r10,r10,-9504

// The generated code's REX_PHYS_HOST_OFFSET: the physical views above 0xE0000000 sit 4 KB higher on Windows.
inline uint8_t* Host(uint8_t* base, uint32_t address) {
#if REX_PLATFORM_WIN32
  return base + address + (address >= 0xE0000000u ? 0x1000u : 0u);
#else
  return base + address;
#endif
}

inline uint64_t Load64(uint8_t* base, uint32_t address) {
  uint64_t v;
  std::memcpy(&v, Host(base, address), 8);
  return __builtin_bswap64(v);
}

inline void Store64(uint8_t* base, uint32_t address, uint64_t v) {
  v = __builtin_bswap64(v);
  std::memcpy(Host(base, address), &v, 8);
}

struct Tables {
  std::once_flag once;
  std::atomic<int> state{0};  // 0 not tried yet, 1 ready, -1 the game's table is not a CRC-64 table (yet)
  uint64_t t[8][256];
};
Tables g_tables;

// The game's table is a reflected CRC-64 table: entry i is i run through 8 shifts of the polynomial (entry 128).
bool BuildTables(uint8_t* base) {
  uint64_t game[256];
  for (int i = 0; i < 256; ++i) game[i] = Load64(base, kTable + 8 * i);
  const uint64_t poly = game[128];
  if (poly == 0) return false;
  for (int i = 0; i < 256; ++i) {
    uint64_t c = uint64_t(i);
    for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ poly : c >> 1;
    if (c != game[i]) return false;
  }
  std::memcpy(g_tables.t[0], game, sizeof(game));
  for (int i = 0; i < 256; ++i)
    for (int k = 1; k < 8; ++k) {
      const uint64_t prev = g_tables.t[k - 1][i];
      g_tables.t[k][i] = g_tables.t[0][prev & 0xFF] ^ (prev >> 8);
    }
  return true;
}

bool Ready(uint8_t* base) {
  const int s = g_tables.state.load(std::memory_order_acquire);
  if (s != 0) return s > 0;
  // Tried until the game's table is there: a call before its initialiser filled it falls back to the recompiled code.
  static std::mutex m;
  std::lock_guard lock(m);
  if (g_tables.state.load(std::memory_order_relaxed) != 0) return g_tables.state.load() > 0;
  if (BuildTables(base)) {
    g_tables.state.store(1, std::memory_order_release);
    REXLOG_INFO("[crc64] native CRC-64 (sub_82F24890): polynomial {:#018x}, slicing-by-8", Load64(base, kTable + 8 * 128));
    return true;
  }
  return false;
}

uint64_t Crc64(uint64_t crc, const uint8_t* p, uint32_t n) {
  const auto& t = g_tables.t;
  while (n >= 8) {
    uint64_t w;
    std::memcpy(&w, p, 8);  // the bytes in memory order: little-endian load, byte 0 lowest
    w ^= crc;
    crc = t[7][w & 0xFF] ^ t[6][(w >> 8) & 0xFF] ^ t[5][(w >> 16) & 0xFF] ^ t[4][(w >> 24) & 0xFF] ^
          t[3][(w >> 32) & 0xFF] ^ t[2][(w >> 40) & 0xFF] ^ t[1][(w >> 48) & 0xFF] ^ t[0][w >> 56];
    p += 8;
    n -= 8;
  }
  while (n--) crc = t[0][(*p++ ^ crc) & 0xFF] ^ (crc >> 8);
  return crc;
}

struct Verify {
  std::atomic<uint64_t> calls{0}, bytes{0}, mismatches{0};
  std::atomic<int64_t> last_report{0};
};
Verify g_verify;

}  // namespace

REX_HOOK_RAW(sub_82F24890) {
  const int32_t mode = REXCVAR_GET(ds2_native_crc64);
  const uint32_t state = ctx.r3.u32, data = ctx.r4.u32, length = ctx.r5.u32;
  // Data across the 0xE0000000 views (Windows only has them apart) or wrapping: the original.
  const bool plain = uint64_t(data) + length <= 0x100000000ull && (data < 0xE0000000u) == (data + length <= 0xE0000000u);
  if (mode == 0 || length == 0 || !plain || !Ready(base)) {
    __imp__sub_82F24890(ctx, base);
    return;
  }
  const uint64_t crc = Crc64(Load64(base, state), Host(base, data), length);
  if (mode == 2) {
    __imp__sub_82F24890(ctx, base);
    const uint64_t game = Load64(base, state);
    g_verify.calls.fetch_add(1, std::memory_order_relaxed);
    g_verify.bytes.fetch_add(length, std::memory_order_relaxed);
    if (game != crc && g_verify.mismatches.fetch_add(1, std::memory_order_relaxed) < 8)
      REXLOG_WARN("[crc64] verify: {} bytes at {:#010x}, native {:#018x}, recompiled {:#018x}", length, data, crc, game);
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = g_verify.last_report.load(std::memory_order_relaxed);
    if (now - last >= 10 && g_verify.last_report.compare_exchange_strong(last, now))
      REXLOG_INFO("[crc64] verify: {} calls, {} bytes, {} different", g_verify.calls.load(), g_verify.bytes.load(),
                  g_verify.mismatches.load());
    return;
  }
  Store64(base, state, crc);
  // The registers the recompiled code leaves (none of them is a result; r3 stays the state's address).
  ctx.r11.u64 = length;
  ctx.r10.u64 = kTable;
  ctx.ctr.u64 = 0;
}
