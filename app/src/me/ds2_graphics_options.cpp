// Dark Souls II: the engine's graphics settings the player may turn off (ds2-nx, 2026-11-20, the user's list: motion
// blur first; bloom and shadows next).
//
// The motion blur. The engine's camera post effect is one object (dantelion2 reflection fields, registered with their
// names by sub_82F77008 from the graphics setup sub_826386F0, the object at 4540(the graphics system)): depth of field
// and motion blur together. Its fields (offsets from the object):
//    +8  byte   the effect on (not a reflection field; sub_82F76000 does nothing when it is 0)
//    +12 float  DOF Alpha                 +44 float  Motion Blur Intensity     +48 float  Shutter Speed
//    +76/+80/+84 SniperBlur Begin / End / Alpha      +96 float  CMB Intensity (the camera motion blur)
//    +100/+104/+108 CMB Active Rot Speed / Active Move Speed / Detect Time
// Every frame sub_82F76000(r3 = the object, f1 = a weight from the caller sub_8263CB88) checks +8, then whether
// DOF Alpha * (+204) or f1 is above a threshold, and if so copies +12..+128 into a packet the render thread draws.
//
// What the motion blur costs (2026-11-20, Ryujinx: the pixel constants of two runs compared; console out/console/mb2):
// the effect is nine draws at 320x180 to 640x360 and one blended at the full render size (about 1.2 ms of GPU a
// frame at 540p); Motion Blur Intensity reaches the pixel shaders as c37.x, read by 2D5AEF64A2C971D7 (its 13-sample
// blur, 0.19 ms) and two others. At 0 every draw is still made, with the same GPU time (mb3): the motion blur is gone
// from the picture but nothing is saved. With DOF Alpha at 0 as well the engine sends no packet: none of the nine.
//
// ds2_motion_blur = false writes 0 to Motion Blur Intensity and CMB Intensity before each of these calls (the game
// may load its values again, from an area's parameters: written every frame, they stay at 0). The values the game had
// are kept and written back when the key is true again. A line every 10 s says what the object held and how many
// packets went to the render thread.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>

#include "../ds2_profiler.h"
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>

REXCVAR_DEFINE_BOOL(ds2_motion_blur, true, "DS2/Graphics",
                    "The engine's motion blur (Motion Blur Intensity and CMB Intensity of the camera post effect): "
                    "false writes 0 to both every frame");
REXCVAR_DEFINE_BOOL(ds2_depth_of_field, true, "DS2/Graphics",
                    "The engine's depth of field (DOF Alpha of the camera post effect): false writes 0 to it every "
                    "frame, and with the motion blur's own weight at 0 the engine then sends none of the effect's "
                    "nine passes (depth of field and motion blur together)");
REXCVAR_DEFINE_BOOL(ds2_motion_blur_log, true, "DS2/Graphics",
                    "A line every 10 s with the camera post effect's fields and the packets sent");

REXCVAR_DEFINE_BOOL(ds2_bloom, true, "DS2/Graphics",
                    "The engine's bloom (the HDR object's Bloom有効 switch): false writes 0 to it every frame");
// ds2-nx (2026-11-23, the CPU study's lead 8): the shadows' reach. The shadow settings object (1344(the graphics
// system), its reflection fields registered by sub_82F66040): +2464 Near, +2468 Far Fade Start, +2472 Far Fade Dist,
// +2476 / +2480 / +2484 Cascade Dist 0->1 / 1->2 / 2->3 (docs/linux-build.md, the shadows, 2026-11-20). Shorter
// distances leave the far casters out of the cascades: fewer draws for the render-list walk (the main thread), the
// game's DrawCommandThread and the render thread.
REXCVAR_DEFINE_INT32(ds2_shadow_distance, 100, "DS2/Graphics",
                     "The shadows' reach in percent of the game's (Far Fade Start / Dist and the cascade splits "
                     "scaled every frame); 100 = the game's own, lower = shadows end nearer, fewer shadow draws")
    .range(20, 100);

// ds2-nx (2026-12-03, the user; the CPU study's lead 28 of 2026-11-24 made again): the shadows' reach follows the game thread. Its
// time a frame (smoothed, ds2_profiler's) between _low_ms and _high_ms gives a reach between ds2_shadow_distance and this
// percent, straight; the reach goes there slowly (_down / _up, points a second) and stays where it is for less than two points.
// The Erista, standing still (2026-12-03): 60 % saves nothing against 100 % at the forest bonfire, the dragon bridge, the castle and in
// Majula (there it draws 3 % more), so the reach moves only when the game thread misses its 33.3 ms or nearly: 31.5 to 34 ms.
// The first version went by steps of 5 points every half second and only came back up under 26 ms, which it rarely saw.
REXCVAR_DEFINE_INT32(ds2_shadow_distance_cpu_min, 0, "DS2/Graphics",
                     "The shadows' reach driven by the game thread's time: ds2_shadow_distance up to "
                     "ds2_shadow_distance_cpu_low_ms a frame, this percent from _high_ms, in proportion between them (0 = off: "
                     "ds2_shadow_distance fixed)")
    .range(0, 100);
REXCVAR_DEFINE_DOUBLE(ds2_shadow_distance_cpu_low_ms, 31.5, "DS2/Graphics",
                      "ds2_shadow_distance_cpu_min: the game thread's time a frame up to which the reach is whole");
REXCVAR_DEFINE_DOUBLE(ds2_shadow_distance_cpu_high_ms, 34.0, "DS2/Graphics",
                      "ds2_shadow_distance_cpu_min: the game thread's time a frame from which the reach is the lowest");
REXCVAR_DEFINE_DOUBLE(ds2_shadow_distance_cpu_down, 12.0, "DS2/Graphics",
                      "ds2_shadow_distance_cpu_min: the fastest the reach goes down, points a second");
REXCVAR_DEFINE_DOUBLE(ds2_shadow_distance_cpu_up, 4.0, "DS2/Graphics",
                      "ds2_shadow_distance_cpu_min: the fastest the reach comes back up, points a second");
// The game's cascades change at 25, 100 and 200 m and the shadows end at 310 m or farther (the frame dumps): near ones are where a
// change of sharpness is seen.
REXCVAR_DEFINE_INT32(ds2_shadow_distance_parts, 15, "DS2/Graphics",
                     "What ds2_shadow_distance shortens: 1 = the shadows' end, 2 = the third cascade's end, 4 = the second's, 8 = "
                     "the first's (the sharpest, around the player)")
    .range(0, 15);

REX_EXTERN(__imp__sub_82F76000);
REX_EXTERN(__imp__sub_82F6E070);
REX_EXTERN(__imp__sub_82F66040);

namespace {

inline uint8_t* Host(uint8_t* base, uint32_t address) {
#if REX_PLATFORM_WIN32
  return base + address + (address >= 0xE0000000u ? 0x1000u : 0u);
#else
  return base + address;
#endif
}
inline float LoadF(uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, Host(base, a), 4);
  v = __builtin_bswap32(v);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
inline void StoreF(uint8_t* base, uint32_t a, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  v = __builtin_bswap32(v);
  std::memcpy(Host(base, a), &v, 4);
}

constexpr uint32_t kOn = 8, kDofAlpha = 12, kIntensity = 44, kShutter = 48, kCmbIntensity = 96;

// A field written to 0 while its key is false, and given back the game's value when the key is true again.
struct Zeroed {
  uint32_t offset;
  float kept = 0.0f;
  bool zeroed = false;
  void Apply(uint8_t* base, uint32_t obj, bool off) {
    if (off) {
      const float v = LoadF(base, obj + offset);
      if (v != 0.0f) kept = v;
      StoreF(base, obj + offset, 0.0f);
      zeroed = true;
    } else if (zeroed) {
      StoreF(base, obj + offset, kept);
      zeroed = false;
    }
  }
};

struct State {
  uint32_t object = 0;
  Zeroed intensity{kIntensity}, cmb{kCmbIntensity}, dof{kDofAlpha};
  uint64_t calls = 0;
  float f1_max = 0.0f;
  int64_t last_report = 0;
};
State g;  // the game's graphics thread only

int64_t NowS() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

namespace {

// The bloom (2026-11-20). The engine's HDR object (at 4344(the graphics system); its reflection fields registered
// by sub_82F6E070 from sub_826386F0): +32 AvgLuminance, +48 LuminanceBalance, +64 MaxLuminance, +80 Scaler, +100..+128
// the eye adaptation, +164 Bloom有効 (the bloom on), +168 ブルームアルファ (its alpha), +192..+228 its colour and
// combination factors, +232 ライトシャフト有効 (the light shafts on), +236 their alpha, +244..+280 their shape,
// +284 Starグレア有効 (the star glare on), +704 カラーグレーディング有効 (the colour grading on). The object is
// remembered when sub_82F6E070 registers it; the switch is written from the camera post effect's per-frame call.
constexpr uint32_t kBloomOn = 164, kBloomAlpha = 168, kShaftOn = 232, kShaftAlpha = 236, kStarOn = 284,
                   kGradingOn = 704;

struct ZeroedByte {
  uint32_t offset;
  uint8_t kept = 0;
  bool zeroed = false;
  void Apply(uint8_t* base, uint32_t obj, bool off) {
    uint8_t* p = Host(base, obj + offset);
    if (off) {
      if (*p) kept = *p;
      *p = 0;
      zeroed = true;
    } else if (zeroed) {
      *p = kept;
      zeroed = false;
    }
  }
};

std::atomic<uint32_t> g_hdr{0};
ZeroedByte g_bloom{kBloomOn};

// ds2-nx (2026-11-23, ds2_shadow_distance): a float the game may load again (an area's parameters): the value written
// is remembered, and anything else found there is the game's new value.
struct Scaled {
  uint32_t offset;
  float game = 0.0f, written = 0.0f;
  bool scaled = false;
  void Apply(uint8_t* base, uint32_t obj, float factor) {
    const float v = LoadF(base, obj + offset);
    if (!scaled || v != written) game = v;
    if (factor >= 1.0f) {
      if (scaled) StoreF(base, obj + offset, game);
      scaled = false;
      return;
    }
    written = game * factor;
    StoreF(base, obj + offset, written);
    scaled = true;
  }
};
std::atomic<uint32_t> g_shadow{0};
Scaled g_shadow_fields[5] = {{2468}, {2472}, {2476}, {2480}, {2484}};
std::atomic<bool> g_shadow_whole{false};  // the settings registered again (a load): the reach starts whole
constexpr int32_t kShadowParts[5] = {1, 1, 8, 4, 2};  // ds2_shadow_distance_parts

// ds2_shadow_distance_cpu_min: once a frame, the reach in percent.
float ShadowReach(float whole, float lowest) {
  static float reach = 0.0f, ms = 0.0f, min_seen = 1000.0f, max_seen = 0.0f;
  static double sum = 0.0;
  static uint32_t frames = 0;
  static bool moving = false;
  static std::chrono::steady_clock::time_point last{}, report{};
  const auto now = std::chrono::steady_clock::now();
  if (reach <= 0.0f || reach > whole) reach = whole;
  const float seconds = std::min(std::chrono::duration<float>(now - last).count(), 0.1f);
  last = now;
  if (g_shadow_whole.exchange(false, std::memory_order_relaxed)) reach = whole, ms = 0.0f;
  // Over ~2 s: a hitch does not move the shadows.
  if (const float now_ms = ds2::profiler::g_game_ms_ema.load(std::memory_order_relaxed); now_ms > 0.0f)
    ms = ms <= 0.0f ? std::min(now_ms, float(REXCVAR_GET(ds2_shadow_distance_cpu_low_ms))) : ms + (now_ms - ms) * seconds / 2.0f;
  if (ms > 0.0f) {
    const float low = float(REXCVAR_GET(ds2_shadow_distance_cpu_low_ms));
    const float high = std::max(float(REXCVAR_GET(ds2_shadow_distance_cpu_high_ms)), low + 0.1f);
    const float load = std::clamp((ms - low) / (high - low), 0.0f, 1.0f);
    const float target = whole + (lowest - whole) * load;
    const float away = target - reach;
    // Two points to set off, then on to the target: a steady load leaves the cascades still.
    if (std::abs(away) > 2.0f) moving = true;
    if (moving) {
      reach += std::clamp(away, -float(REXCVAR_GET(ds2_shadow_distance_cpu_down)) * seconds,
                          float(REXCVAR_GET(ds2_shadow_distance_cpu_up)) * seconds);
      if (std::abs(target - reach) < 0.25f) moving = false;
    }
  }
  min_seen = std::min(min_seen, reach);
  max_seen = std::max(max_seen, reach);
  sum += reach;
  ++frames;
  if (now - report >= std::chrono::seconds(10)) {
    if (report != std::chrono::steady_clock::time_point{})
      REXLOG_INFO("[shadows] the reach over 10 s: {:.0f} % ({:.0f} to {:.0f}), game thread {:.1f} ms (ds2_shadow_distance_cpu_min)",
                  sum / frames, min_seen, max_seen, ms);
    report = now;
    min_seen = 1000.0f;
    max_seen = 0.0f;
    sum = 0.0;
    frames = 0;
  }
  return reach;
}

}  // namespace

REX_HOOK_RAW(sub_82F66040) {
  const uint32_t obj = ctx.r3.u32;
  __imp__sub_82F66040(ctx, base);
  g_shadow_whole.store(true, std::memory_order_relaxed);
  if (g_shadow.exchange(obj, std::memory_order_relaxed) != obj) {
    for (Scaled& f : g_shadow_fields) f.scaled = false;
    REXLOG_INFO("[shadows] the settings at {:#010x}: Near {:.1f}, Far Fade Start {:.1f}, Far Fade Dist {:.1f}, "
                "Cascade Dist {:.1f} / {:.1f} / {:.1f} (ds2_shadow_distance {} %)",
                obj, LoadF(base, obj + 2464), LoadF(base, obj + 2468), LoadF(base, obj + 2472), LoadF(base, obj + 2476),
                LoadF(base, obj + 2480), LoadF(base, obj + 2484), REXCVAR_GET(ds2_shadow_distance));
  }
}

REX_HOOK_RAW(sub_82F6E070) {
  const uint32_t obj = ctx.r3.u32;
  __imp__sub_82F6E070(ctx, base);
  g_hdr.store(obj, std::memory_order_relaxed);
  REXLOG_INFO("[bloom] the HDR object at {:#010x}: bloom {:02X} {:02X} {:02X} {:02X} alpha {:.3f}, light shafts {:02X} "
              "alpha {:.3f}, star glare {:02X}, colour grading {:02X}",
              obj, *Host(base, obj + kBloomOn), *Host(base, obj + kBloomOn + 1), *Host(base, obj + kBloomOn + 2),
              *Host(base, obj + kBloomOn + 3), LoadF(base, obj + kBloomAlpha), *Host(base, obj + kShaftOn),
              LoadF(base, obj + kShaftAlpha), *Host(base, obj + kStarOn), *Host(base, obj + kGradingOn));
}

REX_HOOK_RAW(sub_82F76000) {
  const uint32_t obj = ctx.r3.u32;
  const bool off = !REXCVAR_GET(ds2_motion_blur);
  const bool dof_off = !REXCVAR_GET(ds2_depth_of_field);
  if (obj != g.object) {
    g.object = obj;
    g.intensity.zeroed = g.cmb.zeroed = g.dof.zeroed = false;
  }
  g.intensity.Apply(base, obj, off);
  g.cmb.Apply(base, obj, off);
  g.dof.Apply(base, obj, dof_off);
  const uint32_t hdr = g_hdr.load(std::memory_order_relaxed);
  if (hdr) g_bloom.Apply(base, hdr, !REXCVAR_GET(ds2_bloom));
  if (const uint32_t shadow = g_shadow.load(std::memory_order_relaxed)) {
    float percent = float(REXCVAR_GET(ds2_shadow_distance));
    if (const int32_t lowest = REXCVAR_GET(ds2_shadow_distance_cpu_min); lowest > 0 && float(lowest) < percent)
      percent = ShadowReach(percent, float(lowest));
    const int32_t parts = REXCVAR_GET(ds2_shadow_distance_parts);
    for (int i = 0; i < 5; ++i) g_shadow_fields[i].Apply(base, shadow, (parts & kShadowParts[i]) ? percent / 100.0f : 1.0f);
  }
  ++g.calls;
  const float f1 = float(ctx.f1.f64);
  if (f1 > g.f1_max) g.f1_max = f1;
  if (REXCVAR_GET(ds2_motion_blur_log)) {
    const int64_t now = NowS();
    if (now - g.last_report >= 10) {
      g.last_report = now;
      REXLOG_INFO("[motion blur] {} calls; object {:#010x}: on {}, DOF Alpha {:.3f}, Motion Blur Intensity {:.3f}, "
                  "Shutter Speed {:.3f}, CMB Intensity {:.3f}, f1 max {:.3f} (ds2_motion_blur {}, ds2_depth_of_field {}, kept "
                  "{:.3f} / {:.3f} / {:.3f})",
                  g.calls, obj, *Host(base, obj + kOn), LoadF(base, obj + kDofAlpha), LoadF(base, obj + kIntensity),
                  LoadF(base, obj + kShutter), LoadF(base, obj + kCmbIntensity), g.f1_max, off ? "off" : "on",
                  dof_off ? "off" : "on", g.intensity.kept, g.cmb.kept, g.dof.kept);
      if (hdr)
        REXLOG_INFO("[bloom] bloom {:02X} {:02X} {:02X} {:02X} alpha {:.3f}, light shafts {:02X} alpha {:.3f}, star "
                    "glare {:02X}, colour grading {:02X} (ds2_bloom {}, kept {:02X})",
                    *Host(base, hdr + kBloomOn), *Host(base, hdr + kBloomOn + 1), *Host(base, hdr + kBloomOn + 2),
                    *Host(base, hdr + kBloomOn + 3), LoadF(base, hdr + kBloomAlpha), *Host(base, hdr + kShaftOn),
                    LoadF(base, hdr + kShaftAlpha), *Host(base, hdr + kStarOn), *Host(base, hdr + kGradingOn),
                    REXCVAR_GET(ds2_bloom) ? "on" : "off", g_bloom.kept);
      g.calls = 0;
      g.f1_max = 0.0f;
    }
  }
  __imp__sub_82F76000(ctx, base);
}
