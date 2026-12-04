// ds2-nx (2026-12-03, ds2_particle_low_res; render/draw.cpp BeginParticleLayerLocked): the particles' layer made ready, half the
// scene's size on each axis: nothing added, the scene let through whole (0, 0, 0, 1), and the nearest of the scene's four
// depths (reversed: the largest), as the game's own half-size depth (PS AE90E6339DAE57DA), which the particles fade against.
//   textureIndex: the scene's depth; param0 / param1: its last texel
#include "utility.hlsli"

struct PSOutput
{
    float4 color : SV_Target0;
    float depth : SV_Depth;
};

PSOutput main(float4 position : SV_Position)
{
    Texture2D<float4> scene = g_Textures[NonUniformResourceIndex(g_Push.textureIndex)];
    const int2 last = int2(g_Push.param0, g_Push.param1);
    const int2 a = min(int2(position.xy) * 2, last);
    const int2 b = min(a + 1, last);
    PSOutput output;
    output.color = float4(0.0, 0.0, 0.0, 1.0);
    output.depth = max(max(scene.Load(int3(a, 0)).x, scene.Load(int3(b.x, a.y, 0)).x),
                       max(scene.Load(int3(a.x, b.y, 0)).x, scene.Load(int3(b, 0)).x));
    return output;
}
