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
 * Each thread does FOG_CELLS cells of a column, one after the other in
 * depth. What depends only on the column, the fog's colour and most of
 * each light's terms, is then worked out once for all of them.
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

/* The cells of a column that a thread does. It divides the volume's depth
 * at both qualities (fog.c). */
#define FOG_CELLS 8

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

/* Adds light `index` to `lit`, the illuminance summed over each cell's
 * length: cell i spans the distances bounds[i] to bounds[i + 1] from the
 * camera, along the unit direction `u`. `spread` is a cell's half width at
 * a distance of 1.
 *
 * A light at distance h from the line gives win / (h^2 + s^2) at distance
 * s along it from its nearest point, with win = 1 - d^4 / range^4 as on
 * surfaces. Its integral is atan(s / h) / h - (h^2 s + s^3 / 3) / range^4,
 * taken over the part of the segment inside the light's range. h is
 * widened by the light's radius and the cell's half width, so a column
 * passing through a small light stays finite. A tube is a sphere at its
 * point nearest the column's line. The cone of a spot light and the side of
 * a one-sided light are taken in each cell at its point nearest the
 * light. */
void fog_point_light(uint index, uint kind, float3 u, float bounds[FOG_CELLS + 1], float spread,
                     inout float3 lit[FOG_CELLS])
{
    float4 position_range = g_point_lights[index].position_range;
    float3 v              = position_range.xyz - fog.volume_origin.xyz;
    float4 direction      = 0.0f.xxxx;
    if (kind != FOG_LIGHT_SPHERE)
        direction = g_point_lights[index].direction;
    if (kind == FOG_LIGHT_TUBE) {
        /* Where the line comes closest to the tube's axis, on the tube. */
        float3 axis   = g_point_lights[index].half_axis.xyz;
        float  along  = dot(u, axis);
        float  square = dot(axis, axis);
        float  across = max(square - along * along, 1.0e-4f * square);
        v += axis * clamp((along * dot(u, v) - dot(axis, v)) / across, -1.0f, 1.0f);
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

/* The lights of one kind in `range` (first | last << 16) that the tile's
 * mask at `mask_base` holds. */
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

/* Adds the point lights' illuminance, summed over each cell's length, to
 * `lit`, for the cells of column `uv` between view depths z[0] and
 * z[FOG_CELLS]. `ray` is the column's ray at a view depth of 1. A column is
 * narrower than a cluster tile, so it is in one tile; the cells take the
 * lights of the depth bins from the first cell's to the last cell's. */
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

/* A SIMD group of 32 threads covers 4 x 4 columns, 2 runs of cells deep. */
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
        float4 value = float4(color + lit[i] * (lights_params.x / ((z[i + 1] - z[i]) * stretch)), 0.0f);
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
