/*
 * Octahedral encoding for unit 3-vectors → 2 components in [-1, 1].
 * Cigolle et al., JCGT 2014: matches an R16G16_SNORM normal G-buffer
 * exactly. Encode error vs raw float3 is well under 0.5° on a 16-bit
 * snorm, which is far below the visible threshold for SSAO.
 *
 * Used by:
 *   - Mesh FSes (classic-LUT, classic-PBR, OPT-PBR, glTF-PBR): write
 *     world-space normal to SV_Target1 via oct_encode.
 *   - SSAO FS: read the normal RT, oct_decode, then world→view rotate.
 */

#ifndef OCTAHEDRAL_NORMAL_HLSLI
#define OCTAHEDRAL_NORMAL_HLSLI

float2 oct_sign_not_zero(float2 v)
{
    return float2((v.x >= 0.0f) ? 1.0f : -1.0f,
                  (v.y >= 0.0f) ? 1.0f : -1.0f);
}

float2 oct_encode(float3 v)
{
    float l1 = abs(v.x) + abs(v.y) + abs(v.z);
    float2 p = v.xy / max(l1, 1e-8f);
    return (v.z <= 0.0f)
         ? (1.0f - abs(p.yx)) * oct_sign_not_zero(p)
         : p;
}

float3 oct_decode(float2 e)
{
    float3 v = float3(e.xy, 1.0f - abs(e.x) - abs(e.y));
    if (v.z < 0.0f) v.xy = (1.0f - abs(v.yx)) * oct_sign_not_zero(v.xy);
    return normalize(v);
}

/* The prepass stores these flags with the normal, for the half-resolution
 * visibility pass (scene_ssao.hlsli).
 * - OCT_FLAG_RECEIVER_LOCAL: the pixel takes its shadow from the
 *   receiver-local map (the cockpit).
 * - OCT_FLAG_NO_AO: the pixel takes no SSAO, so the pass doesn't compute
 *   it. */
#define OCT_FLAG_RECEIVER_LOCAL 1u
#define OCT_FLAG_NO_AO 2u

/* Encodes the normal with two flags, for an R16G16_SNORM target. Each flag
 * is the parity of one code: bit 0 of `flags` goes in x and bit 1 in y. The
 * encoded value is rounded to the format's step (1/32767) and its last bit
 * is set to the flag, which costs one step of normal precision. The codes
 * stay within [-32766, 32767], so the format's clamp of -1 can't change the
 * parity. */
float2 oct_encode_flagged(float3 v, uint flags)
{
    int2 code = clamp((int2)round(oct_encode(v) * 32767.0f), -32766, 32766);
    code = (code & ~1) | int2(flags & 1u, (flags >> 1u) & 1u);
    return float2(code) / 32767.0f;
}

/* Returns the flags that oct_encode_flagged stored. */
uint oct_flags(float2 e)
{
    const int2 code = (int2)round(e * 32767.0f);
    return (uint)(code.x & 1) | ((uint)(code.y & 1) << 1u);
}

#endif
