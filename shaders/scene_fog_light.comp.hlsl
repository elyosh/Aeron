/* The fog volume's first pass (fog.c): the light that each cell scatters
 * toward the camera, and how much cloud it holds.
 *
 * Output, per cell: rgb is the fog's radiance in the cell, a how much cloud
 * it holds, from 0 to 1. The integration pass adds the fog outside the
 * clouds itself, so that part stays exact.
 *
 * The radiance is the fog's colour (scene_fog_color, in the direction of
 * the cell's column), plus the point lights. A cell takes the lights of its
 * cluster (scene_clustered_lights.hlsli). For each light, it takes the
 * illuminance averaged over the cell's length along the column, which has
 * a closed form. This way, a light moving in depth lights the fog smoothly,
 * and a light inside a long cell doesn't flicker. The fog scatters the
 * light equally in every direction.
 *
 * Each thread does FOG_CELLS cells of a column, one after the other in
 * depth, so the work that depends only on the column is done once for all
 * of them: the fog's colour and most of each light's terms.
 *
 * The clouds come from a noise that is fixed in the world. Each frame
 * samples it at a different depth in the cell and blends the result with
 * the previous frame's volume, at the same point of the world. Only the
 * clouds are blended: the radiance is exact on each frame, so moving lights
 * leave no trail. */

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
     * world unit (0: no clouds). */
    float4 clouds_noise;
    /* xy: the noise values where a cloud's edge starts and ends. */
    float4 clouds_shape;
    /* x: the detail, y: the clouds' range in world units, z: where in its
     * cell this frame samples (0 to 1), w: the weight of this frame in the
     * blend. */
    float4 clouds_params;
    /* xyz: the offset from this frame's scene space to the previous
     * frame's; w: 1 when the previous frame can be read. */
    float4 history_shift;
    /* The previous frame's fog. Only its volume fields are set. */
    SceneFog history;
    /* x: the strength of the point lights in the fog, divided by 4 pi for
     * the phase function (0: off); y: 1 / the distance from the camera
     * over which they fade in (huge: no fade). */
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

/* The cells of a column that each thread does. The volume's depth must be a
 * multiple of it at both qualities (fog.c). */
#define FOG_CELLS 8

/* How much cloud there is at scene position `p`, from 0 to 1. The noise's
 * values are spread evenly from 0 to 1, so the fraction `coverage` of space
 * is above 1 - coverage: that is inside the clouds. The detail, the same
 * noise at 4 times the frequency, makes their edges ragged. `distance` is
 * the distance from the camera: clouds fade out past 70% of their range. */
float cloud_amount(float3 p, float distance)
{
    float3 q      = p * clouds_noise.w + clouds_noise.xyz;
    float  n      = g_noise.SampleLevel(g_noise_sampler, q, 0.0f);
    float  detail = g_noise.SampleLevel(g_noise_sampler, q * 4.0f + float3(0.37f, 0.61f, 0.13f), 0.0f);
    n += clouds_params.x * (detail - 0.5f);
    return smoothstep(clouds_shape.x, clouds_shape.y, n) *
           (1.0f - smoothstep(0.7f * clouds_params.y, clouds_params.y, distance));
}

/* atan(x1) - atan(x0) for x1 >= x0. Subtracting the two loses precision
 * when both are large. */
float atan_difference(float x0, float x1)
{
    float product = x0 * x1;
    float angle   = atan((x1 - x0) / (1.0f + product));
    return product < -1.0f ? angle + 3.14159265f : angle;
}

/* Adds the illuminance of light `index`, integrated over each cell's
 * length, to `lit`. Cell i spans the distances bounds[i] to bounds[i + 1]
 * from the camera, along the unit direction `u`. `spread` is a cell's half
 * width at a distance of 1.
 *
 * A light at distance h from the line gives win / (h^2 + s^2) at distance
 * s along it from its nearest point, with win = 1 - d^4 / range^4 as on
 * surfaces. The integral is atan(s / h) / h - (h^2 s + s^3 / 3) / range^4,
 * over the part of the segment inside the light's range. h is widened by
 * the light's radius and the cell's half width, so the result stays finite
 * when a column passes through a small light. The cone of a spot light and
 * the side of a one-sided light are evaluated once per cell, at the cell's
 * point nearest the light.
 *
 * A tube is treated as a sphere at the tube's point nearest the middle of
 * the cells, which moves smoothly between columns. The point nearest the
 * column's line would jump between the tube's ends where columns are nearly
 * parallel to the tube, as for a bolt flying past the camera. */
void fog_point_light(uint index, uint kind, float3 u, float bounds[FOG_CELLS + 1], float spread,
                     inout float3 lit[FOG_CELLS])
{
    float4 position_range = g_point_lights[index].position_range;
    float3 v              = position_range.xyz - fog.volume_origin.xyz;
    float4 direction      = 0.0f.xxxx;
    if (kind != FOG_LIGHT_SPHERE)
        direction = g_point_lights[index].direction;
    if (kind == FOG_LIGHT_TUBE) {
        float3 axis   = g_point_lights[index].half_axis.xyz;
        float3 middle = u * (0.5f * (bounds[0] + bounds[FOG_CELLS]));
        v += axis * clamp(dot(middle - v, axis) * (direction.w * direction.w), -1.0f, 1.0f);
    }
    float t0     = dot(v, u);
    float b2     = max(dot(v, v) - t0 * t0, 0.0f);
    float inv_r2 = position_range.w;
    if (!(b2 * inv_r2 < 1.0f))
        return;
    float chord = sqrt(1.0f / inv_r2 - b2);
    if (!(t0 + chord > bounds[0] && t0 - chord < bounds[FOG_CELLS]))
        return;
    float4 color      = g_point_lights[index].color;
    float  width      = spread * max(t0, 0.0f);
    float  inv_h      = rsqrt(b2 + color.w * color.w + width * width);
    float  window     = inv_r2 * inv_r2;
    bool   oriented   = kind == FOG_LIGHT_SPOT || color.w < 0.0f;
    float  spot_offset = 0.0f;
    if (kind == FOG_LIGHT_SPHERE && oriented)
        direction = g_point_lights[index].direction;
    if (kind == FOG_LIGHT_SPOT)
        spot_offset = g_point_lights[index].half_axis.x;
    [unroll] for (int i = 0; i < FOG_CELLS; i++) {
        float s0 = max(bounds[i] - t0, -chord);
        float s1 = min(bounds[i + 1] - t0, chord);
        if (s1 > s0) {
            float integral = atan_difference(s0 * inv_h, s1 * inv_h) * inv_h -
                             window * (b2 * (s1 - s0) + (s1 * s1 * s1 - s0 * s0 * s0) * (1.0f / 3.0f));
            if (oriented) {
                float3 from    = u * (t0 + clamp(0.0f, s0, s1)) - v;
                float3 outward = from * rsqrt(max(dot(from, from), 1.0e-12f));
                float  side    = dot(direction.xyz, outward);
                if (kind == FOG_LIGHT_SPOT) {
                    float cone = saturate(side * direction.w + spot_offset);
                    integral *= cone * cone;
                } else {
                    integral *= saturate(side);
                }
            }
            lit[i] += color.rgb * max(integral, 0.0f);
        }
    }
}

/* Adds the lights of one kind in `range` (first | last << 16) that are set
 * in the tile's mask at `mask_base`. */
void fog_light_range(uint range, uint mask_base, uint kind, float3 u, float bounds[FOG_CELLS + 1], float spread,
                     inout float3 lit[FOG_CELLS])
{
    uint first = range & 0xffffu;
    uint last  = range >> 16u;
    if (first > last)
        return;
    for (uint word = first >> 5u; word <= (last >> 5u); ++word) {
        uint mask = g_cluster_data[mask_base + word] & clustered_light_range_bits(word, first, last);
        while (mask != 0u) {
            uint index = (word << 5u) + firstbitlow(mask);
            mask &= mask - 1u;
            fog_point_light(index, kind, u, bounds, spread, lit);
        }
    }
}

/* Adds the point lights' illuminance, integrated over each cell's length,
 * to `lit`, for the cells of column `uv` between view depths z[0] and
 * z[FOG_CELLS]. `ray` is the column's ray at a view depth of 1. A column is
 * narrower than a cluster tile, so it is inside one tile. The cells take
 * the lights of all the depth bins they span. */
void fog_point_lights(float2 uv, float3 ray, float z[FOG_CELLS + 1], inout float3 lit[FOG_CELLS])
{
    uint2 tile = (uint2)(uv * float2(fs_cluster_viewport_width, fs_cluster_viewport_height)) /
                 fs_cluster_tile_size;
    tile           = min(tile, uint2(fs_cluster_grid_x, fs_cluster_grid_y) - 1u);
    uint  mask_base = clustered_light_mask_base(tile.y * fs_cluster_grid_x + tile.x);
    uint  bin1      = clustered_light_depth_slice(z[FOG_CELLS]);
    uint3 first     = uint3(AERON_CLUSTER_EMPTY_RANGE, AERON_CLUSTER_EMPTY_RANGE, AERON_CLUSTER_EMPTY_RANGE);
    uint3 last      = 0u.xxx;
    for (uint bin = clustered_light_depth_slice(z[0]); bin <= bin1; ++bin) {
        uint  base   = AERON_CLUSTER_BIN_WORDS * bin;
        uint3 ranges = uint3(g_cluster_data[base], g_cluster_data[base + 1u], g_cluster_data[base + 2u]);
        first        = min(first, ranges & 0xffffu);
        last         = max(last, ranges >> 16u);
    }
    uint3  ranges  = first | last << 16u;
    float  stretch = length(ray);
    float3 u       = ray / stretch;
    float  bounds[FOG_CELLS + 1];
    [unroll] for (int i = 0; i <= FOG_CELLS; i++)
        bounds[i] = z[i] * stretch;
    float spread = 1.0f / (fog.volume_right.w * fog.volume_size.x);
    fog_light_range(ranges.x, mask_base, FOG_LIGHT_SPHERE, u, bounds, spread, lit);
    fog_light_range(ranges.y, mask_base, FOG_LIGHT_SPOT, u, bounds, spread, lit);
    fog_light_range(ranges.z, mask_base, FOG_LIGHT_TUBE, u, bounds, spread, lit);
}

/* A SIMD group of 32 threads covers 4 x 4 columns and 2 runs of cells in
 * depth. */
[numthreads(4, 4, 4)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint3 size  = (uint3)fog.volume_size.xyz;
    uint  first = id.z * FOG_CELLS;
    if (any(id.xy >= size.xy) || first >= size.z)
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
    float3 color = scene_fog_color(fog, direction, sky);
    float  z[FOG_CELLS + 1];
    float3 lit[FOG_CELLS];
    [unroll] for (int i = 0; i <= FOG_CELLS; i++)
        z[i] = scene_fog_boundary_depth(fog, (float)(first + i));
    [unroll] for (int i = 0; i < FOG_CELLS; i++)
        lit[i] = 0.0f.xxx;
    [branch] if (lights_params.x > 0.0f && fs_cluster_point_count > 0u)
        fog_point_lights(uv, ray, z, lit);
    float stretch = length(ray);
    [unroll] for (int i = 0; i < FOG_CELLS; i++) {
        uint3  cell  = uint3(id.xy, first + i);
        /* The point lights fade in near the camera, along a smoothstep. */
        float  fade  = saturate(0.5f * (z[i] + z[i + 1]) * stretch * lights_params.y);
        float  scale = lights_params.x * fade * fade * (3.0f - 2.0f * fade) / ((z[i + 1] - z[i]) * stretch);
        float4 value = float4(color + lit[i] * scale, 0.0f);
        [branch] if (clouds_noise.w > 0.0f) {
            float depth = scene_fog_boundary_depth(fog, (float)cell.z + clouds_params.z);
            value.a     = cloud_amount(fog.volume_origin.xyz + ray * depth, depth * stretch);
        }
        [branch] if (history_shift.w > 0.0f) {
            float  centre = scene_fog_boundary_depth(fog, (float)cell.z + 0.5f);
            float3 before = fog.volume_origin.xyz + ray * centre + history_shift.xyz - history.volume_origin.xyz;
            float2 before_uv;
            float  depth    = scene_fog_volume_locate(history, before, before_uv);
            float  boundary = scene_fog_boundary_index(history, depth);
            if (dot(before, history.volume_forward.xyz) > 0.0f && all(before_uv >= 0.0f) &&
                all(before_uv <= 1.0f) && boundary <= history.volume_size.z) {
                float4 previous = g_history.SampleLevel(g_history_sampler,
                                                        float3(before_uv, boundary / history.volume_size.z), 0.0f);
                value.a = lerp(previous.a, value.a, clouds_params.w);
            }
        }
        g_lit[cell] = value;
    }
}
