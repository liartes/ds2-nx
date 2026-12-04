// Dark Souls II: a census of the animated map models (ds2-nx, 2026-11-27). Diagnostic only: nothing the game does
// changes.
//
// Why: the still run dbg1-1127 (the user's "debug" character on a rope bridge, dragons in the sky) spends ~5 ms a
// frame more than the forest on the main thread in the object update loop sub_825A4310, all of it under
// sub_82593C70 = slot 9 of the vtable 0x82023BB8, whose class name (UTF-16, stored just before the vtable, as for
// every FromSoft class: they have no RTTI) is "MapMdlAnimationComponent". What it does, read from the generated code:
// the animation player at this + 32 (sub_824AFCE0: the controls' fades, the list at player + 36, then a virtual call),
// the Havok pose sampled (sub_824B0278 -> hkaDefaultAnimationControl -> hkaInterleavedUncompressedAnimation), then the
// bones' world matrices in VMX. The owner is at this + 4. Its neighbour MapModelComponent (vtable 0x82023860, slot 6
// = sub_8258EE68) is timed too.
//
// ds2_mapanim_census = true: every 10 s a [mapanim] line (calls, distinct components, ms a second, us a call, for
// both classes), then the 12 dearest components: their address, owner, the owner's class name (the string before its
// vtable), the player's class name, ms a second, and the text strings the owner's first 0x200 bytes point to (a
// map piece or object name, UTF-16 or ASCII; every read checked readable first).
#include <algorithm>
#include <rex/latched_switch.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

//
// ds2_mapanim_skip = true (off by default): an animated map model farther than ds2_mapanim_skip_m metres from the
// camera point runs its update every other frame, the next run with both frames' time step (a private copy on the
// guest stack; the game's is not touched). The census ma1-1127 found 147 of them updated every frame at the "debug"
// spot (4.6 ms a frame, the rope bridges o27_6000 ~0.2 ms each). Distances: the camera point is the one the engine's
// own animation level of detail uses (sub_824CA0F0: *(*(0x834AA89C) + 1628) + 48), the model's position the last row
// of its owner's world matrix (owner + 32, rows at +32/+48/+64/+80, as sub_82593C70's VMX reads it; a model whose
// row's w is not 1 is never skipped). Never skipped twice in a row nor in a frame after one it was not seen in; which
// frame of the pair depends on the component, so the work stays spread. The [mapanim skip] line (10 s) counts it.
REXCVAR_DEFINE_BOOL(ds2_mapanim_census, false, "DS2/CPU",
                    "Diagnostic: every 10 s the animated map models (MapMdlAnimationComponent) and the map models' "
                    "updates ([mapanim]: calls, time, the dearest components with their owner's names)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(ds2_mapanim_skip, false, "DS2/CPU",
                    "Animated map models (rope bridges, flags...) farther than ds2_mapanim_skip_m from the camera "
                    "update every other frame with two frames' time step")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_DOUBLE(ds2_mapanim_skip_m, 12.0, "DS2/CPU",
                      "ds2_mapanim_skip: the distance from the camera point (metres) past which a model is skipped")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82593C70);
REX_EXTERN(__imp__sub_8258EE68);

extern std::atomic<uint64_t> g_ds2_game_frames;  // src/ds2_capture.cpp

namespace {

bool On() {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_mapanim_census)); });
  return on;
}
bool SkipOn() {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_mapanim_skip)); });
  return on;
}
float SkipDist2() {
  static const float d = float(REXCVAR_GET(ds2_mapanim_skip_m));
  return d * d;
}

inline uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count());
}

// A guest word, only if its page is readable (the owner's fields are followed blindly).
bool Readable(uint32_t address, uint32_t bytes) {
  if (address < 0x10000u || address > 0xFFFFFFFFu - bytes) return false;
  auto* memory = REX_KERNEL_MEMORY();
  for (uint32_t a : {address, address + bytes - 1}) {
    auto* heap = memory->LookupHeap(a);
    uint32_t protect = 0;
    if (!heap || !heap->QueryProtect(a, &protect) || !(protect & rex::memory::kMemoryProtectRead)) return false;
  }
  return true;
}
uint32_t L32(uint8_t* base, uint32_t address) {
  uint32_t v;
#if REX_PLATFORM_WIN32
  std::memcpy(&v, base + address + (address >= 0xE0000000u ? 0x1000u : 0u), 4);
#else
  std::memcpy(&v, base + address, 4);
#endif
  return __builtin_bswap32(v);
}
uint16_t L16(uint8_t* base, uint32_t address) {
  uint16_t v;
  std::memcpy(&v, base + address, 2);
  return __builtin_bswap16(v);
}
bool SafeL32(uint8_t* base, uint32_t address, uint32_t* out) {
  if (!Readable(address, 4)) return false;
  *out = L32(base, address);
  return true;
}

// The class name FromSoft stores before a vtable in the image: UTF-16, then zero padding up to the vtable.
std::string ClassOfVtable(uint8_t* base, uint32_t vt) {
  if (vt < 0x82000000u || vt >= 0x84000000u || (vt & 3)) return "?";
  uint32_t a = vt - 2;
  int pad = 0;
  while (pad < 8 && L16(base, a) == 0) a -= 2, ++pad;
  std::string s;
  while (s.size() < 64) {
    const uint16_t c = L16(base, a);
    if (c < 0x20 || c > 0x7E) break;
    s.push_back(char(c));
    a -= 2;
  }
  std::reverse(s.begin(), s.end());
  return s.empty() ? "?" : s;
}
std::string ClassOf(uint8_t* base, uint32_t object) {
  uint32_t vt = 0;
  if (!SafeL32(base, object, &vt)) return "?";
  return ClassOfVtable(base, vt);
}

// A text at a guest address: UTF-16BE or ASCII, printable, 4 to 48 characters.
std::string TextAt(uint8_t* base, uint32_t p) {
  if (!Readable(p, 96)) return {};
  std::string w;
  for (uint32_t i = 0; i < 48; ++i) {
    const uint16_t c = L16(base, p + 2 * i);
    if (c == 0) break;
    if (c < 0x20 || c > 0x7E) {
      w.clear();
      break;
    }
    w.push_back(char(c));
  }
  if (w.size() >= 4) return w;
  std::string s;
  for (uint32_t i = 0; i < 48; ++i) {
    const uint8_t c = base[p + i];
    if (c == 0) break;
    if (c < 0x20 || c > 0x7E) return {};
    s.push_back(char(c));
  }
  return s.size() >= 4 ? s : std::string{};
}
std::string NamesNear(uint8_t* base, uint32_t object) {
  std::string out;
  int found = 0;
  for (uint32_t off = 0; off < 0x200 && found < 3; off += 4) {
    uint32_t p = 0;
    if (!SafeL32(base, object + off, &p) || p < 0x10000u) continue;
    std::string t = TextAt(base, p);
    if (t.empty()) {  // one more level: a pointer to a {.., name} block
      uint32_t q = 0;
      for (uint32_t o2 : {0u, 4u, 8u}) {
        if (SafeL32(base, p + o2, &q) && q >= 0x10000u && !(t = TextAt(base, q)).empty()) {
          t = fmt::format("[+{:X}]{}", o2, t);
          break;
        }
      }
    }
    if (!t.empty()) {
      out += fmt::format(" +{:X}:'{}'", off, t);
      ++found;
    }
  }
  return out;
}

struct Comp {
  std::atomic<uint32_t> self{0};
  std::atomic<uint64_t> calls{0}, ns{0};
};
constexpr uint32_t kComps = 4096;
Comp g_comp[kComps];

Comp* Find(uint32_t self) {
  uint32_t s = (self * 2654435761u) >> 20;
  for (uint32_t i = 0; i < 32; ++i, s = (s + 1) & (kComps - 1)) {
    uint32_t cur = g_comp[s].self.load(std::memory_order_relaxed);
    if (cur == self) return &g_comp[s];
    if (cur == 0) {
      if (g_comp[s].self.compare_exchange_strong(cur, self) || cur == self) return &g_comp[s];
    }
  }
  return nullptr;
}

struct Counts {
  std::atomic<uint64_t> anim_n{0}, anim_ns{0}, model_n{0}, model_ns{0}, lost{0};
  std::atomic<int64_t> last{0};
} g;

void Report(uint8_t* base) {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g.last.load(std::memory_order_relaxed);
  if (last == 0) {
    g.last.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 10 || !g.last.compare_exchange_strong(last, now)) return;
  auto t = [](std::atomic<uint64_t>& c) { return c.exchange(0, std::memory_order_relaxed); };
  const double secs = double(now - last);
  struct Row {
    uint32_t self;
    uint64_t calls, ns;
  };
  std::vector<Row> rows;
  for (auto& c : g_comp) {
    const uint32_t self = c.self.load(std::memory_order_relaxed);
    if (!self) continue;
    const uint64_t calls = t(c.calls), ns = t(c.ns);
    if (calls) rows.push_back({self, calls, ns});
    else c.self.store(0, std::memory_order_relaxed);  // gone: its slot freed
  }
  const uint64_t an = t(g.anim_n), ans = t(g.anim_ns), mn = t(g.model_n), mns = t(g.model_ns), lost = t(g.lost);
  REXLOG_WARN("[mapanim] {} s: MapMdlAnimationComponent {} calls ({:.1f}/s), {} components, {:.1f} ms/s, {:.1f} us a "
              "call; MapModelComponent {} calls ({:.1f}/s), {:.1f} ms/s, {:.1f} us a call; {} not placed",
              now - last, an, an / secs, rows.size(), ans / 1e6 / secs, an ? ans / 1e3 / an : 0.0, mn, mn / secs,
              mns / 1e6 / secs, mn ? mns / 1e3 / mn : 0.0, lost);
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ns > b.ns; });
  std::string top;
  for (size_t i = 0; i < rows.size() && i < 12; ++i) {
    const Row& r = rows[i];
    uint32_t owner = 0, player = 0;
    SafeL32(base, r.self + 4, &owner);
    SafeL32(base, r.self + 32, &player);
    top += fmt::format("\n  {:08X} {:.2f} ms/s {:.1f} us a call ({} calls); owner {:08X} {}; player {}; names:{}",
                       r.self, r.ns / 1e6 / secs, r.ns / 1e3 / r.calls, r.calls, owner,
                       owner ? ClassOf(base, owner) : "-", player ? ClassOf(base, player) : "-",
                       owner ? NamesNear(base, owner) : "");
  }
  REXLOG_WARN("[mapanim] dearest:{}", top);
}

// ds2_mapanim_skip: per component, the frame it was last run or skipped in, whether that was a skip, the time step
// kept from the skipped frame.
struct SkipState {
  std::atomic<uint32_t> self{0};
  std::atomic<uint64_t> frame{0};
  uint8_t skipped = 0;
  float kept_dt = 0.0f;
};
SkipState g_skip_state[kComps];

SkipState* FindSkip(uint32_t self) {
  uint32_t s = (self * 2654435761u) >> 20;
  for (uint32_t i = 0; i < 32; ++i, s = (s + 1) & (kComps - 1)) {
    uint32_t cur = g_skip_state[s].self.load(std::memory_order_relaxed);
    if (cur == self) return &g_skip_state[s];
    if (cur == 0) {
      if (g_skip_state[s].self.compare_exchange_strong(cur, self) || cur == self) return &g_skip_state[s];
    }
  }
  return nullptr;
}

struct SkipCounts {
  std::atomic<uint64_t> calls{0}, skipped{0}, doubled{0}, near{0}, far{0}, no_position{0};
  std::atomic<uint64_t> bins[6]{};  // <6, <12, <25, <50, <100, more (metres)
  std::atomic<int64_t> last{0};
} g_sk;

void SkipReport() {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_sk.last.load(std::memory_order_relaxed);
  if (last == 0) {
    g_sk.last.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 10 || !g_sk.last.compare_exchange_strong(last, now)) return;
  auto t = [](std::atomic<uint64_t>& c) { return c.exchange(0, std::memory_order_relaxed); };
  REXLOG_INFO("[mapanim skip] {} s: {} updates, {} skipped, {} run with two frames' time; near {} far {} no "
              "position {}; distance m <6 {} <12 {} <25 {} <50 {} <100 {} more {}",
              now - last, t(g_sk.calls), t(g_sk.skipped), t(g_sk.doubled), t(g_sk.near), t(g_sk.far),
              t(g_sk.no_position), t(g_sk.bins[0]), t(g_sk.bins[1]), t(g_sk.bins[2]), t(g_sk.bins[3]),
              t(g_sk.bins[4]), t(g_sk.bins[5]));
}

float F32(uint8_t* base, uint32_t address) {
  const uint32_t bits = L32(base, address);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

// The squared distance from the camera point to the component's owner, or a negative value if unknown.
float Distance2(uint8_t* base, uint32_t self) {
  const uint32_t owner = L32(base, self + 4);
  const uint32_t world = L32(base, 0x834AA89Cu);
  if (!owner || !world) return -1.0f;
  const uint32_t cam = L32(base, world + 1628);
  if (!cam) return -1.0f;
  const float w = F32(base, owner + 80 + 12);
  if (!(w > 0.999f && w < 1.001f)) return -1.0f;
  const float dx = F32(base, owner + 80) - F32(base, cam + 48);
  const float dy = F32(base, owner + 84) - F32(base, cam + 52);
  const float dz = F32(base, owner + 88) - F32(base, cam + 56);
  const float d2 = dx * dx + dy * dy + dz * dz;
  return d2 == d2 ? d2 : -1.0f;
}

}  // namespace

// MapMdlAnimationComponent's update (vtable 0x82023BB8 slot 9; r3 = the component, r4 = the time step's address).
REX_HOOK_RAW(sub_82593C70) {
  if (SkipOn()) {
    const uint32_t self = ctx.r3.u32;
    g_sk.calls.fetch_add(1, std::memory_order_relaxed);
    SkipReport();
    SkipState* s = FindSkip(self);
    const float d2 = Distance2(base, self);
    if (d2 < 0.0f) {
      g_sk.no_position.fetch_add(1, std::memory_order_relaxed);
    } else {
      const float d = __builtin_sqrtf(d2);
      g_sk.bins[d < 6 ? 0 : d < 12 ? 1 : d < 25 ? 2 : d < 50 ? 3 : d < 100 ? 4 : 5].fetch_add(1);
      (d2 > SkipDist2() ? g_sk.far : g_sk.near).fetch_add(1, std::memory_order_relaxed);
    }
    if (s) {
      const uint64_t frame = g_ds2_game_frames.load(std::memory_order_relaxed);
      const uint64_t seen = s->frame.load(std::memory_order_relaxed);
      const bool consecutive = seen + 1 == frame;
      const float dt = F32(base, ctx.r4.u32);
      if (seen != frame) {  // a second call in a frame: as the game does
        const bool was_skipped = s->skipped != 0;
        const uint32_t parity = (self >> 6) & 1;
        if (d2 > SkipDist2() && consecutive && !was_skipped && (frame & 1) == parity && dt > 0.0f) {
          s->kept_dt = dt;
          s->skipped = 1;
          s->frame.store(frame, std::memory_order_relaxed);
          g_sk.skipped.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        s->frame.store(frame, std::memory_order_relaxed);
        s->skipped = 0;
        if (was_skipped && consecutive) {
          // Both frames' time step, from a private copy on the guest stack under the caller's frame.
          const float both = dt + s->kept_dt;
          s->kept_dt = 0.0f;
          const uint32_t sp = ctx.r1.u32;
          const uint32_t nsp = (sp - 32) & ~15u;
          uint32_t both_bits;
          std::memcpy(&both_bits, &both, 4);
          const uint32_t back = __builtin_bswap32(sp), bits = __builtin_bswap32(both_bits);
          std::memcpy(base + nsp, &back, 4);
          std::memcpy(base + nsp + 16, &bits, 4);
          const uint32_t r4 = ctx.r4.u32;
          ctx.r1.u32 = nsp;
          ctx.r4.u64 = nsp + 16;
          __imp__sub_82593C70(ctx, base);
          ctx.r1.u32 = sp;
          ctx.r4.u64 = r4;
          g_sk.doubled.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        s->kept_dt = 0.0f;
      }
    }
    if (!On()) {
      __imp__sub_82593C70(ctx, base);
      return;
    }
  }
  if (!On()) {
    __imp__sub_82593C70(ctx, base);
    return;
  }
  const uint32_t self = ctx.r3.u32;
  const uint64_t t0 = NowNs();
  __imp__sub_82593C70(ctx, base);
  const uint64_t dt = NowNs() - t0;
  g.anim_n.fetch_add(1, std::memory_order_relaxed);
  g.anim_ns.fetch_add(dt, std::memory_order_relaxed);
  if (Comp* c = Find(self)) {
    c->calls.fetch_add(1, std::memory_order_relaxed);
    c->ns.fetch_add(dt, std::memory_order_relaxed);
  } else {
    g.lost.fetch_add(1, std::memory_order_relaxed);
  }
  Report(base);
}

// MapModelComponent's update (vtable 0x82023860 slot 6).
REX_HOOK_RAW(sub_8258EE68) {
  if (!On()) {
    __imp__sub_8258EE68(ctx, base);
    return;
  }
  const uint64_t t0 = NowNs();
  __imp__sub_8258EE68(ctx, base);
  g.model_n.fetch_add(1, std::memory_order_relaxed);
  g.model_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
}
