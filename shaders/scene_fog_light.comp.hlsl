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
 * light equally in every direction. The spot lights go to their own volume,
 * along a line that moves across the column from frame to frame, and
 * scene_fog_spot.comp averages them over frames (fog_point_lights).
 *
 * Each thread does FOG_CELLS cells of a column, one after the other in
 * depth, so the work that depends only on the column is done once for all
 * of them: the fog's colour and most of each light's terms.
 *
 * At quality 3, ships shadow the sun glow. Each cell tests FOG_SHADOW_TAPS
 * points against the fog's shadow map (directional_shadow.c), one in each
 * quarter of the column and of the cell's depth, and the points move on
 * each frame. The share of them that is lit goes to the alpha of the spot
 * lights' volume, which scene_fog_spot.comp averages over frames, and the
 * integration pass adds the sun times that share. With one point, each
 * frame's result was 0 or 1, and each depth slice showed its own copy of
 * the caster's outline.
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
    /* xy: where this frame's line for the spot lights is in its column,
     * across and down, from -0.5 to 0.5 of a column; z: where in its cell
     * the shadow test is, from 0 to 1. */
    float4 spot_jitter;
    /* Scene space to the fog's shadow map: xy from -1 to 1 across it, z
     * from 0 to 1 toward the light. */
    row_major float4x4 sun_shadow;
    /* x: 1 when the map was drawn this frame, y: the depth bias. */
    float4 sun_shadow_params;
};

TextureCube<float4> g_specular         : register(t0, space0);
SamplerState        g_specular_sampler : register(s0, space0);
Texture3D<float>    g_noise            : register(t1, space0);
SamplerState        g_noise_sampler    : register(s1, space0);
Texture3D<float4>   g_history          : register(t2, space0);
SamplerState        g_history_sampler  : register(s2, space0);
/* The fog's shadow map: each texel holds the depth of the caster nearest to
 * the light. */
Texture2D<float>    g_sun_shadow         : register(t3, space0);
SamplerState        g_sun_shadow_sampler : register(s3, space0);
StructuredBuffer<PbrPointLight> g_point_lights : register(t4, space0);
/* The clusters' depth bins and tile masks (scene_clustered_lights.hlsli). */
StructuredBuffer<uint> g_cluster_data : register(t5, space0);
RWTexture3D<float4> g_lit              : register(u0, space1);
/* The spot lights' radiance in each cell, along this frame's jittered line
 * (scene_fog_spot.comp averages it over frames). */
RWTexture3D<float4> g_spot             : register(u1, space1);

#define FOG_LIGHT_SPHERE 0u
#define FOG_LIGHT_SPOT 1u
#define FOG_LIGHT_TUBE 2u

/* The cells of a column that each thread does. The volume's depth must be a
 * multiple of it at both qualities (fog.c). */
#define FOG_CELLS 8

/* The shadow tests in each cell on each frame. */
#define FOG_SHADOW_TAPS 4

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

/* A spot light's cone, or a one-sided light's side, along a column. Seen
 * from the light, every point of the column lies in one plane, at an angle
 * psi = atan(s / b) from the column's nearest point, s along the column and
 * b away from it. The cosine to the light's axis is then r cos(psi -
 * psi_axis), so the factor is clamp(k cos x + offset, 0, 1), squared for a
 * spot light, with x = psi - psi_axis. Its integral over x has a closed
 * form, and the light's 1 / d^2 is even in psi, so a cell gets the exact
 * average of the factor over its points. Taking the factor at one point per
 * cell made the light pulse as cells slid past it. */
struct FogCone
{
    float k;
    float offset;
    bool  squared;
    /* Where the factor stops being 1, and where it reaches 0. */
    float x_in;
    float x_out;
    float ramp_in;
    /* The integral over half a turn. */
    float half_turn;
    float psi_axis;
    float inv_b;
};

/* A primitive of k cos t + offset, or of its square. */
float fog_cone_ramp(FogCone c, float t)
{
    float sin_t = sin(t);
    if (c.squared)
        return c.k * c.k * 0.5f * (t + sin_t * cos(t)) + 2.0f * c.k * c.offset * sin_t +
               c.offset * c.offset * t;
    return c.k * sin_t + c.offset * t;
}

/* The factor's integral from 0 to x, for x from -pi to pi. */
float fog_cone_integral(FogCone c, float x)
{
    float ax       = abs(x);
    float integral = min(ax, c.x_in) + fog_cone_ramp(c, clamp(ax, c.x_in, c.x_out)) - c.ramp_in;
    return x < 0.0f ? -integral : integral;
}

/* The same for any x: the factor repeats every turn. */
float fog_cone_integral_any(FogCone c, float x)
{
    float turns = round(x * (0.5f / 3.14159265f));
    return 2.0f * turns * c.half_turn + fog_cone_integral(c, x - turns * 6.28318531f);
}

/* `v` is the light from the camera, and t0 the distance along the column's
 * unit direction `u` to its point nearest the light. */
FogCone fog_cone(float3 u, float3 v, float t0, float4 direction, float spot_offset, bool spot)
{
    FogCone c;
    /* From its own length: b^2 = |v|^2 - t0^2 loses its precision when the
     * column passes close to the light, and a direction longer than 1 made
     * the closed form overflow into bright squares. */
    float3 nearest = u * t0 - v;
    c.inv_b        = rsqrt(max(dot(nearest, nearest), 1.0e-12f));
    float a        = dot(nearest, direction.xyz) * c.inv_b;
    float b    = dot(u, direction.xyz);
    float r    = sqrt(a * a + b * b);
    c.psi_axis = atan2(b, a);
    c.squared  = spot;
    c.k        = max(spot ? r * direction.w : r, 1.0e-6f);
    c.offset   = spot ? spot_offset : 0.0f;
    c.x_in     = acos(clamp((1.0f - c.offset) / c.k, -1.0f, 1.0f));
    c.x_out    = acos(clamp(-c.offset / c.k, -1.0f, 1.0f));
    c.ramp_in  = fog_cone_ramp(c, c.x_in);
    c.half_turn = fog_cone_integral(c, 3.14159265f);
    return c;
}

/* The factor's average over the column from s0 to s1. */
float fog_cone_average(FogCone c, float s0, float s1)
{
    float psi0 = atan(s0 * c.inv_b);
    float psi1 = atan(s1 * c.inv_b);
    if (psi1 - psi0 < 1.0e-5f) {
        float factor = saturate(c.k * cos(psi0 - c.psi_axis) + c.offset);
        return c.squared ? factor * factor : factor;
    }
    return saturate((fog_cone_integral_any(c, psi1 - c.psi_axis) - fog_cone_integral_any(c, psi0 - c.psi_axis)) /
                    (psi1 - psi0));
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
 * when a column passes through a small light. A spot light's cone and a
 * one-sided light's side are averaged over each cell (FogCone).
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
    FogCone cone = (FogCone)0;
    if (oriented)
        cone = fog_cone(u, v, t0, direction, spot_offset, kind == FOG_LIGHT_SPOT);
    [unroll] for (int i = 0; i < FOG_CELLS; i++) {
        float s0 = max(bounds[i] - t0, -chord);
        float s1 = min(bounds[i + 1] - t0, chord);
        if (s1 > s0) {
            float integral = atan_difference(s0 * inv_h, s1 * inv_h) * inv_h -
                             window * (b2 * (s1 - s0) + (s1 * s1 * s1 - s0 * s0 * s0) * (1.0f / 3.0f));
            if (oriented)
                integral *= fog_cone_average(cone, s0, s1);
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
/* The cluster tile's mask base at view point `uv`. */
uint fog_tile_mask_base(float2 uv)
{
    uint2 tile = (uint2)(saturate(uv) * float2(fs_cluster_viewport_width, fs_cluster_viewport_height)) /
                 fs_cluster_tile_size;
    tile = min(tile, uint2(fs_cluster_grid_x, fs_cluster_grid_y) - 1u);
    return clustered_light_mask_base(tile.y * fs_cluster_grid_x + tile.x);
}

/* The spot lights go to `lit_spot`, along a line that moves across the
 * column from frame to frame (spot_jitter), with the mask of the tile that
 * line is in. Next to a spot light, its light changes much faster across
 * the view than a column, so the column's centre line alone made the
 * cone's base snap from column to column; scene_fog_spot.comp averages the
 * lines over frames. The other lights stay exact on every frame, so moving
 * lights leave no trail. */
void fog_point_lights(float2 uv, float3 ray, float z[FOG_CELLS + 1], inout float3 lit[FOG_CELLS],
                      inout float3 lit_spot[FOG_CELLS])
{
    uint  mask_base = fog_tile_mask_base(uv);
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
    fog_light_range(ranges.z, mask_base, FOG_LIGHT_TUBE, u, bounds, spread, lit);
    [branch] if ((ranges.y & 0xffffu) <= (ranges.y >> 16u)) {
        float2 spot_uv      = uv + spot_jitter.xy / fog.volume_size.xy;
        float3 spot_ray     = scene_fog_volume_ray(fog, spot_uv);
        float  spot_stretch = length(spot_ray);
        float  spot_bounds[FOG_CELLS + 1];
        [unroll] for (int i = 0; i <= FOG_CELLS; i++)
            spot_bounds[i] = z[i] * spot_stretch;
        fog_light_range(ranges.y, fog_tile_mask_base(spot_uv), FOG_LIGHT_SPOT, spot_ray / spot_stretch, spot_bounds,
                        spread, lit_spot);
    }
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
    float3 color   = scene_fog_ambient(fog, sky);
    bool   shadows = sun_shadow_params.x > 0.0f && fog.color.w > 0.0f;
    if (!shadows)
        color += scene_fog_sun(fog, direction);
    float  z[FOG_CELLS + 1];
    float3 lit[FOG_CELLS];
    float3 lit_spot[FOG_CELLS];
    [unroll] for (int i = 0; i <= FOG_CELLS; i++)
        z[i] = scene_fog_boundary_depth(fog, (float)(first + i));
    [unroll] for (int i = 0; i < FOG_CELLS; i++) {
        lit[i]      = 0.0f.xxx;
        lit_spot[i] = 0.0f.xxx;
    }
    [branch] if (lights_params.x > 0.0f && fs_cluster_point_count > 0u)
        fog_point_lights(uv, ray, z, lit, lit_spot);
    float stretch = length(ray);
    /* The share of each cell that the sun lights (0 without shadows: the
     * sun is then in `color`). */
    float sun_lit[FOG_CELLS];
    [unroll] for (int i = 0; i < FOG_CELLS; i++)
        sun_lit[i] = 0.0f;
    [branch] if (shadows) {
        /* Tap j is in quarter j of the column, moved within it by this
         * frame's jitter, and in quarter (3 j) mod 4 of the cell's depth.
         * The map is orthographic, so a point's place in it changes
         * linearly with its depth along its line. */
        float3 base = mul(sun_shadow, float4(fog.volume_origin.xyz, 1.0f)).xyz;
        float3 step[FOG_SHADOW_TAPS];
        float  stratum[FOG_SHADOW_TAPS];
        [unroll] for (int j = 0; j < FOG_SHADOW_TAPS; j++) {
            float2 offset = (float2(j & 1, j >> 1) - 0.5f + spot_jitter.xy) * 0.5f;
            step[j]       = mul(sun_shadow, float4(scene_fog_volume_ray(fog, uv + offset / fog.volume_size.xy), 0.0f)).xyz;
            stratum[j]    = ((float)((3 * j) & 3) + spot_jitter.z) / (float)FOG_SHADOW_TAPS;
        }
        [unroll] for (int i = 0; i < FOG_CELLS; i++) {
            float lit = 0.0f;
            [unroll] for (int j = 0; j < FOG_SHADOW_TAPS; j++) {
                float3 p = base + step[j] * scene_fog_boundary_depth(fog, (float)(first + i) + stratum[j]);
                if (all(abs(p.xy) <= 1.0f) && p.z >= 0.0f && p.z <= 1.0f) {
                    float2 map_uv = float2(p.x * 0.5f + 0.5f, 0.5f - p.y * 0.5f);
                    float  caster = g_sun_shadow.SampleLevel(g_sun_shadow_sampler, map_uv, 0.0f);
                    lit += p.z + sun_shadow_params.y >= caster ? 1.0f : 0.0f;
                } else {
                    lit += 1.0f;
                }
            }
            sun_lit[i] = lit / (float)FOG_SHADOW_TAPS;
        }
    }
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
        g_lit[cell]  = value;
        g_spot[cell] = float4(lit_spot[i] * scale, sun_lit[i]);
    }
}
