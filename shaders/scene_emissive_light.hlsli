/* The emissive light: the light that a model's lit surfaces cast on the
 * model (AeronEmissiveLightSet). Its lightmap holds irradiance / pi, like
 * the diffuse environment, and a surface reads it at its lightmap UV
 * (PbrForwardVSOut.lightmap_uv). Include after scene_pbr_lighting.hlsli,
 * which declares the lighting block, and scene_pbr_vsout.hlsli. */

#ifndef SCENE_EMISSIVE_LIGHT_HLSLI
#define SCENE_EMISSIVE_LIGHT_HLSLI

#ifndef AERON_EMISSIVE_LIGHT_TEXTURE_REGISTER
#define AERON_EMISSIVE_LIGHT_TEXTURE_REGISTER t6
#define AERON_EMISSIVE_LIGHT_SAMPLER_REGISTER s6
#endif

Texture2D<float4> g_emissive_light : register(AERON_EMISSIVE_LIGHT_TEXTURE_REGISTER, space2);
SamplerState g_emissive_light_sampler : register(AERON_EMISSIVE_LIGHT_SAMPLER_REGISTER, space2);

/* The light the surface takes, times the strength, or zero where it takes
 * none. */
float3 emissive_light_diffuse(uint surface_flags, float2 lightmap_uv)
{
    if ((surface_flags & PBR_SURFACE_EMISSIVE_LIGHT) == 0u || fs_emissive_light_strengths.x <= 0.0f ||
        lightmap_uv.x < 0.0f)
        return float3(0.0f, 0.0f, 0.0f);
    return fs_emissive_light_strengths.x *
           g_emissive_light.SampleLevel(g_emissive_light_sampler, lightmap_uv, 0.0f).rgb;
}

/* Isolate mode 12: the lightmap's texels as a checker, so their size and
 * shape show, shaded by N.V. Surfaces without a lightmap UV are dark
 * blue-grey. */
float3 emissive_light_texels(uint surface_flags, float2 lightmap_uv, float n_dot_v)
{
    if ((surface_flags & PBR_SURFACE_EMISSIVE_LIGHT) == 0u || lightmap_uv.x < 0.0f)
        return float3(0.05f, 0.06f, 0.09f);
    uint width, height;
    g_emissive_light.GetDimensions(width, height);
    uint2 texel = uint2(floor(lightmap_uv * float2(width, height)));
    float shade = ((texel.x + texel.y) & 1u) != 0u ? 0.45f : 0.8f;
    return float3(shade, shade * 0.9f, shade * 0.78f) * (0.35f + 0.65f * saturate(n_dot_v));
}

#endif /* SCENE_EMISSIVE_LIGHT_HLSLI */
