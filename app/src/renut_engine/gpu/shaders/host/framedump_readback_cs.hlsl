// ds2-nx (2026-11-22): the frame dump's second level (render/ds2_framedump.h, draw.cpp FrameDumpCapturePixelsLocked):
// a rect of a render target read through its sampled view (colour, or the depth plane of a depth target), texel for
// texel at the host's scale, into a buffer the CPU reads after the recorded frames. A shader and not the copy engine:
// render targets are compressed (DkImageFlags_HwCompression) and depth targets have two planes; copying them with the
// copy engine froze the console (2026-11-22).
//   set 0 : bindless Texture2D table (t0, space0)
//   set 1 : RWByteAddressBuffer      (u0, space1)
//   push  : TargetReadbackPush       (b0, space2), as target_readback_cs (same layout): texture index, width, height
//           (host texels), x0, y0, mode (0 = float4, 16 bytes a texel; 1 = .r as float, 4 bytes; 2 = RGBA8 unorm)

#include "deko3d.hlsli"
struct TargetReadbackPush
{
    uint textureIndex;
    uint width;
    uint height;
    uint x0;
    uint y0;
    uint mode;
    uint pad1;
    uint pad2;
};

#ifdef __spirv__
[[vk::push_constant]] ConstantBuffer<TargetReadbackPush> g_Push;
#else
ConstantBuffer<TargetReadbackPush> g_Push : register(b0, space2);
#endif

Texture2D<float4> g_Textures[] : register(t0, space0);
RWByteAddressBuffer g_Out : register(u0, space1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_Push.width || id.y >= g_Push.height)
        return;
    Texture2D<float4> source = g_Textures[NonUniformResourceIndex(g_Push.textureIndex)];
    const float4 t = source.Load(int3(int(g_Push.x0 + id.x), int(g_Push.y0 + id.y), 0));
    const uint i = id.y * g_Push.width + id.x;
    if (g_Push.mode == 0u)
        g_Out.Store4(i * 16u, asuint(t));
    else if (g_Push.mode == 1u)
        g_Out.Store(i * 4u, asuint(t.r));
    else
    {
        const uint4 b = uint4(saturate(t) * 255.0 + 0.5);
        g_Out.Store(i * 4u, b.r | (b.g << 8) | (b.b << 16) | (b.a << 24));
    }
}
