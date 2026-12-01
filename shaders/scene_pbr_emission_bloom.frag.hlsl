/*
 * Fragment shader for the bloom draw of emission_only instances
 * (AeronScene_DrawEmissionBloom). It outputs their emission as
 * scene_pbr_emission.frag does, for an additive blend into the bloom. The
 * emission already holds the alpha, so the alpha isn't used.
 *
 * The bloom target has no depth buffer, so the shader compares its depth
 * with the scene's depth: a pixel behind the scene (a bolt behind a ship)
 * adds nothing. The scene's depth is reversed: nearer is larger.
 *
 * The target has one sample per pixel, so a thin instance, such as a laser
 * bolt, lights only the pixels whose centres it covers. As it moves by a
 * fraction of a pixel, it covers one more or one less row of them, and its
 * light jumps, which shows as flicker. Its light is weighted instead by
 * cos^2 across its width: zero at its edges and twice the average at its
 * centre. At 3 bloom pixels wide or more (AeronScene_DrawEmissionBloom),
 * the pixel centres it covers add up to nearly the same light wherever it
 * lies. Instances wider than 12 bloom pixels change little as they move,
 * so the weight fades out from 12 to 24.
 *
 * The weight assumes an even texture across the width. A bolt's texture
 * is brighter at its centre, so the weight gives thin bolts more bloom than
 * bloom_scale says.
 *
 * Bindings: the emissive atlas at sampler slot 1, the scene's depth at
 * slot 2, and the material and variant storage at slots 0 and 1. Slot 0,
 * the base colour atlas, is bound but not read.
 */

#include "scene_pbr_atlas_sample.hlsli"
#include "scene_pbr_vsout.hlsli"
#include "scene_effects_opacity.hlsli"

#define AERON_PBR_MATERIAL_REGISTER t6
#define AERON_PBR_VARIANT_REGISTER t7
#include "scene_pbr_material_alpha.hlsli"

Texture2DArray g_emissive : register(t1, space2);
SamplerState g_em_sampler : register(s1, space2);
Texture2D g_depth : register(t2, space2);
SamplerState g_depth_sampler : register(s2, space2);
/* The effects' opacity targets, storage textures 0 to 2, after the sampled
 * textures: the effects in front of the instance fade its bloom as they fade
 * the instance (scene_effects_opacity.hlsli). */
Texture2D<float4> g_opacity_volumes : register(t3, space2);
Texture2D<float4> g_opacity_sprites : register(t4, space2);
Texture2D<float4> g_opacity_particles : register(t5, space2);

cbuffer PbrEmissionBloomFS : register(b0, space3)
{
    SceneFog fog;       /* for the effects' opacity values */
    float4 render_size; /* xy: the render target's size, for the opacity targets' pixel */
};

/* A bloom pixel may be up to this fraction farther than the scene's depth
 * and still count as visible: an opaque emitter, such as a warhead, is
 * itself in the scene's depth. */
#define EMISSION_BLOOM_DEPTH_TOLERANCE 0.001f

struct FSOut
{
    float4 color : SV_Target0;
};

FSOut main(PbrEmissionBloomVSOut i)
{
    FSOut o;
    const uint mat = pbr_material_slot(i.material_lookup.x, i.material_lookup.y,
                                       i.material_lookup.z, i.material_lookup.w);
    /* Sample and take derivatives before any branch: they are not
     * reliable inside a branch. */
    const float across_dx  = ddx(i.across);
    const float across_dy  = ddy(i.across);
    float3 emissive = g_materials[mat].emissive_packed.rgb;
    if ((g_materials[mat].flags & GLTF_MATERIAL_HAS_EMISSIVE) != 0u) {
        emissive *= pbr_sample_channel(g_emissive, g_em_sampler, g_materials[mat], GLTF_ATLAS_EMISSIVE,
                                       g_materials[mat].emissive_rect, i.uv).rgb;
    }
    const float scene_depth =
        g_depth.SampleLevel(g_depth_sampler, i.position.xy * i.depth_map.xy + i.depth_map.zw, 0.0f).r;
    const float visible = i.position.z < scene_depth * (1.0f - EMISSION_BLOOM_DEPTH_TOLERANCE) ? 0.0f : 1.0f;
    /* The weight across the width (see above). `across` goes from -1 to 1
     * across the instance, so its rate of change per pixel gives the width
     * in bloom pixels. */
    const float width  = 2.0f / max(length(float2(across_dx, across_dy)), 1e-6f);
    const float edge   = cos(saturate(abs(i.across)) * 1.5707963f);
    const float weight = lerp(1.0f, 2.0f * edge * edge, saturate((24.0f - width) / 12.0f));
    /* the bloom pixel's render pixel, as for the depth */
    const float2 render_pixel = (i.position.xy * i.depth_map.xy + i.depth_map.zw) * render_size.xy;
    const float  smoke = scene_effects_opacity_fade(g_opacity_volumes, g_opacity_sprites, g_opacity_particles, fog, render_pixel, i.world);
    o.color = float4(emissive * (g_materials[mat].emissive_packed.a * i.emissive_mul * weight * visible * smoke), 0.0f);
    return o;
}
