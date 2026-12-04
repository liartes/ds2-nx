// ds2-nx (2026-12-02, docs/gpu-leads-2026-11-27.md "PS 0FC83C1F"): the game's effect shaders are uber-shaders whose options
// are constants: colour multipliers of 1, offsets of 0, modes off. The compiled shader does all of that arithmetic at every
// pixel. Here a draw whose listed registers hold exactly the listed values (bit for bit) takes a variant compiled with them as
// literals: uam folds what they feed (0FC83C1F, the mist of the dragon bridge: 306 -> 126 instructions, 22 -> 16 registers).
// Any other value: today's variant. The same result but for roundings in the last place (a product folded away may join a
// fused multiply-add).
//
// The key's reserved bits 4-11 (draw.cpp, pipeline.cpp) -> specialization constant 916 = entry -> plume's loadVariant
// gives the variant's text to Apply before it is hashed and compiled: no change to the installed shader package.
#include "renut_engine/gpu/render/ds2_const_fold.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>
#include <atomic>
#include <chrono>

#include <fmt/format.h>

#include <rex/cvar.h>

#include "renut_engine/gpu/log.h"

REXCVAR_DEFINE_INT32(ds2_const_fold, 0, "DS2/GPU",
                    "deko3d: the listed pixel shaders (render/ds2_const_fold.cpp and its table) drawn with a variant that has their neutral "
                    "constants (x 1, + 0, modes off) folded, when the draw's constants are exactly those: 0 = off, 1 = on, "
                    "2 = a test, off and on in turn every 10 s, 3 = a measure: the fog volumes without their arithmetic (wrong), "
                    "4 = each answer kept from the draw before checked")
    .range(0, 4)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace ds2::const_fold {
namespace {
// 0FC83C1F38479BB0: mist, smoke and dust sprites faded by the scene's depth. Read off the frame dumps: the dragon bridge
// (2026-12-02, Ryujinx cfd-1202) and the Drangleic castle area (2026-11-27..29). Each entry: what every set seen has (the
// core), then a mode; the last one the core alone. Not listed: p0 (camera), p14 (fog), p201 (tint), p211 / p212 (texture
// scales), p213, p215 (screen), p224. 292 instructions -> 126, 95, 115, 117, 206.
#define DS2_MIST_CORE                                                                                                   \
  {202, {1, 0, 0, 1}}, {204, {1, 1, 1, 1}}, {205, {0, 0, 0, 0}}, {207, {0, 0, 0, 0}}, {208, {1, 1, 1, 1}},              \
      {209, {1, 1, 1, 1}}, {210, {1, 1, 1, 1}}, {218, {0, 0, 0, 0}}, {219, {0, 0, 0, 0}}, {220, {1, 1, 1, 1}}
constexpr Reg kMistA[] = {
    {203, {0, 0, 1, 0}}, {206, {1, 1, 1, 1}}, {216, {1, 0, 0, 0}}, {217, {0, 0, 0, 1}}, DS2_MIST_CORE};
constexpr Reg kMistB[] = {
    {203, {0, 1, 0, 0}}, {206, {1, 1, 1, 0}}, {216, {1, 0, 0, 0}}, {217, {0, 0, 0, 1}}, DS2_MIST_CORE};
constexpr Reg kMistC[] = {
    {203, {0, 1, 0, 0}}, {206, {1, 1, 1, 0}}, {216, {1, 0, 0, 0}}, {217, {1, 1, 1, 1}}, DS2_MIST_CORE};
constexpr Reg kMistD[] = {
    {203, {1, 0, 0, 0}}, {206, {1, 1, 1, 1}}, {216, {0, 0, 0, 0}}, {217, {1, 1, 1, 1}}, DS2_MIST_CORE};
constexpr Reg kMistCore[] = {DS2_MIST_CORE};
#include "renut_engine/gpu/render/ds2_const_fold_table.inc"
constexpr uint64_t kMist = 0x0FC83C1F38479BB0ull;
// 2A65512B7C8383EA: the fog volumes of the Shaded Woods (six a frame, each over most of the screen, 3.35 ms of GPU at 720p on the
// Erista, cp0m-1202): the volume's front and back depths (320x180, 24 bits in RGB), the scene's depth, the point's place
// in the world for the height fog, the opacity. The game's arithmetic with what does nothing left out, when p186 is the plain
// 1, 1, 1/1280, 1/720 and the colour (p185) is within 0..1: the face's sign under an abs, reciprocals clamped against a
// division by zero that the projection's numbers cannot give, * 1 and - 1 + 1. 116 instructions -> 80. Against the original on
// the build machine's GPU, 262,144 pixels for each of the six volumes' constants: alpha within 0.000064 (fog.py of 2026-12-02).
constexpr Reg kFogRegs[] = {{186, {1, 1, 1.0f / 1280.0f, 1.0f / 720.0f}}};
constexpr char kFogFrom[] = "    vec4 _126 = vec4(g_UboPixel.v[255u].xy, 0.0, 1.0);";
constexpr char kFogTo[] = "    float _571 = ";
constexpr char kFogText[] = R"glsl(    vec2 fog_uv = abs(((gl_FragCoord.xy / vec2(uintBitsToFloat(g_UboShared.v[83u].z))) - vec2(0.5)) - vec2(uintBitsToFloat(g_UboShared.v[84u].x), uintBitsToFloat(g_UboShared.v[84u].y))) * g_UboPixel.v[186u].zw;
    vec4 fog_front = texture(dk_tex_b0, fog_uv);
    vec3 fog_back = texture(dk_tex_b1, fog_uv).xyz;
    float fog_d = min(((fog_front.x * g_UboPixel.v[255u].x) + (fog_front.y * g_UboPixel.v[255u].y)) + fog_front.z, 1.0 - texture(dk_tex_b2, fog_uv).x);
    float fog_b = ((fog_back.x * g_UboPixel.v[255u].x) + (fog_back.y * g_UboPixel.v[255u].y)) + fog_back.z;
    vec4 fog_p = vec4(fog_uv * 2.0 - vec2(1.0), fog_d, 1.0);
    vec3 fog_v = vec3(dot(g_UboPixel.v[180u], fog_p), dot(g_UboPixel.v[181u], fog_p), dot(g_UboPixel.v[182u], fog_p)) * (1.0 / dot(g_UboPixel.v[183u], fog_p)) - g_UboPixel.v[192u].xyz;
    float fog_l = (1.0 / (g_UboPixel.v[32u].x - fog_b) - 1.0 / (g_UboPixel.v[32u].x - fog_d)) * g_UboPixel.v[32u].y;
    float fog_h = g_UboPixel.v[193u].w * fog_v.y;
    float fog_f = (g_UboPixel.v[254u].z > abs(fog_h)) ? g_UboPixel.v[254u].x : ((1.0 - exp2(-fog_h)) / fog_h);
    float fog_a = 1.0 - exp2(-((fog_f * g_UboPixel.v[193u].z) * sqrt(dot(fog_v, fog_v))));
    float _565 = clamp(g_UboPixel.v[185u].w * clamp((fog_a * fog_l) * ((fog_front.w * fog_front.w) * fog_front.w), 0.0, 1.0), 0.0, 1.0);
)glsl";
// ds2_const_fold = 3, a measure: the three fetches and next to no arithmetic (a wrong picture).
constexpr char kFogNothing[] = R"glsl(    vec2 fog_uv = gl_FragCoord.xy * g_UboPixel.v[186u].zw;
    float _565 = texture(dk_tex_b0, fog_uv).x * texture(dk_tex_b1, fog_uv).x * texture(dk_tex_b2, fog_uv).x * 0.1;
)glsl";
// FA107287E1D18229 (the tone mapping, the last pass over the whole screen) and EE8ADD636642387A (the bright parts, 640x360): the
// game reads its HDR scene's 7e3 texels as 10-bit codes (word 0: the 7e3 code flag and exp_adjust 3) and makes the float
// again by itself. Here the scene is a float target, so the translation makes the code from the float, with a test of the word for
// each of the five fetches, and the game's arithmetic the float from the code: 292 instructions, 124. The two written
// together: the code rounded as before (half to even), 2^floor(w) * (1 + fract(w)) as the float whose bits are w * 2^23
// + 1.0's: 77 and 68. Against the original on the build machine's GPU (scenes from 2^-12 to 64, filtered): one value of
// 262,144 a code apart (a rounding tie), the others the same within 1e-6 (2026-12-02).
#define DS2_HDR_TEXT R"glsl(    vec3 hdr_v = min(max(texture(dk_tex_b0, DK_IN_in_var_TEXCOORD0.xy).xyz, vec3(0.0)), vec3(31.875));
    vec3 hdr_w = roundEven(mix(vec3(floatBitsToInt(hdr_v) - ivec3(1040187392)) * 0.0000152587890625, hdr_v * 512.0, lessThan(hdr_v, vec3(0.25)))) * 0.0078201368451118469;
    vec3 hdr_c = mix(intBitsToFloat(ivec3(hdr_w * 8388608.0) + ivec3(1065353216)), hdr_w * 2.0, lessThan(hdr_w, vec3(1.0))) * 0.03125;
)glsl"
constexpr char kToneFrom[] = "    vec4 _120 = texture(dk_tex_b0, DK_IN_in_var_TEXCOORD0.xy);";
constexpr char kToneTo[] = "    float _539 = ";
constexpr char kToneText[] = DS2_HDR_TEXT R"glsl(    vec3 hdr_t = hdr_c * (vec3(1.0) / (hdr_c + vec3(g_UboPixel.v[254u].w)));
    vec3 _535 = vec3(texture(dk_tex_b2, vec2(hdr_t.x, 0.5)).x, texture(dk_tex_b2, vec2(hdr_t.y, 0.5)).y, texture(dk_tex_b2, vec2(hdr_t.z, 0.5)).z) * 2.0 + texture(dk_tex_b1, DK_IN_in_var_TEXCOORD0.xy).xyz;
)glsl";
// 67344BB415EC911C (2026-12-03): the tone mapping of the DLC's areas, with their colour grading: the colour looked up in a 16x16x16 table
// (a 2D array with ds2_volume_as_layers).
constexpr char kGradeText[] = DS2_HDR_TEXT R"glsl(    vec3 hdr_t = hdr_c * (vec3(1.0) / (hdr_c + vec3(g_UboPixel.v[254u].w)));
    vec3 hdr_l = vec3(texture(dk_tex_b2, vec2(hdr_t.x, 0.5)).x, texture(dk_tex_b2, vec2(hdr_t.y, 0.5)).y, texture(dk_tex_b2, vec2(hdr_t.z, 0.5)).z) * 2.0 + texture(dk_tex_b1, DK_IN_in_var_TEXCOORD0.xy).xyz;
    vec3 lut_p = (hdr_l * 0.9375) + vec3(0.03125);
    float lut_z = clamp((lut_p.z * 16.0) - 0.5, 0.0, 15.0);
    float lut_k = floor(lut_z);
    vec4 _714 = ((g_UboShared.v[9u].y & 2147483648u) != 0u)
                    ? mix(textureLod(dk_tex_b3, vec3(lut_p.xy, lut_k), 0.0), textureLod(dk_tex_b3, vec3(lut_p.xy, min(lut_k + 1.0, 15.0)), 0.0), vec4(lut_z - lut_k))
                    : textureLod(dk_tex_b4, lut_p, 0.0);
)glsl";
constexpr char kBrightFrom[] = "    vec4 _112 = texture(dk_tex_b0, DK_IN_in_var_TEXCOORD0.xy);";
constexpr char kBrightTo[] = "    float _244 = ";
constexpr char kBrightText[] = DS2_HDR_TEXT "    vec3 _234 = hdr_c;\n";
// In the texts below a bindless texture's size is asked with the texture's number alone, as the translation does: Ryujinx answers
// otherwise when the sampler's number is in the handle, and the two pictures then differ there (a shadow on the floor right of
// Drangleic's bonfire, which the console shows with the game's shader and with this one, 2026-12-02).
// 0FFCA92DD78CEC9D (the shadow mask, 640x360): nine point fetches of the cascades' atlas around the pixel, each with its own position
// made from the atlas's size, compared and weighted 1 - f, 1, f on each axis. That sum is the one of four bilinear 2x2
// comparisons: four gathers at the corners of the middle texel read the same nine texels. And the cascade's rows
// without the clamps of an index that is 36 to 55. 240 instructions -> 153, 12 texture operations -> 7; the same within
// 0.0000001 on the build machine's GPU with three dumps' matrices (2026-12-02).
// 2026-12-03 (ds2_cascade_handover, render/draw.cpp): the atlas's quarters as four images of 800x800 in slots that follow one
// another, told from the atlas (1600x1600) by their size.
constexpr Patch kShadowPatches[] = {
    {"    precise float _30 = 4.0 * _29;", "    vec4 _312 = ", R"glsl(    int sh_c = int(_29) * 4;
    vec4 _276 = g_UboPixel.v[sh_c + 36];
    vec4 _286 = g_UboPixel.v[sh_c + 37];
    vec4 _297 = g_UboPixel.v[sh_c + 38];
    vec4 _308 = g_UboPixel.v[sh_c + 39];
    vec4 _278;
    _278.z = _276.z;
    _188.w = _286.z;
    _188.z = _297.z;
)glsl", "    int _1803 = ", "    vec4 _1936 = ", "_29=_1780 _276=_1817 _286=_1834 _297=_1867 _308=_1900 _278=_5857 _188=_1422"},
    {"    uint _392;\n", "    float _1176 = ", R"glsl(    _341.y = _382.w;
    vec2 sh_size = vec2(textureSize(sampler2D(uvec2(g_UboShared.v[3u].x & 1048575u, 0u)), 0));
    vec2 sh_q = vec2(0.0);
    float sh_m = 1.0;
    if (sh_size.x < 1200.0)
    {
        sh_q = clamp(floor(_341.wz * 2.0), vec2(0.0), vec2(1.0));
        sh_m = 2.0;
        sh_size *= 2.0;
    }
    uvec2 sh_t = dkh(g_UboShared.v[3u].x + uint(sh_q.x + (2.0 * sh_q.y)), g_UboShared.v[27u].x);
    vec2 sh_p = _341.wz * sh_size;
    vec2 sh_k = floor(sh_p);
    vec2 sh_f = sh_p - sh_k;
    vec2 sh_i = vec2(1.0) / sh_size;
    vec2 sh_a = sh_k * sh_i;
    vec2 sh_b = sh_a + sh_i;
    vec4 sh_s = vec4(greaterThan(textureGather(sampler2D(sh_t), (sh_a * sh_m) - sh_q), _341.xxxx))
              + vec4(greaterThan(textureGather(sampler2D(sh_t), (vec2(sh_b.x, sh_a.y) * sh_m) - sh_q), _341.xxxx))
              + vec4(greaterThan(textureGather(sampler2D(sh_t), (vec2(sh_a.x, sh_b.y) * sh_m) - sh_q), _341.xxxx))
              + vec4(greaterThan(textureGather(sampler2D(sh_t), (sh_b * sh_m) - sh_q), _341.xxxx));
)glsl", "    uint _2945;\n", "    float _2352 = ", "_341=_2092 _382=_5776"},
    {"    vec4 _489;\n", "    _341.x = ((clamp(", R"glsl(    vec2 sh_x = mix(sh_s.wx, sh_s.zy, sh_f.xx);
    vec2 _1147 = vec2(0.0, mix(sh_x.x, sh_x.y, sh_f.y));
    vec2 _1152 = vec2(0.0);
    vec2 _1138 = vec2(0.0);
)glsl", "    vec4 _5779;\n", "    _2092.x = ((clamp(", "_1147=_2279 _1152=_2289 _1138=_2260"},
};
// 0924A1653A86CC29 (the point lights: the one around the player lights 6 to 20 m, and with the camera inside its volume the whole
// screen is drawn) and 123BD960F106C5B7 (a point light with its shadows, a cube laid out in an atlas). Beyond the light's reach the
// fall-off is 0 and the output exactly 1, which the blend (the target times the output) leaves as it is: the normal, the
// shadows and the lighting only where the fall-off is over 0. The four shadow fetches around the point are one gather.
// The same within 0.000003 on the build machine's GPU (2026-12-02).
constexpr Patch kLightPatches[] = {{"    vec4 _180 = texture(", "    float _543 = ", R"glsl(    float _389 = uintBitsToFloat(g_UboShared.v[83u].w);
    float lt_w = clamp(1.0 / DK_IN_in_var_TEXCOORD0.w, -_389, _389);
    vec4 lt_p = vec4(lt_w * DK_IN_in_var_TEXCOORD0.xy, 1.0 - texture(dk_tex_b1, _161.zw).x, 1.0);
    vec3 lt_v = vec3(dot(g_UboPixel.v[32u], lt_p), dot(g_UboPixel.v[33u], lt_p), dot(g_UboPixel.v[34u], lt_p)) * clamp(1.0 / dot(g_UboPixel.v[35u], lt_p), -_389, _389);
    vec3 lt_l = g_UboPixel.v[48u].xyz - lt_v;
    float lt_q = dot(lt_l, lt_l);
    float lt_a = 1.0 - sqrt(clamp(g_UboPixel.v[48u].w * lt_q, 0.0, 1.0));
    vec4 _531 = vec4(0.0);
    if (lt_a > 0.0)
    {
        vec4 lt_t = textureLod(dk_tex_b0, _161.zw, 0.0);
        vec3 lt_n = (lt_t.xyz * 2.0) - vec3(1.0);
        lt_n *= clamp(inversesqrt(dot(lt_n, lt_n)), -_389, _389);
        vec3 lt_e = lt_v * clamp(inversesqrt(dot(lt_v, lt_v)), -_389, _389);
        vec3 lt_d = lt_l * clamp(inversesqrt(lt_q), -_389, _389);
        vec3 lt_r = lt_e - (lt_n * (2.0 * dot(lt_e, lt_n)));
        float lt_s = exp2(((g_UboPixel.v[49u].w * g_UboPixel.v[253u].x) * exp2(10.0 * lt_t.w)) * clamp(log2(clamp(dot(lt_d, lt_r), 0.0, 1.0)), -_389, _389)) * g_UboPixel.v[50u].w;
        _531 = max((vec4(clamp(dot(lt_n, lt_d), 0.0, 1.0) * g_UboPixel.v[49u].xyz, lt_s) * ((lt_a * lt_a) * (3.0 - (2.0 * lt_a)))) - vec4(g_UboPixel.v[253u].y * textureLod(dk_tex_b2, _161.xy * ((_147 * vec2(0.25)) + vec2(0.125)), 0.0).w), vec4(0.0));
    }
)glsl", "    vec4 _2040 = texture(", "    float _2006 = ", "_161=_1503 _147=_1464 _531=_1984"}};
constexpr Patch kShadowLightPatches[] = {{"    vec4 _251 = texture(", "    float _1098 = ", R"glsl(    float _414 = uintBitsToFloat(g_UboShared.v[83u].w);
    float lt_w = clamp(1.0 / DK_IN_in_var_TEXCOORD0.w, -_414, _414);
    vec4 lt_p = vec4(lt_w * DK_IN_in_var_TEXCOORD0.xy, 1.0 - texture(dk_tex_b1, _30.yx).x, 1.0);
    vec3 lt_v = vec3(dot(g_UboPixel.v[32u], lt_p), dot(g_UboPixel.v[33u], lt_p), dot(g_UboPixel.v[34u], lt_p)) * clamp(1.0 / dot(g_UboPixel.v[35u], lt_p), -_414, _414);
    vec3 lt_l = g_UboPixel.v[48u].xyz - lt_v;
    float lt_q = dot(lt_l, lt_l);
    float lt_a = 1.0 - sqrt(clamp(g_UboPixel.v[48u].w * lt_q, 0.0, 1.0));
    vec4 _1086 = vec4(0.0);
    if (lt_a > 0.0)
    {
        precise vec3 _59 = lt_l;
        precise float _38 = -_414;
        vec3 _494 = vec3(greaterThan(abs(_59.yzz), abs(_59.xyx)));
        vec4 _495 = vec4(_494.x, _494.y, 0.0, 0.0);
        vec2 _505 = mix(-_59.zz, _59.zz, greaterThan(-_59.xy, vec2(0.0)));
        float _509 = dk_sel(((-_59.z) > 0.0), (-_59.x), _59.x);
        vec4 _510;
        _510.z = _509;
        _510.x = dk_sel((_494.y == 0.0), _505.y, (-_59.y));
        vec4 _523 = mix(g_UboPixel.v[46u].xzwy, g_UboPixel.v[45u].xzwy, greaterThan(-_59.zzzz, vec4(0.0))).wzyx;
        vec4 _528 = mix(_523, mix(g_UboPixel.v[44u].xzwy, g_UboPixel.v[43u].xzwy, greaterThan(-_59.yyyy, vec4(0.0))).wzyx, equal(_494.yyyy, vec4(0.0)));
        float _530 = max(max(abs(_59.y), abs(_59.z)), abs(_59.x));
        vec4 _531;
        _531.z = _530;
        precise float _63 = _530 * g_UboPixel.v[51u].x;
        precise float _64 = _63 + g_UboPixel.v[51u].y;
        _495.z = _64;
        vec2 _546 = mix(_510.xz, -_59.yx, equal(_495.xy, vec2(0.0)));
        vec4 _547 = vec4(0.0, _546.x, _531.z, _546.y);
        _547.x = dk_sel((_494.x == 0.0), (dk_sel((_494.z == 0.0), _505.x, _509)), _546.y);
        precise vec4 _66 = _547.xyzz * mix(_528.wyzx, mix(_523, mix(g_UboPixel.v[42u].xzwy, g_UboPixel.v[41u].xzwy, greaterThan(-_59.xxxx, vec4(0.0))).wzyx, equal(_494.zzzz, vec4(0.0))).wyzx, equal(_495.xxxx, vec4(0.0))).xwzy;
        precise vec2 _67 = _66.xy + _66.zw;
        precise float _68 = 1.0 / _530;
        vec4 _559;
        _559.x = clamp(_68, _38, _414);
        precise vec3 _69 = vec4(_67.x, _67.y, _495.z, _495.w).xyz * _559.xxx;
        vec4 _562 = vec4(vec4(0.0).x, _69.x, _69.y, _69.z);
        uvec2 sh_t = dkh(g_UboShared.v[0u].w, g_UboShared.v[24u].w);
        vec2 sh_size = vec2(textureSize(sampler2D(uvec2(g_UboShared.v[0u].w & 1048575u, 0u)), 0));
        vec2 sh_p = (_69.xy * sh_size) - vec2(0.5);
        vec2 sh_k = floor(sh_p);
        vec2 sh_f = sh_p - sh_k;
        vec4 sh_c = vec4(lessThanEqual(textureGather(sampler2D(sh_t), (sh_k + vec2(1.0)) / sh_size), vec4(1.0 - _69.z)));
        vec2 sh_x = mix(sh_c.wx, sh_c.zy, sh_f.xx);
        float sh_s = (-_64 >= 0.0) ? 1.0 : mix(sh_x.x, sh_x.y, sh_f.y);
        float lt_f = (lt_a * lt_a) * (((sh_s - 1.0) * g_UboPixel.v[51u].w) + 1.0);
        vec4 lt_t = textureLod(dk_tex_b0, _30.yx, 0.0);
        vec3 lt_n = (lt_t.xyz * 2.0) - vec3(1.0);
        lt_n *= clamp(inversesqrt(dot(lt_n, lt_n)), -_414, _414);
        vec3 lt_e = lt_v * clamp(inversesqrt(dot(lt_v, lt_v)), -_414, _414);
        vec3 lt_d = lt_l * clamp(inversesqrt(lt_q), -_414, _414);
        vec3 lt_r = lt_e - (lt_n * (2.0 * dot(lt_e, lt_n)));
        float lt_s = exp2(((g_UboPixel.v[49u].w * g_UboPixel.v[253u].w) * exp2(10.0 * lt_t.w)) * clamp(log2(clamp(dot(lt_d, lt_r), 0.0, 1.0)), -_414, _414)) * g_UboPixel.v[50u].w;
        _1086 = max((vec4(clamp(dot(lt_n, lt_d), 0.0, 1.0) * g_UboPixel.v[49u].xyz, lt_s) * lt_f) - vec4(g_UboPixel.v[253u].z * textureLod(dk_tex_b2, (g_UboPixel.v[39u].xy * g_UboPixel.v[39u].zw) * ((_234 * vec2(0.25)) + vec2(0.125)), 0.0).w), vec4(0.0));
    }
)glsl", "    vec4 _2888 = texture(", "    float _2854 = ", "_30=_2003.yx _234=_1982 _1086=_2832"}};
// 1E40166560C96B42 (a spot light with its shadows, 2026-12-03): the same. Outside the cone, beyond the reach or behind the light the output is
// 1 (the game discards what is behind) and the blend multiplies by it; the four shadow fetches are one gather. 308 instructions as drawn, 237
// inside the cone, 5 texture operations for 8. The same within 0.00004 on the build machine's GPU, the dumps' constants and cones widened.
constexpr Patch kSpotPatches[] = {{"    vec4 _267 = texture(", "    float _1040 = ", R"glsl(    float lt_b = uintBitsToFloat(g_UboShared.v[83u].w);
    float lt_w = clamp(1.0 / DK_IN_in_var_TEXCOORD0.w, -lt_b, lt_b);
    vec4 lt_p = vec4(lt_w * DK_IN_in_var_TEXCOORD0.xy, 1.0 - texture(dk_tex_b0, _30.yx).x, 1.0);
    vec4 lt_v = vec4(vec3(dot(g_UboPixel.v[32u], lt_p), dot(g_UboPixel.v[33u], lt_p), dot(g_UboPixel.v[34u], lt_p)) * clamp(1.0 / dot(g_UboPixel.v[35u], lt_p), -lt_b, lt_b), 1.0);
    vec4 lt_c = vec4(dot(g_UboPixel.v[51u], lt_v), dot(g_UboPixel.v[52u], lt_v), dot(g_UboPixel.v[53u], lt_v), dot(g_UboPixel.v[54u], lt_v));
    float lt_i = clamp(1.0 / lt_c.w, -lt_b, lt_b);
    vec3 lt_k = lt_c.xyz * lt_i;
    float lt_a = clamp(1.0 - dot(lt_k.xy, lt_k.xy), 0.0, 1.0) * clamp(1.0 - (lt_c.w * clamp(1.0 / g_UboPixel.v[48u].w, -lt_b, lt_b)), 0.0, 1.0);
    vec4 _1028 = vec4(0.0);
    if (lt_a > 0.0 && lt_c.z > 0.0)
    {
        vec2 sh_u = (lt_c.xy * g_UboPixel.v[41u].xy + (lt_c.ww * g_UboPixel.v[41u].zw)) * lt_i;
        uvec2 sh_t = dkh(g_UboShared.v[0u].w, g_UboShared.v[24u].w);
        vec2 sh_size = vec2(textureSize(sampler2D(uvec2(g_UboShared.v[0u].w & 1048575u, 0u)), 0));
        vec2 sh_p = (sh_u * sh_size) - vec2(0.5);
        vec2 sh_k = floor(sh_p);
        vec2 sh_f = sh_p - sh_k;
        vec4 sh_c = vec4(lessThanEqual(textureGather(sampler2D(sh_t), (sh_k + vec2(1.0)) / sh_size), vec4(1.0 - lt_k.z)));
        vec2 sh_x = mix(sh_c.wx, sh_c.zy, sh_f.xx);
        float lt_f = (lt_a * lt_a) * (((mix(sh_x.x, sh_x.y, sh_f.y) - 1.0) * g_UboPixel.v[55u].x) + 1.0);
        vec4 lt_t = textureLod(dk_tex_b1, _30.yx, 0.0);
        vec3 lt_n = (lt_t.xyz * 2.0) - vec3(1.0);
        lt_n *= clamp(inversesqrt(dot(lt_n, lt_n)), -lt_b, lt_b);
        vec3 lt_l = g_UboPixel.v[48u].xyz - lt_v.xyz;
        vec3 lt_e = lt_v.xyz * clamp(inversesqrt(dot(lt_v.xyz, lt_v.xyz)), -lt_b, lt_b);
        vec3 lt_d = lt_l * clamp(inversesqrt(dot(lt_l, lt_l)), -lt_b, lt_b);
        vec3 lt_r = lt_e - (lt_n * (2.0 * dot(lt_e, lt_n)));
        float lt_s = exp2(((g_UboPixel.v[49u].w * g_UboPixel.v[254u].x) * exp2(10.0 * lt_t.w)) * clamp(log2(clamp(dot(lt_d, lt_r), 0.0, 1.0)), -lt_b, lt_b)) * g_UboPixel.v[50u].w;
        _1028 = max((vec4(clamp(dot(lt_n, lt_d), 0.0, 1.0) * g_UboPixel.v[49u].xyz, lt_s) * lt_f) - vec4(g_UboPixel.v[254u].w * textureLod(dk_tex_b2, (g_UboPixel.v[39u].xy * g_UboPixel.v[39u].zw) * ((_251 * vec2(0.25)) + vec2(0.125)), 0.0).w), vec4(0.0));
    }
)glsl", "    vec4 _2857 = texture(", "    float _2822 = ", "_30=_1992.yx _251=_1971 _1028=_2800"}};
constexpr Patch kFogPatches[] = {{kFogFrom, kFogTo, kFogText, "    vec4 _1398 = vec4(", "    float _1913 = ", "_565=_1908"}};
constexpr Patch kGradePatches[] = {{"    vec4 _141 = texture(dk_tex_b0, DK_IN_in_var_TEXCOORD0.xy);", "    float _718 = ", kGradeText,
                                    "    vec4 _1714 = texture(", "    float _1680 = ", "_714=_3534"}};
constexpr Patch kTonePatches[] = {{kToneFrom, kToneTo, kToneText, "    vec4 _1366 = texture(", "    float _1332 = ", "_535=_1325"}};
constexpr Patch kBrightPatches[] = {{kBrightFrom, kBrightTo, kBrightText, "    vec4 _1143 = texture(", "    float _1084 = ", "_234=_1057"}};
// A shader's entries follow one another, the first that matches is taken. At most 255 (the key's bits 4-11). After the two
// written by hand, the materials' and passes' of tools/ds2_const_fold_table.py.
constexpr Entry kEntries[] = {
    {kMist, kMistA, uint32_t(std::size(kMistA))}, {kMist, kMistB, uint32_t(std::size(kMistB))},
    {kMist, kMistC, uint32_t(std::size(kMistC))}, {kMist, kMistD, uint32_t(std::size(kMistD))},
    {kMist, kMistCore, uint32_t(std::size(kMistCore))},
    {0x2A65512B7C8383EAull, kFogRegs, uint32_t(std::size(kFogRegs)), 185, kFogPatches, 1},
    {0xFA107287E1D18229ull, nullptr, 0, 0, kTonePatches, 1, true, 12},
    {0xEE8ADD636642387Aull, nullptr, 0, 0, kBrightPatches, 1, true, 0},
    {0x67344BB415EC911Cull, nullptr, 0, 0, kGradePatches, 1, true, 12},
    {0x0FFCA92DD78CEC9Dull, nullptr, 0, 0, kShadowPatches, uint32_t(std::size(kShadowPatches)), false, 1u << 12},
    {0x0924A1653A86CC29ull, nullptr, 0, 0, kLightPatches, 1},
    {0x123BD960F106C5B7ull, nullptr, 0, 0, kShadowLightPatches, 1, false, 1u << 3},
    {0x1E40166560C96B42ull, nullptr, 0, 0, kSpotPatches, 1, false, 1u << 3},
    DS2_CONST_FOLD_TABLE
};
static_assert(std::size(kEntries) <= 255);
constexpr uint32_t kByHand = 13;

// A pixel shader's first entry by its hash: read for every draw.
struct Index {
  static constexpr uint32_t kSlots = 1024;
  std::array<uint8_t, kSlots> first{};
  Index() {
    for (uint32_t i = 0; i < std::size(kEntries); ++i) {
      if (i && kEntries[i - 1].ps_hash == kEntries[i].ps_hash) continue;
      uint32_t at = uint32_t(kEntries[i].ps_hash >> 40) % kSlots;
      while (first[at]) at = (at + 1) % kSlots;
      first[at] = uint8_t(i + 1);
    }
  }
  uint32_t Find(uint64_t hash) const {
    for (uint32_t at = uint32_t(hash >> 40) % kSlots; first[at]; at = (at + 1) % kSlots)
      if (kEntries[first[at] - 1].ps_hash == hash) return first[at];
    return 0;
  }
};
uint64_t g_counts[256], g_other[256];  // render thread: by entry; by a shader's first entry, none of its entries matched

// The tables as they are compared: made once.
struct PackedTable {
  std::vector<Packed> regs;
  std::array<uint32_t, 257> at{};
  std::array<uint64_t, 257> groups{};
  PackedTable() {
    uint32_t first = 0;
    for (uint32_t entry = 1; entry <= std::size(kEntries); ++entry) {
      const Entry& e = kEntries[entry - 1];
      if (entry == 1 || kEntries[entry - 2].ps_hash != e.ps_hash) first = entry;
      at[entry] = uint32_t(regs.size());
      for (uint32_t i = 0; i < e.count; ++i) {
        uint32_t want[4], mask[4];
        std::memcpy(want, e.regs[i].value, 16);
        for (uint32_t k = 0; k < 4; ++k) {
          want[k] = __builtin_bswap32(want[k]);
          mask[k] = (e.regs[i].known >> k) & 1 ? ~0u : 0u;
        }
        Packed packed;
        std::memcpy(packed.want, want, 16);
        std::memcpy(packed.mask, mask, 16);
        regs.push_back(packed);
        groups[first] |= uint64_t(1) << (63 - e.regs[i].index / 4);
      }
      if (e.unit_rgb) groups[first] |= uint64_t(1) << (63 - e.unit_rgb / 4);
    }
    // The entries that read the texture words are asked for every draw.
    for (uint32_t entry = 1; entry <= std::size(kEntries); ++entry)
      if (kEntries[entry - 1].hdr || kEntries[entry - 1].plain) groups[entry] = 0;
  }
};
const PackedTable& Table() {
  static const PackedTable table;
  return table;
}
}  // namespace

bool On() {
  static const bool on = REXCVAR_GET(ds2_const_fold) != 0;
  return on;
}

uint32_t First(uint64_t ps_hash) {
  if (!On()) return 0;
  static const bool alternate = REXCVAR_GET(ds2_const_fold) == 2;
  if (alternate) [[unlikely]] {
    static const auto start = std::chrono::steady_clock::now();
    static bool was = false;
    const bool now = (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count() / 10) & 1;
    if (now != was) RGPU_WARN("[const fold] test: {}", now ? "on" : "off");
    was = now;
    if (!now) return 0;
  }
  static const Index index;
  return index.Find(ps_hash);
}
uint32_t Size() { return uint32_t(std::size(kEntries)); }

const Entry& At(uint32_t entry) { return kEntries[entry - 1]; }
const Packed* PackedOf(uint32_t entry) { return Table().regs.data() + Table().at[entry]; }
uint64_t GroupsOf(uint32_t first) { return Table().groups[first]; }

bool Verifying() {
  static const bool on = REXCVAR_GET(ds2_const_fold) == 4;
  return on;
}
void Verified(uint64_t ps_hash, uint32_t quick, uint32_t full) {
  static uint64_t checked = 0, wrong = 0;
  ++checked;
  if (quick != full && wrong++ < 20) RGPU_WARN("[const fold] verify: PS {:016X} kept {}, made again {}", ps_hash, quick, full);
  if (checked % 500000 == 0) RGPU_WARN("[const fold] verify: {} kept answers checked, {} wrong", checked, wrong);
}

void Count(uint32_t entry, bool matched) {
  ++(matched ? g_counts : g_other)[entry];
  static uint32_t calls = 0;  // render thread
  if (++calls & 255) return;
  static std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  if (now - last < std::chrono::seconds(10)) return;
  last = now;
  uint64_t hand = 0, table = 0, other = 0;
  std::array<std::pair<uint64_t, uint32_t>, 256> most{};
  for (uint32_t i = 1; i <= Size(); ++i) {
    (i <= kByHand ? hand : table) += std::exchange(g_counts[i], 0);
    const uint64_t n = std::exchange(g_other[i], 0);
    other += n;
    most[i] = {n, i};
  }
  std::sort(most.begin(), most.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  std::string shaders;
  for (uint32_t i = 0; i < 6 && most[i].first; ++i)
    shaders += fmt::format(" {:016X} {}", At(most[i].second).ps_hash, most[i].first);
  RGPU_INFO("[const fold] 10 s: {} draws of the mist, the fog, the HDR passes, the shadow mask and the lights folded, {} of the table's shaders, {} with other constants{}",
            hand, table, other, shaders);
}

// A patch's text with the console's translation's names: the uniform blocks, the input, then the patch's own.
std::string ConsoleText(const char* text, const char* names) {
  std::string out = text;
  const auto rename = [&out](std::string_view from, std::string_view to) {
    const auto word = [](char c) { return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    for (size_t at = out.find(from); at != std::string::npos; at = out.find(from, at)) {
      const bool whole = (at == 0 || !word(out[at - 1])) && (at + from.size() >= out.size() || !word(out[at + from.size()]));
      if (whole) out.replace(at, from.size(), to);
      at += whole ? to.size() : from.size();
    }
  };
  rename("g_UboPixel", "g_UboPixel_1");
  rename("g_UboShared", "g_UboShared_1");
  rename("DK_IN_in_var_TEXCOORD0", "DK_IN_iTexCoord0");
  for (std::string_view rest = names; !rest.empty();) {
    const std::string_view pair = rest.substr(0, rest.find(' '));
    rest.remove_prefix(std::min(pair.size() + 1, rest.size()));
    const size_t equal = pair.find('=');
    rename(pair.substr(0, equal), pair.substr(equal + 1));
  }
  return out;
}

void Apply(uint32_t entry, std::string& glsl) {
  if (entry == 0 || entry > std::size(kEntries)) return;
  const Entry& e = At(entry);
  const bool console = glsl.find("g_UboPixel_1.v[") != std::string::npos;  // the console's own translation
  const auto reg = [console](uint32_t index) { return fmt::format(fmt::runtime(console ? "g_UboPixel_1.v[{}]" : "g_UboPixel.v[{}u]"), index); };
  if (e.patches) {  // parts written again: the text as this build's translation made it, without the fetch adjustments (hdr: with)
    const bool plain = glsl.find("#define SPIRV_CROSS_CONSTANT_ID_913 0u\n") != std::string::npos;
    const bool adjusted = !plain && glsl.find("#define SPIRV_CROSS_CONSTANT_ID_914 0u\n") == std::string::npos;
    bool known = e.hdr ? adjusted : plain;
    std::string made = glsl;
    static const bool nothing = REXCVAR_GET(ds2_const_fold) == 3;
    for (uint32_t i = 0; known && i < e.patch_count; ++i) {
      const Patch& patch = e.patches[i];
      const size_t from = made.find(console ? patch.console_from : patch.from);
      const size_t to = from == std::string::npos ? from : made.find(console ? patch.console_to : patch.to, from);
      known = to != std::string::npos;
      const char* text = nothing && e.unit_rgb ? kFogNothing : patch.text;
      if (known) made.replace(from, to - from, console ? ConsoleText(text, patch.console_names) : std::string(text));
    }
    if (!known) {
      RGPU_WARN("[const fold] entry {}: the shader's text is not the one known, left as it is", entry);
      return;
    }
    glsl = std::move(made);
    if (!e.unit_rgb) return;
    const std::string clamped = fmt::format("clamp({}.xyz, vec3(0.0), vec3(1.0))", reg(e.unit_rgb));
    if (const size_t at = glsl.find(clamped); at != std::string::npos)
      glsl.replace(at, clamped.size(), reg(e.unit_rgb) + ".xyz");
    return;
  }
  for (uint32_t i = 0; i < e.count; ++i) {
    const Reg& r = e.regs[i];
    const std::string from = reg(r.index);
    std::string to = "vec4(";
    for (uint32_t k = 0; k < 4; ++k) {
      if (k) to += ", ";
      to += (r.known >> k) & 1 ? fmt::format("{:.1f}", r.value[k]) : fmt::format("{}.{}", from, "xyzw"[k]);
    }
    to += ")";
    for (size_t at = glsl.find(from); at != std::string::npos; at = glsl.find(from, at + to.size()))
      glsl.replace(at, from.size(), to);
  }
}

}  // namespace ds2::const_fold
