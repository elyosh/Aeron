/*
 * The fog over the sky (AeronScene_SetFog). It's drawn with the sky's vertex
 * shader and depth state, after everything drawn on the sky (the sky cube,
 * sun discs, stars, SKY billboards and the overlay), so it covers the sky
 * and leaves the meshes alone. The vertex shader's direction is in world
 * space here. The output blends with SRC_ALPHA.
 *
 * The sky is seen through all of the fog. Without the volume, the fog
 * covers fog.params.y of it: what all of the fog hides, or all of it when
 * the fog never stops. With the volume, the sky keeps the volume's
 * transmittance along the pixel's column, which includes the clouds, then
 * the transmittance of the fog past the volume, up to where the fog stops.
 * When the fog never stops, it covers the sky: the pixel gets the volume's
 * light, then the fog's colour for the light that gets through the
 * volume.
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
        float4 volume = scene_fog_volume_read_far(g_fog_volume, fog, direction);
        float  kept   = exp(-volume.a);
        float  past   = scene_fog_sky_past_volume(fog, direction);
        if (past >= 0.0f) {
            /* The fog past the volume, up to where it stops, then the sky
             * through all of it. Blended with SRC_ALPHA: the light divided
             * by the opacity. */
            float past_kept = exp(-fog.volume_grid.w * past);
            float3 light    = volume.rgb + color * (kept * (1.0f - past_kept));
            kept *= past_kept;
            if (kept < 0.9999f)
                color = light / (1.0f - kept);
            opacity = 1.0f - kept;
        } else {
            color   = volume.rgb + color * kept;
            opacity = 1.0f;
        }
    }
    return float4(color, opacity);
}
