/*
 * The fog over the sky (AeronScene_SetFog). Drawn with the sky's vertex
 * shader and depth state after everything that is drawn on the sky (the sky
 * cube, sun discs, stars, SKY billboards and the overlay), so it covers the
 * sky and leaves the meshes alone. The vertex shader's direction is in
 * world space here. The output blends with SRC_ALPHA: the sky keeps
 * 1 - sky_opacity of its light, and the fog's colour makes up the rest.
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
    return float4(scene_fog_color(fog, direction, sky), fog.params.y);
}
