/* The shaders of the depth, normal and velocity prepass share this code. */

#ifndef SCENE_PBR_PREPASS_COMMON_HLSLI
#define SCENE_PBR_PREPASS_COMMON_HLSLI

#include "octahedral_normal.hlsli"
#include "scene_pbr_vsout.hlsli"

/* Returns the flags that the prepass stores with the normals of an instance.
 * `receiver_local_shadow` and `emissive_light` are the fields of the
 * instance's vertex block. The vertex shader then clears OCT_FLAG_NO_AO on
 * the vertices without a lightmap UV. */
uint pbr_prepass_normal_flags(uint receiver_local_shadow, uint emissive_light)
{
    uint flags = receiver_local_shadow != 0u ? OCT_FLAG_RECEIVER_LOCAL : 0u;
    /* A lightmap that adds its light and has the sky visibility replaces
     * the SSAO (emissive_light_replaces_ssao). The shift by 3 turns the
     * instance's bits into surface flags, as the mesh vertex shader does. */
    const uint surface_flags = emissive_light << 3u;
    const uint kind =
        surface_flags &
        (PBR_SURFACE_EMISSIVE_LIGHT | PBR_SURFACE_STATIC_LIGHTMAP | PBR_SURFACE_LIGHTMAP_REPLACES_PROBES);
    if ((kind == PBR_SURFACE_EMISSIVE_LIGHT || kind == PBR_SURFACE_STATIC_LIGHTMAP) &&
        (surface_flags & PBR_SURFACE_LIGHTMAP_SKY) != 0u)
        flags |= OCT_FLAG_NO_AO;
    return flags;
}

struct PbrPrepassFSOut
{
    float2 normal   : SV_Target0;
    float2 velocity : SV_Target1;
    float  depth    : SV_Target2;
};

float2 pbr_prepass_velocity(float4 clip_curr, float4 clip_prev)
{
    float2 ndc_now = clip_curr.xy / clip_curr.w;
    float2 ndc_prev = clip_prev.xy / clip_prev.w;
    return (ndc_now - ndc_prev) * float2(0.5f, -0.5f);
}

PbrPrepassFSOut pbr_build_prepass_output(float4 position, float3 world_pos,
                                         float3 world_normal,
                                         float4 clip_curr, float4 clip_prev,
                                         uint normal_flags)
{
    PbrPrepassFSOut output;

    /* The derivatives of the world position, at full resolution, give the
     * geometric face normal that the SSAO uses. It is flipped to the side
     * of the interpolated normal. */
    float3 geometric_normal = normalize(cross(ddx(world_pos), ddy(world_pos)));
    if (dot(geometric_normal, normalize(world_normal)) < 0.0f)
        geometric_normal = -geometric_normal;
    output.normal = oct_encode_flagged(geometric_normal, normal_flags);

    output.velocity = pbr_prepass_velocity(clip_curr, clip_prev);
    output.depth = position.z;
    return output;
}

#endif /* SCENE_PBR_PREPASS_COMMON_HLSLI */
