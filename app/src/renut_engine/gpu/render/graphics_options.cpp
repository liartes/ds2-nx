/**
 * @file    gpu/render/graphics_options.cpp
 */
#include "renut_engine/gpu/render/graphics_options.h"

#include <cstdlib>
#include <string>

#include <rex/cvar.h>
#include <rex/types.h>

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/guest/widescreen.h"
#include "renut_engine/gpu/render/format.h"

REXCVAR_DEFINE_STRING(renut_shadow_resolution, "Resolution", "Nuts&Bolts/Graphics",
                      "Shadow map resolution, as a multiple of the console's: Resolution follows "
                      "renut_resolution; 1x is the console's; 2x, 3x and 4x are sharper.")
    .allowed({"Resolution", "1x", "2x", "3x", "4x"});

REXCVAR_DEFINE_STRING(renut_ambient_occlusion, "Half", "Nuts&Bolts/Graphics",
                      "Ambient occlusion (SSAO) resolution: Half the screen's, as on the console, "
                      "or Full.")
    .allowed({"Half", "Full"});

REXCVAR_DEFINE_STRING(renut_anisotropic_filtering, "Game", "Nuts&Bolts/Graphics",
                      "Anisotropic texture filtering: the game's own, or at least 2x, 4x, 8x or "
                      "16x.")
    .allowed({"Game", "2x", "4x", "8x", "16x"});

// sa2-nx (2026-10-20): "Game" by default: SA2's picture stays the console's (16-bit buffers change it).
REXCVAR_DEFINE_STRING(renut_post_process_precision, "Game", "Nuts&Bolts/Graphics",
                      "Precision of the bloom, depth of field and SSAO buffers: Game keeps the "
                      "console's 8 bits (faint glow shows as blobs sliding over dark areas), High "
                      "uses 16 bits.")
    .allowed({"Game", "High"});

// ds2-nx (2026-11-21): below the console's resolution (the dynamic 540p / 480p), the shadow maps stay at the console's
// size. Dark Souls II's cascades are 800x800 (D24S8) and its depth bias and filter taps are made for that size: at
// 540p they were drawn 600x600, and close-ups (the Fire Keepers' cutscene) showed blocky self-shadowing and stripes on
// the floor. Costs ~0.1 ms of GPU at 540p (the four cascades 0.135 ms at 600x600).
REXCVAR_DEFINE_BOOL(ds2_shadow_console_scale, true, "DS2",
                    "Shadow maps keep the console's size when the render resolution is below 720p (dynamic 540p / "
                    "480p); false = they follow the render resolution");

// ds2-nx (2026-11-21): the interface at the screen's resolution. Below 720p (the dynamic 540p / 480p) the screen-sized
// 8_8_8_8 targets (the tone map's output, where the game then draws its menus, text and HUD) stay at the console's
// 1280x720: the scene is enlarged once by the tone map's sampling and the 2D is drawn sharp. Experimental.
REXCVAR_DEFINE_BOOL(ds2_ui_native, false, "DS2",
                    "Below 720p, the screen-sized 8-bit targets (tone map output, menus, text, HUD) stay at 1280x720 "
                    "so the interface is drawn sharp; the 3D scene keeps the lower resolution");

// ds2-nx (2026-11-21): the depth targets of the post-processing buffers' size (a quarter of the screen or less) at the
// console's scale, as their colour targets are (IsPostProcessBuffer). At 540p such a depth was drawn at 0.75x under a
// 1x colour target: the pass's depth test read a smaller, shifted image (the depth of field's patches of blur in
// Majula, out/console/play1121).
REXCVAR_DEFINE_BOOL(ds2_post_depth_console_scale, true, "DS2",
                    "Depth targets of a quarter of the screen or less keep the console's scale like the "
                    "post-processing colour targets they are drawn with; false = they follow the render resolution");

// ds2-nx (2026-11-22): below 720p, every square target of 512 pixels or more at the console's size. The point lights'
// shadow cube (the hearth's fire) is drawn into a 1024x1024 D24FS8 depth with an 8_8_8_8 colour target: not a D24S8
// cascade, so IsShadowMap left it at the render scale (768x768 at 540p) while the game's shaders read its 256x256
// tiles from the atlas they are resolved into as 256-texel faces: the flickering streak of light on the hut's wall.
// A 16:9 game's square targets are shadow maps and atlases, never the screen.
REXCVAR_DEFINE_BOOL(ds2_square_console_scale, true, "DS2",
                    "Below 720p, square render targets of 512 pixels or more (the point lights' shadow cube, atlases) "
                    "keep the console's size");

namespace renut::gpu {

namespace {

// D3DFORMAT low bits of D3DFMT_D24S8 (the shadow maps; the scene's depth is
// D24FS8).
constexpr u32 kFormatD24S8 = 22;
// The SSAO targets' EDRAM base (sub_82370560).
constexpr u32 kAmbientOcclusionEdramBase = 1864;
// The game's screen height (widescreen.h).
constexpr u32 kGuestScreenHeight = 720;

bool IsShadowMap(const d3d::SurfaceDesc &desc, u32 width, u32 height) {
  if (width != height)
    return false;
  if ((u32(desc.Format) & 0x3F) == kFormatD24S8)
    return width == 512 || width == 768 || width == 800 || width == 1024 || width == 1600;  // ds2-nx: 800, 1600
  // The local lights' depth, converted for their atlas.
  return !d3d::IsDepthFormat(desc.Format) && width == 512 &&
         GpuColorFormat((u32(desc.ColorInfo) >> 16) & 0xF) == GpuColorFormat::Fmt16_16_Float;
}

bool IsAmbientOcclusion(const d3d::SurfaceDesc &desc, u32 width, u32 height) {
  return !d3d::IsDepthFormat(desc.Format) && width == 640 && height == 360 &&
         (u32(desc.ColorInfo) & 0xFFF) == kAmbientOcclusionEdramBase;
}

// A quarter of the screen or less: the post-processing buffers (depth of
// field and bloom, 320x180 down to 20x11 at 1280x720). Their blurs average a
// few taps 2 of their own texels apart, made for buffers box-downsampled from
// the screen; rendered at a higher scale, the buffers keep detail those taps
// step over, so edges come out as ghost copies rather than blurred.
bool IsPostProcessBuffer(const d3d::SurfaceDesc &desc, u32 width, u32 height) {
  return !d3d::IsDepthFormat(desc.Format) && width * 4 <= GuestScreenWidth() &&
         height * 4 <= kGuestScreenHeight;
}

// Half the screen or less, single-sampled, 8_8_8_8: the bloom's bright pass
// (640x360) and the post-processing buffers below it, and the SSAO targets.
bool IsLowPrecisionPostTarget(const d3d::SurfaceDesc &desc) {
  const u32 width = d3d::SurfaceWidth(desc.Size);
  const u32 height = d3d::SurfaceHeight(desc.Size);
  return !d3d::IsDepthFormat(desc.Format) && ((u32(desc.SurfaceInfo) >> 16) & 3) == 0 &&
         width * 2 <= GuestScreenWidth() && height * 2 <= kGuestScreenHeight &&
         GpuColorFormat((u32(desc.ColorInfo) >> 16) & 0xF) == GpuColorFormat::Fmt8_8_8_8;
}

// The options as LatchGraphicsOptionsLocked last read them: the draw path
// asks for every target and sampler of every draw, too often for the
// settings' strings.
struct Latched {
  bool shadow_follows_resolution = true;
  RenderScale shadow_scale;
  bool full_ambient_occlusion = false;
  uint32_t min_anisotropy = 1;
  bool high_precision_post = true;
  bool shadow_console_below_1x = true;
  bool ui_native = false;
  bool post_depth_console = true;
  bool square_console = true;  // ds2-nx (2026-11-22): ds2_square_console_scale
};
Latched g_latched;

} // namespace

void LatchGraphicsOptionsLocked() {
  const std::string &shadows = REXCVAR_GET(renut_shadow_resolution);
  g_latched.shadow_follows_resolution = shadows == "Resolution" || shadows.empty();
  g_latched.shadow_scale = {};
  if (!g_latched.shadow_follows_resolution)
    RenderScale::FromRatio(uint32_t(std::atoi(shadows.c_str())), 1, g_latched.shadow_scale);
  g_latched.full_ambient_occlusion = REXCVAR_GET(renut_ambient_occlusion) == "Full";
  // banjo-nx (2026-10-18): deko3d draws every target at the console's scale (its shaders are made for 1x, pass scale1
  // of tools/deko3d_glsl_opt.py): shadow maps follow the resolution (1x) and the ambient occlusion is the game's.
  // sa2-nx (1.0.3.1): kept: on deko3d the shadow maps follow the render resolution (1.5x at 1080p docked, with the
  // package made without scale1) and the ambient occlusion is the game's, SA2's defaults on every back end.
  if (IsDeko3D()) {
    g_latched.shadow_follows_resolution = true;
    g_latched.shadow_scale = {};
    g_latched.full_ambient_occlusion = false;
  }
  const int anisotropy = std::atoi(REXCVAR_GET(renut_anisotropic_filtering).c_str());
  g_latched.min_anisotropy = anisotropy >= 2 ? uint32_t(anisotropy) : 1;
  g_latched.high_precision_post = REXCVAR_GET(renut_post_process_precision) != "Game";
  g_latched.shadow_console_below_1x = REXCVAR_GET(ds2_shadow_console_scale);
  g_latched.ui_native = REXCVAR_GET(ds2_ui_native);
  g_latched.post_depth_console = REXCVAR_GET(ds2_post_depth_console_scale);
  g_latched.square_console = REXCVAR_GET(ds2_square_console_scale);
}

RenderScale SurfaceRenderScale(const d3d::SurfaceDesc &desc, RenderScale resolution) {
  if ((u32(desc.SurfaceInfo) >> 16) & 3)
    return resolution;  // multisampled: the scene's
  const u32 width = d3d::SurfaceWidth(desc.Size);
  const u32 height = d3d::SurfaceHeight(desc.Size);
  if (IsShadowMap(desc, width, height)) {
    if (g_latched.shadow_console_below_1x && resolution.Factor() < 1.0f)
      return {};  // ds2-nx (2026-11-21): ds2_shadow_console_scale
    return g_latched.shadow_follows_resolution ? resolution : g_latched.shadow_scale;
  }
  // ds2-nx (2026-11-22, ds2_square_console_scale): the colour and depth of a square target the same way.
  if (g_latched.square_console && resolution.Factor() < 1.0f && width == height && width >= 512)
    return {};
  if (g_latched.full_ambient_occlusion && IsAmbientOcclusion(desc, width, height))
    return resolution.Times(2);
  if (IsPostProcessBuffer(desc, width, height))
    return {};  // the console's
  // ds2-nx (2026-11-21, ds2_post_depth_console_scale): their depth targets too.
  if (g_latched.post_depth_console && d3d::IsDepthFormat(desc.Format) && width * 4 <= GuestScreenWidth() &&
      height * 4 <= kGuestScreenHeight)
    return {};
  // ds2-nx (2026-11-21, ds2_ui_native): the screen-sized 8-bit targets at the console's scale below 1x.
  if (g_latched.ui_native && resolution.Factor() < 1.0f && !d3d::IsDepthFormat(desc.Format) &&
      width == GuestScreenWidth() && height == kGuestScreenHeight &&
      GpuColorFormat((u32(desc.ColorInfo) >> 16) & 0xF) == GpuColorFormat::Fmt8_8_8_8)
    return {};
  return resolution;
}

plume::RenderFormat SurfaceColorFormat(const d3d::SurfaceDesc &desc) {
  // 16-bit unorm keeps 8-bit's clamping to [0, 1], which the game's blends
  // and shaders were made for.
  if (g_latched.high_precision_post && IsLowPrecisionPostTarget(desc))
    return plume::RenderFormat::R16G16B16A16_UNORM;
  return ColorTargetFormat(GpuColorFormat((u32(desc.ColorInfo) >> 16) & 0xF));
}

uint32_t MinAnisotropy() {
  return g_latched.min_anisotropy;
}

} // namespace renut::gpu
