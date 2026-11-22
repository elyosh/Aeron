/*
 * The fog over the sky (AeronScene_SetFog). Drawn with the sky's vertex
 * shader and depth state after everything that is drawn on the sky (the sky
 * cube, sun discs, stars, SKY billboards and the overlay), so it covers the
 * sky and leaves the meshes alone. The vertex shader's direction is in
 * world space here. The output blends with SRC_ALPHA: the sky keeps
 * 1 - sky_opacity of its light, and the fog makes up the rest.
 *
 * With the volume, the clumps show against the sky. The haze between them
 * covers the sky as sky_opacity says, as without the volume. The clumps
 * hide it further by their own density: the sky keeps exp(-extra) of what
 * the haze leaves, where `extra` is the optical depth the clumps add along
 * the pixel's column, over the haze's own. So a dense clump hides the sky
 * even with sky_opacity at 0, and fog without clumps looks as it did. The
 * fog's light is the average radiance of the column's fog.
 */

#include "scene_fog.hlsli"

cbuffer FogSkyPS : register(b0, space3)
{
    SceneFog fog;
    /* World to the specular cube's frame, in rows. */
    float4 world_to_cube[3];
};

TextureCube<float4> g_specular : register(t0, space2);
SamplerState        g_sampler  : register(s0, space2);
/* The fog volume, storage texture 0. */
Texture3D<float4>   g_fog_volume : register(t1, space2);

float4 main(float4 position : SV_Position, float3 world_direction : TEXCOORD0) : SV_Target
{
    float3 direction     = normalize(world_direction);
    float3 sky           = float3(0.0f, 0.0f, 0.0f);
    [branch] if (fog.params.z > 0.0f) {
        float3 local = float3(dot(direction, world_to_cube[0].xyz), dot(direction, world_to_cube[1].xyz),
                              dot(direction, world_to_cube[2].xyz));
        sky = max(g_specular.SampleLevel(g_sampler, normalize(local), fog.params.w).rgb,
                  0.0f);
    }
    float3 color   = scene_fog_color(fog, direction, sky);
    float  opacity = fog.params.y;
    if (scene_fog_volume_on(fog)) {
        float4 volume  = scene_fog_volume_read_far(g_fog_volume, fog, direction);
        float  covered = 1.0f - exp(-volume.a);
        if (covered > 1.0e-4f)
            color = volume.rgb / covered;
        /* The column runs to depth R: R / cos(angle to the view axis). */
        float length = fog.volume_origin.w / max(dot(direction, fog.volume_forward.xyz), 1.0e-3f);
        float extra  = max(volume.a - fog.volume_grid.w * length, 0.0f);
        opacity      = 1.0f - (1.0f - opacity) * exp(-extra);
    }
    return float4(color, opacity);
}
