// Depth resolve: a host depth target to what a Xenos resolve of the EDRAM
// depth writes to memory. Drawn with present_vs over the destination; the
// source texel is the destination pixel plus g_Push.translate.
//   g_Push.textureIndex : the depth target's slot in the bindless table
//   g_Push.param0       : 1 for D24FS8 (20e4 float depth), 2 the same with SV_Target0 truncated to 20e4, 0 for D24S8
// SV_Target0 is the depth a 24_8 / 24_8_FLOAT texture fetch returns; SV_Target1 is
// the guest word (depth << 8 | stencil) as bytes, least significant first,
// for 8_8_8_8 textures over the same memory.
//   g_Push.param1       : banjo-nx (2026-10-18): 1 when g_Push.samplerIndex is the
//                         depth target's stencil view (a uint table on set 2), whose
//                         value goes in the word's low byte; 0: stencil reads as 0.
// N&B's depth of field reads that byte (a fract(z * 128) test of its bit 0 marks
// the characters it keeps sharp): without it, Kazooie blurred in front of the focus.
#define UTILITY_OWN_TEXTURE_TABLE
#include "utility.hlsli"

#if DEPTH_RESOLVE_MS
Texture2DMS<float> g_Depth[] : register(t0, space0);
Texture2DMS<uint> g_Stencil[] : register(t0, space2);
#else
Texture2D<float> g_Depth[] : register(t0, space0);
Texture2D<uint> g_Stencil[] : register(t0, space2);
#endif

struct PSInput
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

struct PSOutput
{
    float depth : SV_Target0;
    float4 words : SV_Target1;
};

uint EncodeUnorm24(float depth)
{
    return uint(saturate(depth) * 16777215.0 + 0.5);
}

// 20e4: a 4-bit exponent (bias 15) above a 20-bit mantissa, covering [0, 2).
// From 2^-14 up a value is 1.mantissa * 2^(exponent - 15), which a float's
// exponent and top 20 mantissa bits give directly; below, the exponent is 0
// and the mantissa counts steps of 2^-34. Truncated, like the unorm path.
uint EncodeFloat20e4(float depth)
{
    const float d = clamp(depth, 0.0, 1.99999988);
    if (d < 6.103515625e-5) // 2^-14
        return uint(d * 17179869184.0); // 2^34
    const uint bits = asuint(d);
    return (((bits >> 23) - 112) << 20) | ((bits >> 3) & 0xFFFFF);
}

// ds2-nx (2026-11-27, ds2_depth_float24_truncate): the float a Xenos 24_8_FLOAT fetch returns is the 20e4 value the
// resolve stored, not the 32-bit float Renut's host target keeps. The truncation is what keeps a surface from
// shadowing itself in the bonfire's point-light shadows (the stored depth a little behind the surface's own); with the
// exact float the light's compare fell either way on the arithmetic's last bits: shadow acne in stripes.
float DecodeFloat20e4(uint word)
{
    const uint exponent = word >> 20;
    const uint mantissa = word & 0xFFFFF;
    if (exponent == 0)
        return float(mantissa) * (1.0 / 17179869184.0); // 2^-34
    return asfloat(((exponent + 112) << 23) | (mantissa << 3));
}

PSOutput main(PSInput input)
{
    const int2 texel = int2(input.position.xy) + int2(g_Push.translate);
    const uint index = NonUniformResourceIndex(g_Push.textureIndex);
    uint stencil = 0;
#if DEPTH_RESOLVE_MS
    const float depth = g_Depth[index].Load(texel, 0);
    if (g_Push.param1 != 0.0)
        stencil = g_Stencil[NonUniformResourceIndex(g_Push.samplerIndex)].Load(texel, 0) & 0xFF;
#else
    const float depth = g_Depth[index].Load(int3(texel, 0));
    if (g_Push.param1 != 0.0)
        stencil = g_Stencil[NonUniformResourceIndex(g_Push.samplerIndex)].Load(int3(texel, 0)) & 0xFF;
#endif
    const uint stored = g_Push.param0 != 0.0 ? EncodeFloat20e4(depth) : EncodeUnorm24(depth);
    const uint word = (stored << 8) | stencil;

    PSOutput output;
    // param0 2: D24FS8 with the fetch's value as the Xenos stores it (ds2_depth_float24_truncate).
    output.depth = g_Push.param0 > 1.5 ? DecodeFloat20e4(stored) : depth;
    output.words = float4(word & 0xFF, (word >> 8) & 0xFF, (word >> 16) & 0xFF, word >> 24) / 255.0;
    return output;
}
