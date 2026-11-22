/* The fog volume's first pass (fog.c): the light that each cell scatters
 * toward the camera, and how much clump it holds.
 *
 * Output, per cell: rgb the fog's radiance in the cell, a how much of the
 * clumps' density it holds, from 0 to 1. The integration pass adds the fog
 * between the clumps itself, so it stays exact.
 *
 * The radiance is the fog's colour (scene_fog_color, in the direction of
 * the cell's column), plus the point lights. A cell takes the lights of
 * its cluster (scene_clustered_lights.hlsli), and each one's illuminance
 * averaged over the cell's length along the column, which has a closed
 * form. So a light that moves in depth lights the fog smoothly, and a
 * light inside a long cell doesn't flicker. The fog scatters their light
 * the same way in every direction.
 *
 * The clumps come from a noise that stays in place in the world. Each frame
 * samples it at another depth in the cell, and blends the result with the
 * previous frame's, read where the same point of the world was in the
 * previous frame's volume. Only the clumps are blended: the radiance is
 * exact each frame, so moving lights leave no trail. */

#include "scene_fog.hlsli"
#include "scene_point_light.hlsli"
#define AERON_CLUSTER_UNIFORM_BINDING register(b1, space2)
#define AERON_CLUSTER_NO_FRAGMENT_BUFFERS 1
#include "scene_clustered_lights.hlsli"

cbuffer FogVolumeLight : register(b0, space2)
{
    SceneFog fog;
    /* World to the specular cube's frame, in rows. */
    float4 world_to_cube[3];
    /* xyz: where the scene's origin is in the noise, in tiles; w: tiles per
     * world unit (0: no clumps). */
    float4 clouds_noise;
    /* xy: the noise values over which a clump's edge goes from none to
     * full. */
    float4 clouds_shape;
    /* x: the detail, y: the clumps' range in world units, z: where in its
     * cell this frame samples (0 to 1), w: how much of this frame goes into
     * the result. */
    float4 clouds_params;
    /* xyz: what moves a point into the previous frame's space; w: 1 when
     * the previous frame can be read. */
    float4 history_shift;
    /* The previous frame's volume (its volume fields only). */
    SceneFog history;
    /* x: how much the point lights light the fog, with the phase (0: they
     * don't). */
    float4 lights_params;
};

TextureCube<float4> g_specular         : register(t0, space0);
SamplerState        g_specular_sampler : register(s0, space0);
Texture3D<float>    g_noise            : register(t1, space0);
SamplerState        g_noise_sampler    : register(s1, space0);
Texture3D<float4>   g_history          : register(t2, space0);
SamplerState        g_history_sampler  : register(s2, space0);
StructuredBuffer<PbrPointLight> g_point_lights : register(t3, space0);
/* The clusters' depth bins and tile masks (scene_clustered_lights.hlsli). */
StructuredBuffer<uint> g_cluster_data : register(t4, space0);
RWTexture3D<float4> g_lit              : register(u0, space1);

#define FOG_LIGHT_SPHERE 0u
#define FOG_LIGHT_SPOT 1u
#define FOG_LIGHT_TUBE 2u

/* How much clump there is at scene position `p`, from 0 to 1. The noise's
 * values are spread evenly from 0 to 1, so a share `coverage` of space is
 * above 1 - coverage: that is inside the clumps. The detail, the same noise
 * at 4 times the frequency, makes their edges ragged. Past 70% of their
 * range from the camera, `distance` away, the clumps fade out. */
float cloud_amount(float3 p, float distance)
{
    float3 q      = p * clouds_noise.w + clouds_noise.xyz;
    float  n      = g_noise.SampleLevel(g_noise_sampler, q, 0.0f);
    float  detail = g_noise.SampleLevel(g_noise_sampler, q * 4.0f + float3(0.37f, 0.61f, 0.13f), 0.0f);
    n += clouds_params.x * (detail - 0.5f);
    return smoothstep(clouds_shape.x, clouds_shape.y, n) *
           (1.0f - smoothstep(0.7f * clouds_params.y, clouds_params.y, distance));
}

/* atan(x1) - atan(x0) for x1 >= x0, without the loss of precision of the
 * difference when both are large. */
float atan_difference(float x0, float x1)
{
    float product = x0 * x1;
    float angle   = atan((x1 - x0) / (1.0f + product));
    return product < -1.0f ? angle + 3.14159265f : angle;
}

/* The illuminance of light `index` averaged over the distances a to b from
 * the camera, along the unit direction `u`. `centre` is the cell's centre,
 * and `spread` its half width at a distance of 1.
 *
 * A light at distance h from the line gives win / (h^2 + s^2) at distance
 * s along it from its nearest point, with win = 1 - d^4 / range^4 as on
 * surfaces. Its integral is atan(s / h) / h - (h^2 s + s^3 / 3) / range^4,
 * taken over the part of the segment inside the light's range. h is
 * widened by the light's radius and the cell's half width, so a column
 * passing through a small light stays finite. A tube is a sphere at its
 * point nearest the cell's centre. The cone of a spot light and the side of
 * a one-sided light are taken at the segment's point nearest the light. */
float3 fog_point_light(uint index, uint kind, float3 u, float a, float b, float3 centre, float spread)
{
    PbrPointLight light    = g_point_lights[index];
    float3        position = light.position_range.xyz;
    if (kind == FOG_LIGHT_TUBE) {
        float3 axis     = light.half_axis.xyz;
        float  inv_half = light.direction.w;
        position += axis * clamp(dot(centre - position, axis) * (inv_half * inv_half), -1.0f, 1.0f);
    }
    float3 v      = position - fog.volume_origin.xyz;
    float  t0     = dot(v, u);
    float  b2     = max(dot(v, v) - t0 * t0, 0.0f);
    float  inv_r2 = light.position_range.w;
    if (!(b2 * inv_r2 < 1.0f))
        return 0.0f.xxx;
    float chord = sqrt(1.0f / inv_r2 - b2);
    float s0    = max(a - t0, -chord);
    float s1    = min(b - t0, chord);
    if (!(s1 > s0))
        return 0.0f.xxx;
    float radius   = light.color.w;
    float width    = spread * max(t0, 0.0f);
    float h        = sqrt(b2 + radius * radius + width * width);
    float integral = atan_difference(s0 / h, s1 / h) / h -
                     inv_r2 * inv_r2 * (b2 * (s1 - s0) + (s1 * s1 * s1 - s0 * s0 * s0) / 3.0f);
    float  factor   = 1.0f;
    float3 from     = u * (t0 + clamp(0.0f, s0, s1)) - v;
    float3 outward  = from * rsqrt(max(dot(from, from), 1.0e-12f));
    if (kind == FOG_LIGHT_SPOT) {
        float cone = saturate(dot(light.direction.xyz, outward) * light.direction.w + light.half_axis.x);
        factor     = cone * cone;
    } else if (radius < 0.0f) {
        factor = saturate(dot(light.direction.xyz, outward));
    }
    return light.color.rgb * (max(integral, 0.0f) * factor / (b - a));
}

/* The lights of one kind in `range` (first | last << 16) that the tile's
 * mask at `mask_base` holds. */
float3 fog_light_range(uint range, uint mask_base, uint kind, float3 u, float a, float b, float3 centre,
                       float spread)
{
    float3 sum   = 0.0f.xxx;
    uint   first = range & 0xffffu;
    uint   last  = range >> 16u;
    if (first > last)
        return sum;
    for (uint word = first >> 5u; word <= (last >> 5u); ++word) {
        uint mask = g_cluster_data[mask_base + word] & clustered_light_range_bits(word, first, last);
        while (mask != 0u) {
            uint index = (word << 5u) + firstbitlow(mask);
            mask &= mask - 1u;
            sum += fog_point_light(index, kind, u, a, b, centre, spread);
        }
    }
    return sum;
}

/* The point lights' illuminance averaged over the cell of column `uv`
 * between view depths z0 and z1. `ray` is the column's ray at a view depth
 * of 1. A cell is narrower than a cluster tile, so its column is in one
 * tile; it can cross a depth bin, so it takes the lights of the bins at
 * both its ends. */
float3 fog_point_lights(float2 uv, float3 ray, float z0, float z1)
{
    uint2 tile = (uint2)(uv * float2(fs_cluster_viewport_width, fs_cluster_viewport_height)) /
                 fs_cluster_tile_size;
    tile           = min(tile, uint2(fs_cluster_grid_x, fs_cluster_grid_y) - 1u);
    uint mask_base = clustered_light_mask_base(tile.y * fs_cluster_grid_x + tile.x);
    uint bin1      = clustered_light_depth_slice(z1);
    uint3 first    = uint3(AERON_CLUSTER_EMPTY_RANGE, AERON_CLUSTER_EMPTY_RANGE, AERON_CLUSTER_EMPTY_RANGE);
    uint3 last     = 0u.xxx;
    for (uint bin = clustered_light_depth_slice(z0); bin <= bin1; ++bin) {
        uint  base   = AERON_CLUSTER_BIN_WORDS * bin;
        uint3 ranges = uint3(g_cluster_data[base], g_cluster_data[base + 1u], g_cluster_data[base + 2u]);
        first        = min(first, ranges & 0xffffu);
        last         = max(last, ranges >> 16u);
    }
    uint3  ranges  = first | last << 16u;
    float  stretch = length(ray);
    float3 u       = ray / stretch;
    float  a       = z0 * stretch;
    float  b       = z1 * stretch;
    float3 centre  = fog.volume_origin.xyz + u * (0.5f * (a + b));
    float  spread  = 1.0f / (fog.volume_right.w * fog.volume_size.x);
    return fog_light_range(ranges.x, mask_base, FOG_LIGHT_SPHERE, u, a, b, centre, spread) +
           fog_light_range(ranges.y, mask_base, FOG_LIGHT_SPOT, u, a, b, centre, spread) +
           fog_light_range(ranges.z, mask_base, FOG_LIGHT_TUBE, u, a, b, centre, spread);
}

[numthreads(4, 4, 4)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint3 size = (uint3)fog.volume_size.xyz;
    if (any(id >= size))
        return;
    float2 uv        = ((float2)id.xy + 0.5f) / (float2)size.xy;
    float3 ray       = scene_fog_volume_ray(fog, uv);
    float3 direction = normalize(ray);
    float3 sky       = float3(0.0f, 0.0f, 0.0f);
    [branch] if (fog.params.z > 0.0f) {
        float3 local = float3(dot(direction, world_to_cube[0].xyz), dot(direction, world_to_cube[1].xyz),
                              dot(direction, world_to_cube[2].xyz));
        sky = max(g_specular.SampleLevel(g_specular_sampler, normalize(local), fog.params.w).rgb, 0.0f);
    }
    float4 value = float4(scene_fog_color(fog, direction, sky), 0.0f);
    [branch] if (lights_params.x > 0.0f && fs_cluster_point_count > 0u) {
        float z0 = scene_fog_boundary_depth(fog, (float)id.z);
        float z1 = scene_fog_boundary_depth(fog, (float)id.z + 1.0f);
        value.rgb += lights_params.x * fog_point_lights(uv, ray, z0, z1);
    }
    [branch] if (clouds_noise.w > 0.0f) {
        float depth = scene_fog_boundary_depth(fog, (float)id.z + clouds_params.z);
        value.a     = cloud_amount(fog.volume_origin.xyz + ray * depth, depth * length(ray));
    }
    [branch] if (history_shift.w > 0.0f) {
        float  centre  = scene_fog_boundary_depth(fog, (float)id.z + 0.5f);
        float3 before  = fog.volume_origin.xyz + ray * centre + history_shift.xyz - history.volume_origin.xyz;
        float2 before_uv;
        float  depth    = scene_fog_volume_locate(history, before, before_uv);
        float  boundary = scene_fog_boundary_index(history, depth);
        if (dot(before, history.volume_forward.xyz) > 0.0f && all(before_uv >= 0.0f) && all(before_uv <= 1.0f) &&
            boundary <= history.volume_size.z) {
            float4 previous = g_history.SampleLevel(g_history_sampler,
                                                    float3(before_uv, boundary / history.volume_size.z), 0.0f);
            value.a = lerp(previous.a, value.a, clouds_params.w);
        }
    }
    g_lit[id] = value;
}
