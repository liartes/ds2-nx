// ds2-nx (2026-12-03, ds2_particle_low_res; render/draw.cpp EndParticleLayerLocked): the particles' layer over the scene, blended
// ONE, SRC_ALPHA: what the particles added, and what of the scene they let through. Four texels filtered, or the one whose
// depth is the nearest to the pixel's where they are of another surface (an object's edge in front of the smoke).
//   textureIndex: the layer; samplerIndex: linear, clamped; param0 / param1: the scene's depth, the layer's; scale: the
//   layer's size, which makes the triangle's uv the layer's texels (a size asked of a bindless texture comes back wrong in Ryujinx)
#include "utility.hlsli"

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    Texture2D<float4> layer = g_Textures[NonUniformResourceIndex(g_Push.textureIndex)];
    Texture2D<float4> near_depth = g_Textures[NonUniformResourceIndex(uint(g_Push.param1))];
    const float depth = g_Textures[NonUniformResourceIndex(uint(g_Push.param0))].Load(int3(position.xy, 0)).x;
    const int2 last = int2(g_Push.scale) - 1;
    const int2 base = int2(floor(uv - 0.5));
    const int2 a = clamp(base, int2(0, 0), last);
    const int2 b = clamp(base + 1, int2(0, 0), last);
    const float4 away = abs(float4(near_depth.Load(int3(a, 0)).x, near_depth.Load(int3(b.x, a.y, 0)).x,
                                   near_depth.Load(int3(a.x, b.y, 0)).x, near_depth.Load(int3(b, 0)).x) - depth);
    if (all(away <= depth * 0.1 + 0.000001))
        return layer.SampleLevel(g_Samplers[NonUniformResourceIndex(g_Push.samplerIndex)], uv / g_Push.scale, 0.0);
    int2 best = a;
    float least = away.x;
    if (away.y < least) { least = away.y; best = int2(b.x, a.y); }
    if (away.z < least) { least = away.z; best = int2(a.x, b.y); }
    if (away.w < least) { best = b; }
    return layer.Load(int3(best, 0));
}
