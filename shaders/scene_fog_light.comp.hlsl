/* The fog volume's first pass (fog.c): the light that each cell scatters
 * toward the camera, and how dense the cell is.
 *
 * Output, per cell: rgb the fog's radiance in the cell (scene_fog_color, in
 * the direction of the cell's column), a the cell's density as a multiple
 * of the average one. Half floats can't hold the density per world unit
 * precisely, which is around 1e-5.
 *
 * With clumps, the density comes from a noise that stays in place in the
 * world. Each frame samples it at another depth in the cell, and blends the
 * result with the previous frame's, read where the same point of the world
 * was in the previous frame's volume. */

#include "scene_fog.hlsli"

cbuffer FogVolumeLight : register(b0, space2)
{
    SceneFog fog;
    /* World to the specular cube's frame, in rows. */
    float4 world_to_cube[3];
    /* xyz: where the scene's origin is in the noise, in tiles; w: tiles per
     * world unit (0: no clumps). */
    float4 clouds_noise;
    /* x, y: the density between the clumps and inside them, as multiples
     * of the average; zw: the noise values over which a clump's edge goes
     * from one to the other. */
    float4 clouds_density;
    /* x: the detail, y: the clumps' range in world units (0: none), z: where
     * in its cell this frame samples (0 to 1), w: how much of this frame
     * goes into the result. */
    float4 clouds_params;
    /* xyz: what moves a point into the previous frame's space; w: 1 when
     * the previous frame can be read. */
    float4 history_shift;
    /* The previous frame's volume (its volume fields only). */
    SceneFog history;
};

TextureCube<float4> g_specular         : register(t0, space0);
SamplerState        g_specular_sampler : register(s0, space0);
Texture3D<float>    g_noise            : register(t1, space0);
SamplerState        g_noise_sampler    : register(s1, space0);
Texture3D<float4>   g_history          : register(t2, space0);
SamplerState        g_history_sampler  : register(s2, space0);
RWTexture3D<float4> g_lit              : register(u0, space1);

/* The density at scene position `p`, as a multiple of the average. The
 * noise's values are spread evenly from 0 to 1, so a share `coverage` of
 * space is above 1 - coverage: that is inside the clumps. The detail, the
 * same noise at 4 times the frequency, makes their edges ragged. fog.c
 * measures the clumps' average share of space the same way
 * (fog_cloud_share). Past 70% of their range from the camera, `distance`
 * away, the clumps fade out. */
float cloud_density(float3 p, float distance)
{
    float3 q      = p * clouds_noise.w + clouds_noise.xyz;
    float  n      = g_noise.SampleLevel(g_noise_sampler, q, 0.0f);
    float  detail = g_noise.SampleLevel(g_noise_sampler, q * 4.0f + float3(0.37f, 0.61f, 0.13f), 0.0f);
    n += clouds_params.x * (detail - 0.5f);
    float shape = smoothstep(clouds_density.z, clouds_density.w, n);
    if (clouds_params.y > 0.0f)
        shape *= 1.0f - smoothstep(0.7f * clouds_params.y, clouds_params.y, distance);
    return lerp(clouds_density.x, clouds_density.y, shape);
}

[numthreads(4, 4, 4)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint3 size = (uint3)fog.volume_size.xyz;
    if (any(id >= size))
        return;
    float3 ray       = scene_fog_volume_ray(fog, ((float2)id.xy + 0.5f) / (float2)size.xy);
    float3 direction = normalize(ray);
    float3 sky       = float3(0.0f, 0.0f, 0.0f);
    [branch] if (fog.params.z > 0.0f) {
        float3 local = float3(dot(direction, world_to_cube[0].xyz), dot(direction, world_to_cube[1].xyz),
                              dot(direction, world_to_cube[2].xyz));
        sky = max(g_specular.SampleLevel(g_specular_sampler, normalize(local), fog.params.w).rgb, 0.0f);
    }
    float4 value = float4(scene_fog_color(fog, direction, sky), 1.0f);
    [branch] if (clouds_noise.w > 0.0f) {
        float depth = scene_fog_boundary_depth(fog, (float)id.z + clouds_params.z);
        value.a     = cloud_density(fog.volume_origin.xyz + ray * depth, depth * length(ray));
    }
    [branch] if (history_shift.w > 0.0f) {
        float  centre  = scene_fog_boundary_depth(fog, (float)id.z + 0.5f);
        float3 before  = fog.volume_origin.xyz + ray * centre + history_shift.xyz - history.volume_origin.xyz;
        float2 uv;
        float  depth    = scene_fog_volume_locate(history, before, uv);
        float  boundary = scene_fog_boundary_index(history, depth);
        if (dot(before, history.volume_forward.xyz) > 0.0f && all(uv >= 0.0f) && all(uv <= 1.0f) &&
            boundary <= history.volume_size.z) {
            float4 previous = g_history.SampleLevel(g_history_sampler,
                                                    float3(uv, boundary / history.volume_size.z), 0.0f);
            value = lerp(previous, value, clouds_params.w);
        }
    }
    g_lit[id] = value;
}
