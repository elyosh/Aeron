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

#ifndef AERON_EMISSIVE_SKY_TEXTURE_REGISTER
#define AERON_EMISSIVE_SKY_TEXTURE_REGISTER t9
#define AERON_EMISSIVE_SKY_SAMPLER_REGISTER s9
#endif

Texture2D<float4> g_emissive_light : register(AERON_EMISSIVE_LIGHT_TEXTURE_REGISTER, space2);
SamplerState g_emissive_light_sampler : register(AERON_EMISSIVE_LIGHT_SAMPLER_REGISTER, space2);
/* A static lightmap's sky visibility, in r (AeronEmissiveLightSet.static_sky).
 * It is a BC4 texture. In a block from an older bake, it is the light's
 * texture, with the sky visibility in its lower half
 * (PBR_SURFACE_LIGHTMAP_SKY_LOWER_HALF). Every variant declares it, even
 * those that don't read it: on Metal, shadercross places the storage buffers
 * after all the declared textures, so a missing slot would move them all. */
Texture2D<float4> g_emissive_sky : register(AERON_EMISSIVE_SKY_TEXTURE_REGISTER, space2);
SamplerState g_emissive_sky_sampler : register(AERON_EMISSIVE_SKY_SAMPLER_REGISTER, space2);

/* Returns the sky visibility that a static lightmap holds at `lightmap_uv`:
 * how much of the sky the surface sees past the model itself, 0 to 1. The
 * bake measures it. It is at the light's UV in its own texture, or at the
 * light's UV plus (0, 0.5) in the lower half of the light's texture. */
float static_lightmap_sky_at(uint surface_flags, float2 lightmap_uv)
{
    const float2 at = (surface_flags & PBR_SURFACE_LIGHTMAP_SKY_LOWER_HALF) != 0u
                          ? lightmap_uv + float2(0.0f, 0.5f)
                          : lightmap_uv;
    return saturate(g_emissive_sky.SampleLevel(g_emissive_sky_sampler, at, 0.0f).r);
}

/* Returns the light that the surface takes from the animated lightmap or
 * from a static lightmap that adds its light, times its strength, in rgb.
 * In a, returns the sky visibility: the share of the light from outside the
 * model that reaches the surface. The animated lightmap has it in a.
 * Returns (0, 0, 0, 1) where the surface takes neither lightmap. */
float4 emissive_light_sample(uint surface_flags, float2 lightmap_uv)
{
    /* A lightmap that replaces the probes' light also has
     * PBR_SURFACE_STATIC_LIGHTMAP. The `lightmap` variants read that one,
     * with static_lightmap_sample. */
    const uint kind =
        surface_flags &
        (PBR_SURFACE_EMISSIVE_LIGHT | PBR_SURFACE_STATIC_LIGHTMAP | PBR_SURFACE_LIGHTMAP_REPLACES_PROBES);
    if ((kind != PBR_SURFACE_EMISSIVE_LIGHT && kind != PBR_SURFACE_STATIC_LIGHTMAP) || lightmap_uv.x < 0.0f)
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    float4 lm = g_emissive_light.SampleLevel(g_emissive_light_sampler, lightmap_uv, 0.0f);
    if (kind == PBR_SURFACE_EMISSIVE_LIGHT)
        return float4(fs_emissive_light_strengths.x * lm.rgb, lm.a);
    const bool  dark = (surface_flags & PBR_SURFACE_LIGHTMAP_DARK) != 0u;
    const float strength = dark ? 0.0f : fs_emissive_light_strengths.y;
    const bool  has_sky = (surface_flags & PBR_SURFACE_LIGHTMAP_SKY) != 0u;
    return float4(strength * lm.rgb, has_sky ? static_lightmap_sky_at(surface_flags, lightmap_uv) : 1.0f);
}

/* Returns whether the surface takes no SSAO. A lightmap that adds its light
 * and has the sky visibility already holds the occlusion of the model by
 * itself, at a finer scale than the SSAO in most views. With both, the same
 * shapes would be darkened twice. This is the animated lightmap of a
 * cockpit, or a ship's static lightmap. */
bool emissive_light_replaces_ssao(uint surface_flags, float2 lightmap_uv)
{
    const uint kind =
        surface_flags &
        (PBR_SURFACE_EMISSIVE_LIGHT | PBR_SURFACE_STATIC_LIGHTMAP | PBR_SURFACE_LIGHTMAP_REPLACES_PROBES);
    return (kind == PBR_SURFACE_EMISSIVE_LIGHT || kind == PBR_SURFACE_STATIC_LIGHTMAP) &&
           (surface_flags & PBR_SURFACE_LIGHTMAP_SKY) != 0u && lightmap_uv.x >= 0.0f;
}

/* Returns the light of a static lightmap that replaces the diffuse light of
 * the probe grid, which only the `lightmap` variants read. It is
 * irradiance / pi at strength 1. Sets `replaces` where the surface takes
 * such a lightmap, and returns 0 elsewhere. */
float3 static_lightmap_sample(uint surface_flags, float2 lightmap_uv, out bool replaces)
{
    replaces = (surface_flags & PBR_SURFACE_LIGHTMAP_REPLACES_PROBES) != 0u && lightmap_uv.x >= 0.0f;
    if (!replaces)
        return float3(0.0f, 0.0f, 0.0f);
    return g_emissive_light.SampleLevel(g_emissive_light_sampler, lightmap_uv, 0.0f).rgb;
}

/* Returns the sky visibility of a static lightmap that replaces the probe
 * grid's light and has it (PBR_SURFACE_LIGHTMAP_SKY). Returns 0 for any
 * other surface. */
float static_lightmap_sky(uint surface_flags, float2 lightmap_uv)
{
    const uint needed = PBR_SURFACE_LIGHTMAP_REPLACES_PROBES | PBR_SURFACE_LIGHTMAP_SKY;
    if ((surface_flags & needed) != needed || lightmap_uv.x < 0.0f)
        return 0.0f;
    return static_lightmap_sky_at(surface_flags, lightmap_uv);
}

/* Isolate mode 12: the lightmap's texels as a checker, so their size and
 * shape show, shaded by N.V. Surfaces without a lightmap UV are dark
 * blue-grey. */
float3 emissive_light_texels(uint surface_flags, float2 lightmap_uv, float n_dot_v)
{
    const uint any_lightmap = PBR_SURFACE_EMISSIVE_LIGHT | PBR_SURFACE_STATIC_LIGHTMAP;
    if ((surface_flags & any_lightmap) == 0u || lightmap_uv.x < 0.0f)
        return float3(0.05f, 0.06f, 0.09f);
    uint width, height;
    g_emissive_light.GetDimensions(width, height);
    uint2 texel = uint2(floor(lightmap_uv * float2(width, height)));
    float shade = ((texel.x + texel.y) & 1u) != 0u ? 0.45f : 0.8f;
    return float3(shade, shade * 0.9f, shade * 0.78f) * (0.35f + 0.65f * saturate(n_dot_v));
}

#endif /* SCENE_EMISSIVE_LIGHT_HLSLI */
