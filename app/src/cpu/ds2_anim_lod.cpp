// Dark Souls II: a census of the engine's own animation level of detail (ds2-nx, 2026-11-25, the CPU study's lead 17).
// Diagnostic only: nothing the game does changes.
//
// What the code does (read from the generated code, 2026-11-25). Each character's animation object (the parallel-for
// items under sub_824F7700) runs three phases a frame through thunks that scale the time step (sub_824B9BD8: dt *
// this + 520 * (this + 248 > 0 ? this + 244 : 1)) and pass this + 180:
//   sub_824B9E80 -> sub_824CA260: the level of detail sub_824CA0F0 (1 = full: the player, or within 5 m of the camera
//     point, or flags; 2 = past the character's own radius at +32; 0 = otherwise, by sub_82519330), then the byte at
//     +20 = "queue the pose this frame": every frame at level 1, every 0.1 s at level 2, every 1/3 s at the others;
//     then sub_8265D958 -> morpheme's update sub_82DE05D0(network, dt, ..., r6 = that byte, r7 = 1, r8 = +21), which
//     queues the network's tasks: the pose (semantics 6 / 9 in sub_82DDE530) only when the byte is set, the
//     trajectory always.
//   sub_824B9EE0 -> sub_824C9540 -> sub_8265E418: the queued tasks executed (sub_82DDE388 while network + 204).
//   sub_824B9F38 -> sub_824C9558: the end.
//
// ds2_anim_lod_skip = true (lead 17's first lever, off): the ordinary characters (kind 1) the engine keeps at level 0 or 2 (their
// pose at 3 or 10 Hz) run their whole animation item (sub_824F7700: the update, the tasks, the end, which also moves
// the character by the network's trajectory) every other frame, the next run with both frames' time step (a private
// copy of the item's time; the shared one is not touched). Level 1 (the player, anything within 5 m of the camera
// point) is never skipped; a character is never skipped twice in a row nor in a frame after one it was not seen in;
// which frame of the pair is skipped depends on the object, so the work stays spread over the frames. The level used
// is the one sub_824CA0F0 gave the character the frame before. The [anim skip] line (10 s) counts it.
//
// ds2_anim_lod_census = true: every 10 s a [anim lod] line: the calls by level, how many queued the pose, the time
// in the update (sub_8265D958) and in the execution (sub_8265E418) split by whether that object's last update queued
// the pose, the distinct objects, and the radii (+32) seen.
#include <atomic>
#include <rex/latched_switch.h>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>

REXCVAR_DEFINE_BOOL(ds2_anim_lod_census, false, "DS2/CPU",
                    "Diagnostic: every 10 s the characters' animation updates by the engine's level of detail "
                    "([anim lod]: levels, pose queued or not, the time in morpheme's update and task execution)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(ds2_anim_lod_skip, false, "DS2/CPU",
                    "Characters the engine keeps at a low animation level of detail (pose at 3 or 10 Hz: off screen or "
                    "far) run their animation every other frame with two frames' time step; within 5 m always every "
                    "frame")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// 2026-12-02 (the user: some enemies are too visibly at a low rate): the engine animates a character it draws every
// frame up to the character's own radius (+32; 30-50 m at the forest), past it at 10 Hz whether it is seen or not, and
// ds2_anim_lod_skip then moves it at 15 Hz. The radius times this for the ordinary characters (kind 1) while the level
// is asked for (put back after): farther ones seen in the last frames are at level 1, the unseen ones at level 0.
REXCVAR_DEFINE_DOUBLE(ds2_anim_full_radius, 1.0, "DS2/CPU",
                      "The distance up to which a visible character is animated every frame, times this (1 = the "
                      "game's own, 30-50 m)")
    .range(0.1, 10.0)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_824CA0F0);
REX_EXTERN(__imp__sub_824F7700);
REX_EXTERN(__imp__sub_8265D958);
REX_EXTERN(__imp__sub_8265E418);

namespace {

inline uint32_t L32(uint8_t* base, uint32_t address) {
  uint32_t v;
#if REX_PLATFORM_WIN32
  std::memcpy(&v, base + address + (address >= 0xE0000000u ? 0x1000u : 0u), 4);
#else
  std::memcpy(&v, base + address, 4);
#endif
  return __builtin_bswap32(v);
}

bool On() {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_anim_lod_census)); });
  return on;
}
bool Skip() {
  static std::atomic<int8_t> on_latch_{0};
  const bool on = rex::LatchedFlag(on_latch_, []() __attribute__((noinline, cold)) { return bool(REXCVAR_GET(ds2_anim_lod_skip)); });
  return on;
}

inline void S32(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
#if REX_PLATFORM_WIN32
  std::memcpy(base + address + (address >= 0xE0000000u ? 0x1000u : 0u), &value, 4);
#else
  std::memcpy(base + address, &value, 4);
#endif
}

// Per character (keyed by the animation component, the item object's + 180): its last level, the frame it was last
// run or skipped in, whether that was a skip, the time step kept from a skipped frame.
struct Character {
  std::atomic<uint32_t> key{0};
  std::atomic<uint32_t> level{1};
  std::atomic<uint32_t> kind{0xFFFFFFFFu};  // the character's kind (+16 -> +32 -> +24): only 1 is ever skipped
  std::atomic<uint64_t> frame{0};
  std::atomic<uint8_t> skipped{0};
  float kept_dt = 0.0f;
};
constexpr uint32_t kCharacters = 1024;
Character g_chr[kCharacters];

Character* FindCharacter(uint32_t key, bool add) {
  uint32_t s = (key * 2654435761u) >> 22;
  for (uint32_t i = 0; i < 16; ++i, s = (s + 1) & (kCharacters - 1)) {
    uint32_t cur = g_chr[s].key.load(std::memory_order_relaxed);
    if (cur == key) return &g_chr[s];
    if (cur == 0 && add) {
      if (g_chr[s].key.compare_exchange_strong(cur, key) || cur == key) return &g_chr[s];
    }
  }
  return nullptr;
}

struct SkipCounts {
  std::atomic<uint64_t> items{0}, skipped{0}, doubled{0};
  std::atomic<int64_t> last{0};
} g_skip;

void SkipReport() {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g_skip.last.load(std::memory_order_relaxed);
  if (last == 0) {
    g_skip.last.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 10 || !g_skip.last.compare_exchange_strong(last, now)) return;
  auto t = [](std::atomic<uint64_t>& c) { return c.exchange(0, std::memory_order_relaxed); };
  REXLOG_INFO("[anim skip] {} s: {} character animation items, {} skipped, {} run with two frames' time", now - last,
              t(g_skip.items), t(g_skip.skipped), t(g_skip.doubled));
}

inline uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count());
}

// The animation objects (this + 40 of sub_824CA260's object) and whether their last update queued the pose.
constexpr uint32_t kSlots = 1024;
std::atomic<uint32_t> g_obj[kSlots];
std::atomic<uint8_t> g_pose[kSlots];

uint32_t Slot(uint32_t obj, bool add) {
  uint32_t s = (obj * 2654435761u) >> 22;
  for (uint32_t i = 0; i < 16; ++i, s = (s + 1) & (kSlots - 1)) {
    uint32_t cur = g_obj[s].load(std::memory_order_relaxed);
    if (cur == obj) return s;
    if (cur == 0 && add) {
      if (g_obj[s].compare_exchange_strong(cur, obj) || cur == obj) return s;
    }
  }
  return kSlots;
}

struct Detail {
  std::atomic<uint32_t> self{0}, chr{0}, kind{0};
  std::atomic<uint32_t> calls[4]{};
};
Detail g_detail[64];

struct Counts {
  std::atomic<uint64_t> level[4]{}, update_n[2]{}, update_ns[2]{}, exec_n[2]{}, exec_ns[2]{};
  std::atomic<uint64_t> radius_bins[8]{};  // <2, <5, <10, <15, <20, <30, <50, more (metres)
  std::atomic<int64_t> last{0};
} g;

void Report() {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = g.last.load(std::memory_order_relaxed);
  if (last == 0) {
    g.last.compare_exchange_strong(last, now);
    return;
  }
  if (now - last < 10 || !g.last.compare_exchange_strong(last, now)) return;
  auto t = [](std::atomic<uint64_t>& c) { return c.exchange(0, std::memory_order_relaxed); };
  uint32_t objects = 0;
  for (auto& o : g_obj) objects += o.exchange(0, std::memory_order_relaxed) != 0;
  const uint64_t l0 = t(g.level[0]), l1 = t(g.level[1]), l2 = t(g.level[2]), l3 = t(g.level[3]);
  const uint64_t un0 = t(g.update_n[0]), un1 = t(g.update_n[1]), us0 = t(g.update_ns[0]), us1 = t(g.update_ns[1]);
  const uint64_t en0 = t(g.exec_n[0]), en1 = t(g.exec_n[1]), es0 = t(g.exec_ns[0]), es1 = t(g.exec_ns[1]);
  uint64_t r[8];
  for (int i = 0; i < 8; ++i) r[i] = t(g.radius_bins[i]);
  const double secs = double(now - last);
  REXLOG_WARN("[anim lod] {} s: {} objects; levels 0/1/2/other {}/{}/{}/{}; update: pose queued {} ({:.1f} us avg, "
              "{:.1f} ms/s), not {} ({:.1f} us, {:.1f} ms/s); tasks after a pose {} ({:.1f} us, {:.1f} ms/s), after "
              "none {} ({:.1f} us, {:.1f} ms/s); radius m <2 {} <5 {} <10 {} <15 {} <20 {} <30 {} <50 {} more {}",
              now - last, objects, l0, l1, l2, l3, un1, un1 ? us1 / 1e3 / un1 : 0.0, us1 / 1e6 / secs, un0,
              un0 ? us0 / 1e3 / un0 : 0.0, us0 / 1e6 / secs, en1, en1 ? es1 / 1e3 / en1 : 0.0, es1 / 1e6 / secs, en0,
              en0 ? es0 / 1e3 / en0 : 0.0, es0 / 1e6 / secs, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
  std::string objs;
  for (auto& d : g_detail) {
    const uint32_t self = d.self.exchange(0, std::memory_order_relaxed);
    if (!self) continue;
    objs += fmt::format(" {:08X} chr {:08X} kind {} levels {}/{}/{}/{};", self, d.chr.load(std::memory_order_relaxed),
                        int32_t(d.kind.load(std::memory_order_relaxed)), d.calls[0].exchange(0), d.calls[1].exchange(0),
                        d.calls[2].exchange(0), d.calls[3].exchange(0));
  }
  REXLOG_WARN("[anim lod] objects:{}", objs);
}

}  // namespace

// The level (r3) by the original; r3 of the call is sub_824CA260's object, whose +32 is the character's radius.
void Level(PPCContext& ctx, uint8_t* base) {
  static const float times = float(REXCVAR_GET(ds2_anim_full_radius));
  const uint32_t self = ctx.r3.u32;
  const uint32_t chr = times != 1.0f ? L32(base, self + 16) : 0;
  if (chr == 0 || L32(base, L32(base, chr + 32) + 24) != 1) {
    __imp__sub_824CA0F0(ctx, base);
    return;
  }
  const uint32_t own = L32(base, self + 32);
  float radius;
  std::memcpy(&radius, &own, 4);
  radius *= times;
  uint32_t bits;
  std::memcpy(&bits, &radius, 4);
  S32(base, self + 32, bits);
  __imp__sub_824CA0F0(ctx, base);
  S32(base, self + 32, own);
}
REX_HOOK_RAW(sub_824CA0F0) {
  if (!On() && !Skip()) {
    Level(ctx, base);
    return;
  }
  const uint32_t self = ctx.r3.u32;
  Level(ctx, base);
  const uint32_t level = ctx.r3.u32;
  if (Skip()) {
    if (Character* c = FindCharacter(self, true)) {
      const uint32_t chr = L32(base, self + 16);
      c->kind.store(chr ? L32(base, L32(base, chr + 32) + 24) : 0xFFFFFFFFu, std::memory_order_relaxed);
      c->level.store(level, std::memory_order_relaxed);
    }
  }
  if (!On()) return;
  g.level[level < 3 ? level : 3].fetch_add(1, std::memory_order_relaxed);
  {  // per object: its character (+16), that character's kind (+32 -> +24), the level, how many calls
    const uint32_t chr = L32(base, self + 16);
    const uint32_t kind = chr ? L32(base, L32(base, chr + 32) + 24) : 0xFFFFFFFFu;
    uint32_t s = (self * 2654435761u) >> 26;
    for (uint32_t i = 0; i < 8; ++i, s = (s + 1) & 63) {
      uint32_t cur = g_detail[s].self.load(std::memory_order_relaxed);
      if (cur == self || (cur == 0 && g_detail[s].self.compare_exchange_strong(cur, self)) || cur == self) {
        g_detail[s].chr.store(chr, std::memory_order_relaxed);
        g_detail[s].kind.store(kind, std::memory_order_relaxed);
        g_detail[s].calls[level < 3 ? level : 3].fetch_add(1, std::memory_order_relaxed);
        break;
      }
    }
  }
  uint32_t bits = L32(base, self + 32);
  float radius;
  std::memcpy(&radius, &bits, 4);
  const int bin = !(radius >= 2) ? 0 : radius < 5 ? 1 : radius < 10 ? 2 : radius < 15 ? 3 : radius < 20 ? 4
                  : radius < 30 ? 5 : radius < 50 ? 6 : 7;
  g.radius_bins[bin].fetch_add(1, std::memory_order_relaxed);
}

// sub_8265D958(object, time, r5, r6 = queue the pose, r7, r8): morpheme's update of that object's network.
REX_HOOK_RAW(sub_8265D958) {
  if (!On()) {
    __imp__sub_8265D958(ctx, base);
    return;
  }
  const uint32_t obj = ctx.r3.u32;
  const int pose = (ctx.r6.u32 & 0xFF) != 0;
  const uint64_t t0 = NowNs();
  __imp__sub_8265D958(ctx, base);
  const uint64_t dt = NowNs() - t0;
  g.update_n[pose].fetch_add(1, std::memory_order_relaxed);
  g.update_ns[pose].fetch_add(dt, std::memory_order_relaxed);
  const uint32_t s = Slot(obj, true);
  if (s < kSlots) g_pose[s].store(uint8_t(pose), std::memory_order_relaxed);
  Report();
}

// sub_8265E418(object): the queued tasks executed.
REX_HOOK_RAW(sub_8265E418) {
  if (!On()) {
    __imp__sub_8265E418(ctx, base);
    return;
  }
  const uint32_t s = Slot(ctx.r3.u32, false);
  const int pose = s < kSlots ? g_pose[s].load(std::memory_order_relaxed) : 1;
  const uint64_t t0 = NowNs();
  __imp__sub_8265E418(ctx, base);
  g.exec_n[pose].fetch_add(1, std::memory_order_relaxed);
  g.exec_ns[pose].fetch_add(NowNs() - t0, std::memory_order_relaxed);
}

extern std::atomic<uint64_t> g_ds2_game_frames;  // src/ds2_capture.cpp

// sub_824F7700(r4 = the item's index, r5 = {object, time, array}): one object's animation, its update (vtable + 40),
// its tasks (+44 until +52 says done) and its end (+48). Only the characters' animation objects (+40 = sub_824B9E80).
REX_HOOK_RAW(sub_824F7700) {
  if (!Skip()) {
    __imp__sub_824F7700(ctx, base);
    return;
  }
  const uint32_t ctx_struct = ctx.r5.u32;
  const uint32_t obj = L32(base, ctx_struct);
  if (obj == 0 || L32(base, L32(base, obj) + 40) != 0x824B9E80u) {
    __imp__sub_824F7700(ctx, base);
    return;
  }
  Character* c = FindCharacter(L32(base, obj + 180), false);
  const uint64_t frame = g_ds2_game_frames.load(std::memory_order_relaxed);
  g_skip.items.fetch_add(1, std::memory_order_relaxed);
  SkipReport();
  if (!c) {
    __imp__sub_824F7700(ctx, base);
    return;
  }
  const uint64_t seen = c->frame.load(std::memory_order_relaxed);
  const uint32_t time = L32(base, ctx_struct + 4);
  uint32_t dt_bits = L32(base, time);
  float dt;
  std::memcpy(&dt, &dt_bits, 4);
  if (seen == frame) {  // a second item for it this frame (not seen in the census): as the game does
    __imp__sub_824F7700(ctx, base);
    return;
  }
  const uint32_t level = c->level.load(std::memory_order_relaxed);
  const bool was_skipped = c->skipped.load(std::memory_order_relaxed) != 0;
  const bool consecutive = seen + 1 == frame;
  const uint32_t parity = (c->key.load(std::memory_order_relaxed) >> 4) & 1;
  // Only the ordinary characters (kind 1: the hollows, the NPCs). 2026-11-25, the user: with every kind skipped the
  // player froze when changing the right hand's weapon (D-pad right); the one other kind seen at the forest bonfire
  // (4, kept at level 0, likely tied to the player's equipment) must stay in step with the player's network.
  const bool ordinary = c->kind.load(std::memory_order_relaxed) == 1;
  if (ordinary && (level == 0 || level == 2) && consecutive && !was_skipped && ((frame & 1) == parity) && dt > 0.0f) {
    c->kept_dt = dt;
    c->skipped.store(1, std::memory_order_relaxed);
    c->frame.store(frame, std::memory_order_relaxed);
    g_skip.skipped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  c->frame.store(frame, std::memory_order_relaxed);
  c->skipped.store(0, std::memory_order_relaxed);
  if (!was_skipped || !consecutive) {
    c->kept_dt = 0.0f;
    __imp__sub_824F7700(ctx, base);
    return;
  }
  // The frame after a skip: the item with both frames' time step, from private copies of its {object, time, array}
  // and of the time (12 bytes each) on the guest stack under the caller's frame (a back chain word at the bottom).
  const float both = dt + c->kept_dt;
  c->kept_dt = 0.0f;
  const uint32_t sp = ctx.r1.u32;
  const uint32_t nsp = (sp - 64) & ~15u;
  S32(base, nsp, sp);
  const uint32_t my_time = nsp + 16, my_struct = nsp + 32;
  uint32_t both_bits;
  std::memcpy(&both_bits, &both, 4);
  S32(base, my_time, both_bits);
  S32(base, my_time + 4, L32(base, time + 4));
  S32(base, my_time + 8, L32(base, time + 8));
  S32(base, my_struct, obj);
  S32(base, my_struct + 4, my_time);
  S32(base, my_struct + 8, L32(base, ctx_struct + 8));
  ctx.r1.u32 = nsp;
  ctx.r5.u64 = my_struct;
  __imp__sub_824F7700(ctx, base);
  ctx.r1.u32 = sp;
  g_skip.doubled.fetch_add(1, std::memory_order_relaxed);
}
