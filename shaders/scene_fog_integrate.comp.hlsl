/* The fog volume's second pass (fog.c): walks each column of cells from the
 * camera and adds them up.
 *
 * Input: the lit cells (scene_fog_light.comp), which hold how much cloud
 * each cell has. The fog outside the clouds has the same density
 * everywhere, so this pass adds it exactly, up to where the fog stops.
 * Output, per cell: rgb is the light the fog adds between the camera and
 * the cell's far boundary, a the optical depth up to there. A cell with
 * radiance L and optical depth tau adds L * (1 - exp(-tau)), times the
 * transmittance in front of it. This is exact when the density and the
 * radiance are constant in the cell. */

#include "scene_fog.hlsli"

cbuffer FogVolumeIntegrate : register(b0, space2)
{
    SceneFog fog;
    /* In world units: x the clear space around the camera, y where the fog
     * stops (0: never), z the density that clouds add to the fog. */
    float4 integrate_params;
};

Texture3D<float4>   g_lit    : register(t0, space0);
/* The spot lights' radiance in rgb, and in a the share of the cell that
 * the sun lights when ships shadow it, both averaged over frames
 * (scene_fog_spot.comp). */
Texture3D<float4>   g_spot   : register(t1, space0);
RWTexture3D<float4> g_volume : register(u0, space1);

/* The average density between distances a and b along a ray, as a
 * fraction of the full density, when it rises from 0 at the camera to full
 * at distance `start`. */
float start_share(float a, float b, float start)
{
    if (start <= 0.0f || a >= start)
        return 1.0f;
    float fa = a * a / (2.0f * start);
    float fb = b < start ? b * b / (2.0f * start) : b - 0.5f * start;
    return (fb - fa) / max(b - a, 1.0e-6f);
}

/* The fraction of the distance from a to b along a ray that is before the
 * fog stops. */
float range_share(float a, float b, float range)
{
    if (range <= 0.0f)
        return 1.0f;
    return saturate((range - a) / max(b - a, 1.0e-6f));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint3 size = (uint3)fog.volume_size.xyz;
    if (any(id.xy >= size.xy))
        return;
    float3 ray           = scene_fog_volume_ray(fog, ((float2)id.xy + 0.5f) / (float2)size.xy);
    float  stretch       = length(ray);
    /* Without shadows, the light pass puts the sun in the cells' colour
     * and a is 0. */
    float3 sun           = scene_fog_sun(fog, ray / stretch);
    float3 light         = float3(0.0f, 0.0f, 0.0f);
    float  transmittance = 1.0f;
    float  depth         = 0.0f;
    float  near          = 0.0f;
    for (uint k = 0; k < size.z; k++) {
        float  far     = scene_fog_boundary_depth(fog, (float)k + 1.0f) * stretch;
        float4 cell    = g_lit.Load(int4(id.xy, k, 0));
        float4 spot    = g_spot.Load(int4(id.xy, k, 0));
        cell.rgb      += spot.rgb + sun * spot.a;
        float  density = fog.params.x * range_share(near, far, integrate_params.y) + integrate_params.z * cell.a;
        float  tau     = density * (far - near) * start_share(near, far, integrate_params.x);
        float  kept    = exp(-tau);
        light         += transmittance * cell.rgb * (1.0f - kept);
        transmittance *= kept;
        depth         += tau;
        g_volume[uint3(id.xy, k)] = float4(light, depth);
        near = far;
    }
}
