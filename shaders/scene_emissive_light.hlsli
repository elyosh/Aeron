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

/* Returns the light the surface takes, times the strength, in rgb, and in
 * a, the share of the light from outside the model that reaches it, after
 * the sky occlusion's strength. (0, 0, 0, 1) where it takes no emissive
 * light. */
float4 emissive_light_sample(uint surface_flags, float2 lightmap_uv)
{
    if ((surface_flags & PBR_SURFACE_EMISSIVE_LIGHT) == 0u || lightmap_uv.x < 0.0f)
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    float4 lm = g_emissive_light.SampleLevel(g_emissive_light_sampler, lightmap_uv, 0.0f);
    return float4(fs_emissive_light_strengths.x * lm.rgb, lerp(1.0f, lm.a, fs_emissive_light_strengths.z));
}

/* A static lightmap (AeronEmissiveLightSet.is_static), which the
 * `lightmap` variants read: its light, irradiance / pi at strength 1, or 0
 * where the surface takes none. Sets `replaces` when the light replaces the
 * diffuse light of the probe grid. */
float3 static_lightmap_sample(uint surface_flags, float2 lightmap_uv, out bool replaces)
{
    replaces = false;
    if ((surface_flags & PBR_SURFACE_STATIC_LIGHTMAP) == 0u || lightmap_uv.x < 0.0f)
        return float3(0.0f, 0.0f, 0.0f);
    replaces = (surface_flags & PBR_SURFACE_LIGHTMAP_REPLACES_PROBES) != 0u;
    return g_emissive_light.SampleLevel(g_emissive_light_sampler, lightmap_uv, 0.0f).rgb;
}

/* Returns the sky visibility of a static lightmap: how much of the sky the
 * surface sees past the model itself, 0 to 1. The bake measures it. A
 * lightmap that has it (PBR_SURFACE_LIGHTMAP_SKY) holds it in the lower half
 * of its texture, at the light's UV plus (0, 0.5). Returns 0 for a lightmap
 * without it. */
float static_lightmap_sky(uint surface_flags, float2 lightmap_uv)
{
    if ((surface_flags & PBR_SURFACE_LIGHTMAP_SKY) == 0u || lightmap_uv.x < 0.0f)
        return 0.0f;
    return saturate(
        g_emissive_light.SampleLevel(g_emissive_light_sampler, lightmap_uv + float2(0.0f, 0.5f), 0.0f).r);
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
