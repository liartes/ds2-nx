// ds2-nx (2026-11-22, ds2_7e3_code_only): a 7e3 resolve destination's content back from its code view
// (render/textures.cpp, Code7e3RestoreLocked). The copy of a handed-over 7e3 resolve is left out when the code view
// (code7e3_ps) already holds that content and the game reads it only through it; a read of the destination as float
// (none seen in Dark Souls II) first decodes the codes back into the destination's own texture, here. The code view
// was made through the view the game's fetch bound (its swizzle applied): samplerIndex says, for each of the view's
// four components, the destination channel it came from (2 bits each, a permutation), so each goes back to its place.
// The values are the console's (the 7e3 codes the EDRAM held, alpha in 2 bits); present_vs draws the triangle.
#include "utility.hlsli"

// shader_common.h's 7e3 decode (Xenia's Float7e3To32), from the unorm read of the code (code / 1023).
float Decode7e3(float level)
{
    const uint code = uint(round(saturate(level) * 1023.0));
    const uint mantissa = code & 0x7Fu;
    return (code >> 7u) == 0u ? float(mantissa) * (1.0 / 512.0) : asfloat((code << 16u) + (124u << 23u));
}

float Pick(float4 v, uint sources, uint channel)
{
    // The view's component whose source is this channel.
    return ((sources >> 0u) & 3u) == channel ? v.x
         : ((sources >> 2u) & 3u) == channel ? v.y
         : ((sources >> 4u) & 3u) == channel ? v.z
         : v.w;
}

float4 main(float4 position : SV_Position) : SV_Target0
{
    const float4 c = g_Textures[NonUniformResourceIndex(g_Push.textureIndex)].Load(int3(int2(position.xy), 0));
    const float4 v = float4(Decode7e3(c.x), Decode7e3(c.y), Decode7e3(c.z), c.w);
    const uint sources = g_Push.samplerIndex;
    return float4(Pick(v, sources, 0u), Pick(v, sources, 1u), Pick(v, sources, 2u), Pick(v, sources, 3u));
}
