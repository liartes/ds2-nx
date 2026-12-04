// Dark Souls II: zlib's inflate in native code (ds2-nx, 2026-11-23, the CPU study's lead 1).
//
// The game's resources (.dcx, the files in the .bdt archives: textures, models, animations, effects, scripts) are
// deflate streams decompressed by its own zlib 1.2.3 ("1.2.3" at 0x820391A4, inflate's strings). The console profile
// (docs/cpu-study-2026-11-23.md) found it on the main thread in the long frames (the streaming chain sub_82F450F8 ->
// ... -> sub_82FCE278, the resource type dispatch) and as 85 % of Core.Res.PostPr's running time: inflate_fast
// (sub_827820A8) is a byte loop of loads and stores with updates, slow once recompiled.
//
// The game's entry points (all the ones it calls; inflateSetDictionary, inflateSync and inflateCopy have no caller):
//   sub_8276BB30 inflateInit2_(strm, windowBits, version, stream_size)   (sub_8276BC68 inflateInit_ tail-calls it)
//   sub_8276BA50 inflateReset(strm)                                       (also called by inflateInit2_ itself)
//   sub_8276BDF8 inflate(strm, flush)
//   sub_8276D680 inflateEnd(strm)
// The guest z_stream (32-bit): next_in +0, avail_in +4, total_in +8, next_out +12, avail_out +16, total_out +20,
// msg +24, state +28, zalloc +32, zfree +36, opaque +40, data_type +44, adler +48; 56 bytes, big-endian.
//
// Native: the guest's init and end still run (the guest state is allocated with the game's zalloc and freed with its
// zfree, so every field and pointer the game may look at stays as it was), and each guest stream gets a host zlib
// stream (the host's zlib 1.3.1) keyed by the guest state's address (unique per init, the same if the z_stream itself
// is copied). inflate() then runs on the host stream only: the bytes it writes, the counters, adler and data_type are
// written back to the guest z_stream; the guest state is left as init / reset made it, and never read again by the
// game's zlib (every inflate of that stream is the host's). msg is left alone (the callers here do not read it: on an
// error they call their own error handler with -1000).
//
// ds2_native_inflate: 0 = the recompiled code; 1 = native (default); 2 = verify: each inflate call runs the host
// stream into a scratch buffer, then the original on the guest stream, and the return code, the bytes taken, the bytes
// written and their contents are compared (a report every 10 s; a stream that differs goes back to the original).

#include <atomic>
#include <rex/latched_switch.h>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <zlib.h>
#if DS2_ZLIB_NG
// ds2-nx (2026-11-23, the RAM study's point 18): app/thirdparty/zlib-ng through ds2_inflate_ng.cpp (its header and
// zlib.h do not mix).
namespace ds2::inflate_ng {
struct Stream;
Stream* Init(int window_bits);
void Reset(Stream* s);
int Inflate(Stream* s, const uint8_t* in, uint32_t avail_in, uint8_t* out, uint32_t avail_out, int flush,
            uint32_t* left_in, uint32_t* left_out, int* data_type, uint32_t* adler);
void End(Stream* s);
}  // namespace ds2::inflate_ng
#endif

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>

REXCVAR_DEFINE_INT32(ds2_native_inflate, 1, "DS2/CPU",
                     "The game's zlib inflate (sub_8276BB30 / 8276BA50 / 8276BDF8 / 8276D680, the resources' "
                     "decompression): 0 = recompiled code, 1 = native (the host's zlib, a host stream per guest stream), "
                     "2 = verify it against the recompiled code (both run)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(ds2_native_inflate_ng, true, "DS2/CPU",
                    "With ds2_native_inflate: zlib-ng (NEON inflate_fast, chunk copies and adler32) instead of the "
                    "portlibs zlib, where the build has it (DS2_ZLIB_NG)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_8276BB30);
REX_EXTERN(__imp__sub_8276BA50);
REX_EXTERN(__imp__sub_8276BDF8);
REX_EXTERN(__imp__sub_8276D680);

namespace {

constexpr uint32_t kNextIn = 0, kAvailIn = 4, kTotalIn = 8, kNextOut = 12, kAvailOut = 16, kTotalOut = 20,
                   kState = 28, kDataType = 44, kAdler = 48;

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
inline void Store32(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(Host(base, address), &value, 4);
}

int32_t Mode() {
  static std::atomic<int64_t> mode_latch_{std::numeric_limits<int64_t>::min()};
  const int32_t mode = int32_t(rex::LatchedInt(mode_latch_, []() __attribute__((noinline, cold)) { return int32_t(REXCVAR_GET(ds2_native_inflate)); }));
  return mode;
}

bool UseNg() {
#if DS2_ZLIB_NG
  static std::atomic<int8_t> ng_latch_{0};
  const bool ng = rex::LatchedFlag(ng_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_native_inflate_ng)); });
  return ng;
#else
  return false;
#endif
}

// A host stream: zlib's or zlib-ng's (chosen once, UseNg).
struct Stream {
  z_stream z{};
#if DS2_ZLIB_NG
  ds2::inflate_ng::Stream* n = nullptr;
#endif
  bool ng = false;
  bool open = false;
  int data_type = 0;
  uint32_t adler = 0;
  uint32_t left_in = 0, left_out = 0;
  ~Stream() {
    if (!open) return;
#if DS2_ZLIB_NG
    if (ng) {
      ds2::inflate_ng::End(n);
      return;
    }
#endif
    inflateEnd(&z);
  }
  bool Init(int window_bits) {
    ng = UseNg();
#if DS2_ZLIB_NG
    if (ng) return open = (n = ds2::inflate_ng::Init(window_bits)) != nullptr;
#endif
    return open = inflateInit2(&z, window_bits) == Z_OK;
  }
  void Reset() {
#if DS2_ZLIB_NG
    if (ng) {
      ds2::inflate_ng::Reset(n);
      return;
    }
#endif
    inflateReset(&z);
  }
  int Inflate(const uint8_t* in, uint32_t avail_in, uint8_t* out, uint32_t avail_out, int flush) {
    int r;
#if DS2_ZLIB_NG
    if (ng) return ds2::inflate_ng::Inflate(n, in, avail_in, out, avail_out, flush, &left_in, &left_out, &data_type, &adler);
#endif
    z.next_in = const_cast<Bytef*>(in);
    z.avail_in = avail_in;
    z.next_out = out;
    z.avail_out = avail_out;
    r = inflate(&z, flush);
    left_in = z.avail_in;
    left_out = z.avail_out;
    data_type = z.data_type;
    adler = uint32_t(z.adler);
    return r;
  }
};

std::mutex g_mutex;
std::unordered_map<uint32_t, std::shared_ptr<Stream>> g_streams;  // by the guest state's address

std::shared_ptr<Stream> Find(uint32_t state) {
  if (!state) return nullptr;
  std::lock_guard lock(g_mutex);
  const auto it = g_streams.find(state);
  return it == g_streams.end() ? nullptr : it->second;
}

void Drop(uint32_t state) {
  std::shared_ptr<Stream> old;
  {
    std::lock_guard lock(g_mutex);
    const auto it = g_streams.find(state);
    if (it == g_streams.end()) return;
    old = std::move(it->second);
    g_streams.erase(it);
  }
}

struct Counters {
  std::atomic<uint64_t> streams{0}, calls{0}, in{0}, out{0}, mismatches{0}, ns{0};
  std::atomic<int64_t> last_report{0};
};
Counters g_count;

void Report() {
  const int64_t now =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_count.last_report.load(std::memory_order_relaxed);
  if (last == 0) {
    g_count.last_report.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 10 || !g_count.last_report.compare_exchange_strong(last, now)) return;
  size_t live;
  {
    std::lock_guard lock(g_mutex);
    live = g_streams.size();
  }
  REXLOG_INFO("[inflate] native{}{}: {} streams opened ({} live), {} calls, {} KB in, {} KB out, {:.1f} ms inside{}",
              UseNg() ? " (zlib-ng)" : " (zlib)", Mode() == 2 ? " (verify)" : "", g_count.streams.load(), live, g_count.calls.load(),
              g_count.in.load() / 1024, g_count.out.load() / 1024, double(g_count.ns.load()) / 1e6,
              Mode() == 2 ? fmt::format(", {} different", g_count.mismatches.load()) : std::string());
}

// One host inflate on the guest stream's current buffers; 'out' replaces the guest output (verify mode's scratch).
int HostInflate(Stream& s, uint8_t* base, uint32_t strm, int flush, uint8_t* out, uint32_t* taken, uint32_t* given) {
  const uint32_t next_in = Load32(base, strm + kNextIn), avail_in = Load32(base, strm + kAvailIn);
  const uint32_t next_out = Load32(base, strm + kNextOut), avail_out = Load32(base, strm + kAvailOut);
  const int r = s.Inflate(next_in ? Host(base, next_in) : nullptr, avail_in,
                          out ? out : (next_out ? Host(base, next_out) : nullptr), avail_out, flush);
  *taken = avail_in - s.left_in;
  *given = avail_out - s.left_out;
  return r;
}

}  // namespace

// inflateInit2_: the guest's own init (its state, its zalloc), then a host stream with the same windowBits.
REX_HOOK_RAW(sub_8276BB30) {
  const uint32_t strm = ctx.r3.u32;
  const int32_t window_bits = ctx.r4.s32;
  __imp__sub_8276BB30(ctx, base);
  if (Mode() == 0 || ctx.r3.s32 != Z_OK || !strm) return;
  const uint32_t state = Load32(base, strm + kState);
  if (!state) return;
  auto s = std::make_shared<Stream>();
  if (!s->Init(window_bits)) return;  // the original alone, as before
  std::shared_ptr<Stream> old;
  {
    std::lock_guard lock(g_mutex);
    auto& slot = g_streams[state];
    old = std::move(slot);
    slot = std::move(s);
  }
  g_count.streams.fetch_add(1, std::memory_order_relaxed);
}

// inflateReset: the guest's, then the host stream's.
REX_HOOK_RAW(sub_8276BA50) {
  const uint32_t strm = ctx.r3.u32;
  const uint32_t state = strm ? Load32(base, strm + kState) : 0;
  __imp__sub_8276BA50(ctx, base);
  if (Mode() == 0 || ctx.r3.s32 != Z_OK) return;
  if (const auto s = Find(state)) s->Reset();
}

REX_HOOK_RAW(sub_8276BDF8) {
  const uint32_t strm = ctx.r3.u32;
  const int flush = ctx.r4.s32;
  const std::shared_ptr<Stream> s = Mode() != 0 && strm ? Find(Load32(base, strm + kState)) : nullptr;
  if (!s) {
    __imp__sub_8276BDF8(ctx, base);
    return;
  }
  const auto t0 = std::chrono::steady_clock::now();
  uint32_t taken = 0, given = 0;
  if (Mode() == 2) {
    const uint32_t out0 = Load32(base, strm + kNextOut), avail_out0 = Load32(base, strm + kAvailOut);
    const uint32_t avail_in0 = Load32(base, strm + kAvailIn);
    thread_local std::vector<uint8_t> scratch;
    scratch.resize(std::max<uint32_t>(avail_out0, 1));
    const int rh = HostInflate(*s, base, strm, flush, scratch.data(), &taken, &given);
    __imp__sub_8276BDF8(ctx, base);
    const int rg = ctx.r3.s32;
    const uint32_t taken_g = avail_in0 - Load32(base, strm + kAvailIn);
    const uint32_t given_g = avail_out0 - Load32(base, strm + kAvailOut);
    const bool same = rh == rg && taken == taken_g && given == given_g &&
                      (given == 0 || std::memcmp(Host(base, out0), scratch.data(), given) == 0);
    g_count.calls.fetch_add(1, std::memory_order_relaxed);
    g_count.in.fetch_add(taken_g, std::memory_order_relaxed);
    g_count.out.fetch_add(given_g, std::memory_order_relaxed);
    if (!same) {
      if (g_count.mismatches.fetch_add(1, std::memory_order_relaxed) < 8)
        REXLOG_WARN("[inflate] verify: different (flush {}): host {} took {} gave {}, guest {} took {} gave {}",
                    flush, rh, taken, given, rg, taken_g, given_g);
      Drop(Load32(base, strm + kState));  // the original from now on
    }
    Report();
    return;
  }
  const int r = HostInflate(*s, base, strm, flush, nullptr, &taken, &given);
  Store32(base, strm + kNextIn, Load32(base, strm + kNextIn) + taken);
  Store32(base, strm + kAvailIn, s->left_in);
  Store32(base, strm + kTotalIn, Load32(base, strm + kTotalIn) + taken);
  Store32(base, strm + kNextOut, Load32(base, strm + kNextOut) + given);
  Store32(base, strm + kAvailOut, s->left_out);
  Store32(base, strm + kTotalOut, Load32(base, strm + kTotalOut) + given);
  Store32(base, strm + kDataType, uint32_t(s->data_type));
  Store32(base, strm + kAdler, s->adler);
  ctx.r3.s64 = r;
  g_count.calls.fetch_add(1, std::memory_order_relaxed);
  g_count.in.fetch_add(taken, std::memory_order_relaxed);
  g_count.out.fetch_add(given, std::memory_order_relaxed);
  g_count.ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                                      t0).count()),
                       std::memory_order_relaxed);
  Report();
}

// inflateEnd: the host stream goes, then the guest's own end (its zfree).
REX_HOOK_RAW(sub_8276D680) {
  const uint32_t strm = ctx.r3.u32;
  if (Mode() != 0 && strm) Drop(Load32(base, strm + kState));
  __imp__sub_8276D680(ctx, base);
}
