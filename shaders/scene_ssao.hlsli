/* This file computes the visibility at half resolution: the screen-space
 * ambient occlusion and the directional shadow of opaque receivers. The AO
 * uses the prepass's normals and one of two methods, chosen by
 * visibility_params.w. The hemisphere method tests points in a hemisphere
 * around the normal (main). GTAO (gtao_visibility) then goes through its
 * denoiser in the blur passes, and through its history (post.c).
 *
 * Two passes share this file. scene_ssao.frag writes the AO, when it is
 * on, and the cascade shadow. Built with AERON_SSAO_RECEIVER_LOCAL_PASS,
 * scene_ssao_receiver_local.frag then writes the shadow (G only) of the
 * pixels that the prepass flagged as receiver-local (the cockpit), from the
 * receiver-local shadow map. The first pass skips those pixels while the
 * second pass runs. The first pass also skips the AO of the pixels that the
 * prepass flagged as taking none, and gives them an AO of 1.
 *
 * Inputs:
 *   - t0 is the depth buffer (D32_FLOAT, reverse-Z: 1 at the near plane, 0
 *     at the far plane).
 *   - t1 holds the world normals (R16G16_SNORM, octahedral encoding), which
 *     the mesh shaders write in the geometry pass.
 *   - s0 is a point sampler that clamps at the edges.
 *   - b0 holds SSAOUniforms.
 *   - b1, t2 and t3 hold the directional shadow: the cascades in the first
 *     pass, and the receiver-local map in the second.
 *
 * The output is RGBA16F:
 *   - R is the AO.
 *   - G is the directional shadow's visibility, for opaque forward shading.
 *   - B depends on the probes. With probe occlusion (occupancy_dims.w), it
 *     is what a cone along the mirror direction meets in the occupancy.
 *     Otherwise, while the key light is in the probes (visibility_params.z
 *     gives 1 m), it is the key light's shadow 1 m out along the normal,
 *     used for surfaces in shadow that turn away from the light. Otherwise
 *     it is G (scene_pbr_mesh_impl.hlsli's probe light).
 *   - A is the reverse-Z depth of the source pixel, 0 for the sky.
 * R, G and B are in [0, 1].
 *
 * Everything works in view space, with the projection of
 * mat4_perspective_reverse_z_xy. view_rot rotates the world normals into
 * view space.
 *
 * The hemisphere method works like this:
 *   1. Read the depth. A depth of 0 is the sky, which gets a visibility of
 *      1.
 *   2. Read the normal, decode it and rotate it into view space.
 *   3. Rebuild the view-space position from the projection values.
 *   4. Build a tangent basis around the normal, with a rotation that
 *      changes from pixel to pixel.
 *   5. For each hemisphere offset, place a point at
 *      view_pos + radius * (TBN * offset), project it to the screen, and
 *      compare its depth with the surface's depth there. A range test stops
 *      far surfaces from adding occlusion at silhouettes.
 *   6. The visibility is 1 - average occlusion * intensity.
 */

#ifndef AERON_SSAO_RECEIVER_LOCAL_PASS
#define AERON_SSAO_RECEIVER_LOCAL_PASS 0
#endif

#include "octahedral_normal.hlsli"
#include "scene_ssao_depth.hlsli"

/* The ordinary material shader uses t5/t6. The joint half-resolution
 * visibility pass keeps depth/normal at t0/t1 and binds the same shadow
 * resources contiguously at t2/t3. */
#define AERON_DIRECTIONAL_SHADOW_ONLY
#define AERON_SHADOW_COMPARISON_TEXTURE_REGISTER t2
#define AERON_SHADOW_COMPARISON_SAMPLER_REGISTER s2
#define AERON_SHADOW_DEPTH_TEXTURE_REGISTER t3
#define AERON_SHADOW_DEPTH_SAMPLER_REGISTER s3
#include "scene_pbr_lighting.hlsli"

cbuffer SSAOUniforms : register(b0, space3)
{
    /* These are the projection values that mat4_perspective_reverse_z_xy
     * puts in the projection matrix: tan_h_half is 1 / m[0], and so on. */
    float tan_h_half;
    float tan_v_half;
    float near_z;
    /* This is m[6], which shifts NDC y to line up with the reticle. */
    float proj_y_offset;
    /* radius_view and bias_view are in view-space units. */
    float radius_view;
    float bias_view;
    float intensity;
    /* This is 1 in low quality (8 taps) and 0 in high quality (16 taps). */
    float low_quality;
    /* This is m[2], which shifts NDC x for an off-centre view. */
    float proj_x_offset;
    /* These clamp the radius on screen (AeronScenePostDesc.ssao_*), as
     * fractions of the NDC half-width. 0 turns them off. See main. */
    float min_screen_frac;
    float max_screen_frac;
    /* This varies the kernel radius from pixel to pixel, from 0 (off) to 1.
     * It turns the separate taps into noise that the blur can smooth, so
     * that a large kernel doesn't show each tap's occlusion separately. */
    float sample_jitter;
    /* This rotates the world normals into view space. Each row is padded to
     * 4 floats for the cbuffer's 16-byte alignment, and the host packs it
     * as float[3][4] to match. */
    float4 view_rot[3];
    /* x is 1 when the AO is on, otherwise R is 1. y is 1 when this pass
     * skips the receiver-local pixels, whose shadow the second pass writes.
     * z is 1 m in scene units while the key light is in the probes (B),
     * otherwise 0. w is 1 for GTAO and 0 for the hemisphere method. */
    float4 visibility_params;
    /* Probe occlusion (probe_occlusion.c) uses these. The rows map world
     * space to occupancy cells. occupancy_dims holds the number of cells
     * along x, y and z, and w is 1 while probe occlusion applies (B). */
    float4 occupancy_rows[3];
    float4 occupancy_dims;
    /* These are up to four boxes around the occluders, in occupancy cells,
     * as (lo, hi) pairs. lo.w is 1 when a box is used. The cone only runs
     * through these boxes. */
    float4 occupancy_boxes[8];
    /* y holds GTAO's noise frame (0 to 63) and z its slice count (post.c).
     * x and w are unused. */
    float4 gtao_params;
};

Texture2D    g_depth   : register(t0, space2);
/* Geometric world normal G-buffer (R16G16_SNORM, octahedral). Written by
 * the prepass from world-position derivatives — the true face normal. */
Texture2D    g_normal  : register(t1, space2);
SamplerState g_depth_sampler  : register(s0, space2);
SamplerState g_normal_sampler : register(s1, space2);

struct VSOut
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

/* Hemisphere sample offsets in tangent space (z = up-along-normal).
 * 16 points distributed on a Vogel disk (golden-angle increment) +
 * cosine-weighted hemisphere lift + quadratic radius bias. No axis
 * alignment by construction — the golden angle is irrational w.r.t.
 * π so no sample lands exactly on a cardinal direction. Avoids the
 * anisotropy that a hand-coded or Hammersley-base-2 kernel can have
 * (where π/2-multiples in the second sequence put many samples on
 * the x-axis).
 *
 * LOW has its own 8-point construction over the same full radial interval.
 * Taking the first half of the high kernel would retain only its short-radius
 * samples, changing AO scale and average darkness instead of only variance. */
#define KERNEL_COUNT 16
static const float3 KERNEL_HIGH[KERNEL_COUNT] = {
    float3( 0.0064f,  0.0165f, 0.0984f),
    float3(-0.0285f, -0.0141f, 0.0990f),
    float3( 0.0440f, -0.0128f, 0.1065f),
    float3(-0.0330f,  0.0544f, 0.1202f),
    float3(-0.0170f, -0.0853f, 0.1390f),
    float3( 0.0944f,  0.0696f, 0.1620f),
    float3(-0.1546f,  0.0168f, 0.1880f),
    float3( 0.1336f, -0.1524f, 0.2158f),
    float3( 0.0054f,  0.2595f, 0.2438f),
    float3(-0.2253f, -0.2366f, 0.2703f),
    float3( 0.4041f,  0.0271f, 0.2932f),
    float3(-0.3868f,  0.3091f, 0.3097f),
    float3( 0.0920f, -0.5904f, 0.3162f),
    float3( 0.3947f,  0.5937f, 0.3068f),
    float3(-0.8170f, -0.2017f, 0.2707f),
    float3( 0.8642f, -0.4715f, 0.1768f),
};

/* Independent N=8 Vogel/cosine hemisphere using the same quadratic
 * 0.1..1.0 radius progression as KERNEL_HIGH. */
#define KERNEL_LOW_COUNT 8
static const float3 KERNEL_LOW[KERNEL_LOW_COUNT] = {
    float3( 0.0091f,  0.0233f, 0.0968f),
    float3(-0.0460f, -0.0227f, 0.1067f),
    float3( 0.0931f, -0.0271f, 0.1438f),
    float3(-0.0911f,  0.1500f, 0.1990f),
    float3(-0.0574f, -0.2898f, 0.2605f),
    float3( 0.3737f,  0.2744f, 0.3126f),
    float3(-0.6821f,  0.0741f, 0.3296f),
    float3( 0.6392f, -0.7273f, 0.2500f),
};

/* The view-space point at view depth `eye_z` seen through `uv`. */
float3 view_pos_at(float2 uv, float eye_z)
{
    float ndc_x = uv.x * 2.0f - 1.0f;
    float ndc_y = 1.0f - uv.y * 2.0f;
    float eye_x = (ndc_x - proj_x_offset) * tan_h_half * eye_z;
    float eye_y = -(ndc_y - proj_y_offset) * tan_v_half * eye_z;
    return float3(eye_x, eye_y, eye_z);
}

float3 view_pos_from(float2 uv, float depth)
{
    return view_pos_at(uv, near_z / depth);
}

bool project_view(float3 eye, out float2 out_uv)
{
    if (eye.z <= 0.0f) { out_uv = float2(0, 0); return false; }
    float ndc_x = eye.x / (tan_h_half * eye.z) + proj_x_offset;
    float ndc_y = -eye.y / (tan_v_half * eye.z) + proj_y_offset;
    out_uv = float2(ndc_x * 0.5f + 0.5f, 0.5f - ndc_y * 0.5f);
    return true;
}

float evaluate_kernel_sample(float3 view_pos, float3 tangent, float3 bitangent,
                             float3 view_normal, float3 kernel_sample,
                             float radius, float bias)
{
    float3 offset = kernel_sample * radius;
    float3 sample_view = view_pos
                       + tangent * offset.x
                       + bitangent * offset.y
                       + view_normal * offset.z;

    float2 sample_uv;
    if (!project_view(sample_view, sample_uv))
        return 0.0f;
    if (any(sample_uv < 0.0f) || any(sample_uv > 1.0f))
        return 0.0f;

    float actual = g_depth.SampleLevel(g_depth_sampler, sample_uv, 0.0f).r;
    if (actual <= 0.0f)
        return 0.0f;

    float3 actual_view = view_pos_from(sample_uv, actual);
    float occluded = actual_view.z < sample_view.z - bias ? 1.0f : 0.0f;
    /* Smoothstep range check (LearnOpenGL convention): full weight within
     * radius, smoothly attenuating beyond to avoid silhouette cutoffs. */
    float range = smoothstep(
        0.0f, 1.0f,
        radius / max(abs(actual_view.z - view_pos.z), 1e-6f));
    return occluded * range;
}

#if !AERON_SSAO_RECEIVER_LOCAL_PASS
/* GTAO's depth levels hold the view-space depth at 1/2, 1/4, 1/8 and 1/16
 * of the depth buffer's size (scene_ssao_depth_mips.comp). Texel c of mip k
 * covers the depth pixels from c * 2^(k+1). */
Texture2D<float> g_depth_mips : register(t5, space2);
SamplerState g_depth_mips_sampler : register(s5, space2);

/* This is GTAO (Jimenez et al. 2016, "Practical Real-Time Strategies for
 * Accurate Indirect Occlusion"), ported from Intel's XeGTAO
 * (XeGTAO_MainPass, MIT licence) with its default settings. Each slice is
 * a plane through the eye, the receiver and a screen direction. On each
 * side of the receiver, the highest point in the slice sets a horizon. The
 * cosine-weighted visibility between the two horizons is then integrated
 * exactly.
 *
 * This port differs from XeGTAO in a few ways:
 *   - It runs at half resolution, on one receiver per 2x2 block (main).
 *   - It uses our radius (radius_view, clamped on screen), without
 *     XeGTAO's 1.457 multiplier.
 *   - The mesh shaders apply the AO power (ssao.power) after the denoiser
 *     and the history, instead of XeGTAO's 2.2 before them. The average AO
 *     then doesn't depend on the number of slices.
 *   - The result stays in a float target instead of being packed in 8
 *     bits.
 *
 * View space here is x right, y down and z forward, and the screen's y
 * also points down. So the screen direction (cos, sin) is the view
 * direction (cos, sin, 0). */
static const float kGtaoPi = 3.14159265f;
/* Steps start this many full-resolution pixels away, past the receiver's
 * own pixel (XeGTAO's pixelTooCloseThreshold). */
static const float kGtaoMinPixels = 1.3f;
/* A step n pixels away reads depth level round(log2(n) - kGtaoLevelOffset)
 * (XeGTAO's DepthMIPSamplingOffset). Level 0 is the depth buffer. */
static const float kGtaoLevelOffset = 3.3f;
/* XeGTAO divides the AO by this before it packs it in 8 bits, so a
 * pixel's AO can reach this value before the denoiser averages it. */
static const float kGtaoTermScale = 1.5f;

/* Approximates acos to about 1e-4 radians (XeGTAO_FastACos). */
float gtao_acos(float x)
{
    float a = abs(x);
    float r = (-0.156583f * a + kGtaoPi * 0.5f) * sqrt(1.0f - a);
    return x >= 0.0f ? r : kGtaoPi - r;
}

/* Returns the slice angle and step offset of AO pixel `pixel` (XeGTAO's
 * SpatioTemporalNoise). The pixel's index on a Hilbert curve over 64x64
 * pixels feeds the R2 sequence, so nearby pixels get well-spread values.
 * `frame` moves the sequence on every frame. It runs from 0 to 63, and
 * stays 0 without a temporal filter. */
float2 gtao_noise(uint2 pixel, uint frame)
{
    uint x = pixel.x & 63u;
    uint y = pixel.y & 63u;
    uint index = 0u;
    [unroll] for (uint level = 32u; level > 0u; level /= 2u) {
        uint region_x = (x & level) > 0u ? 1u : 0u;
        uint region_y = (y & level) > 0u ? 1u : 0u;
        index += level * level * ((3u * region_x) ^ region_y);
        if (region_y == 0u) {
            if (region_x == 1u) {
                x = 63u - x;
                y = 63u - y;
            }
            uint t = x;
            x = y;
            y = t;
        }
    }
    index += 288u * frame;
    return frac(0.5f + (float)index * float2(0.75487766624669276005f, 0.5698402909980532659114f));
}

/* Returns the view-space depth at `pixel` in depth level `level`, or
 * kSsaoSkyDepth for the sky. Level 0 reads the depth buffer, and the
 * others read the depth mips. */
float gtao_depth(int2 pixel, float level)
{
    if (level == 0.0f) {
        float depth = g_depth.Load(int3(pixel, 0)).r;
        return depth > 0.0f ? near_z / depth : kSsaoSkyDepth;
    }
    uint mip = (uint)level;
    return g_depth_mips.Load(int3(pixel >> mip, (int)mip - 1));
}

/* Returns the highest horizon cosine on one side of a slice, after the
 * step that reads view depth `z` at `pixel`. `ray` turns a pixel into the
 * view direction (x / z, y / z) of its centre. `low` is the horizon of the
 * side's tangent plane. A step beyond the radius falls back to it. So does
 * the sky, because kSsaoSkyDepth is far beyond any radius. */
float gtao_horizon(float2 pixel, float z, float4 ray, float3 center, float3 view_vec, float falloff_mul,
                   float falloff_add, float low, float horizon)
{
    float3 delta = float3((pixel * ray.xy + ray.zw) * z, z) - center;
    float dist_squared = dot(delta, delta);
    float inv_dist = rsqrt(dist_squared);
    float weight = saturate(dist_squared * inv_dist * falloff_mul + falloff_add);
    return max(horizon, lerp(low, dot(delta, view_vec) * inv_dist, weight));
}

/* The step arrays have room for this many steps on each side of a slice. */
#define GTAO_MAX_STEPS 3

/* Computes gtao_visibility with `slice_count` slices of `step_count` steps
 * per side. Callers pass `step_count` as a constant so that the step loops
 * unroll. Each slice then reads all its depths before it uses them, so the
 * reads run in parallel. */
float gtao_visibility_steps(uint2 source_pixel, uint2 depth_size, float3 view_pos, float3 view_normal, float radius,
                            float2 noise, uint slice_count, uint step_count)
{
    /* Pull the receiver toward the eye to avoid depth precision errors.
     * XeGTAO uses this value for a 32-bit depth. */
    float3 center = view_pos * 0.99999f;
    float3 view_vec = normalize(-center);
    /* Convert the radius to full-resolution pixels at the receiver's depth.
     * Pixels are square, so the horizontal scale works for both axes. */
    float screen_radius = radius * (float)depth_size.x * 0.5f / (tan_h_half * center.z);
    float min_step = kGtaoMinPixels / screen_radius;
    /* A step at s * screen_radius pixels reads depth level
     * round(log2(s) + level_offset). */
    float level_offset = log2(screen_radius) - kGtaoLevelOffset;
    float falloff_mul = -1.0f / (radius * kSsaoFalloffRange);
    float falloff_add = (1.0f - kSsaoFalloffRange) / kSsaoFalloffRange + 1.0f;
    float2 last_pixel = float2(depth_size) - 1.0f;
    float2 source = float2(source_pixel);
    /* The view direction (x / z, y / z) of pixel p's centre is
     * p * ray.xy + ray.zw, as in view_pos_at. */
    float2 size = float2(depth_size);
    float4 ray = float4(2.0f * tan_h_half / size.x, 2.0f * tan_v_half / size.y,
                        (1.0f / size.x - 1.0f - proj_x_offset) * tan_h_half,
                        (1.0f / size.y - 1.0f + proj_y_offset) * tan_v_half);

    /* Slice k points at angle (k + noise.x) * pi / slice_count on screen.
     * Each slice turns the previous direction by pi / slice_count, which
     * saves a sin and a cos per slice. */
    float phi = noise.x * kGtaoPi / (float)slice_count;
    float2 omega = float2(cos(phi), sin(phi));
    float2 turn = float2(cos(kGtaoPi / (float)slice_count), sin(kGtaoPi / (float)slice_count));

    /* Fade the AO out when the radius is under 10 pixels. */
    float visibility = saturate((10.0f - screen_radius) / 100.0f) * 0.5f;
    [loop] for (uint slice = 0u; slice < slice_count; slice++) {
        float2 pixels0[GTAO_MAX_STEPS];
        float2 pixels1[GTAO_MAX_STEPS];
        float z0[GTAO_MAX_STEPS];
        float z1[GTAO_MAX_STEPS];
        [unroll] for (uint step = 0u; step < step_count; step++) {
            /* The R1 sequence spreads out the steps of the slices. Squaring
             * puts more steps near the receiver. */
            float step_noise = frac(noise.y + (float)(slice + step * step_count) * 0.6180339887498948482f);
            float s = ((float)step + step_noise) / (float)step_count;
            s = s * s + min_step;
            float level = clamp(round(log2(s) + level_offset), 0.0f, 4.0f);
            float2 offset = omega * (s * screen_radius);
            /* A step outside the screen reads the edge pixel, as XeGTAO's
             * clamped sampler does. */
            pixels0[step] = clamp(source + round(offset), 0.0f, last_pixel);
            pixels1[step] = clamp(source - round(offset), 0.0f, last_pixel);
            z0[step] = gtao_depth(int2(pixels0[step]), level);
            z1[step] = gtao_depth(int2(pixels1[step]), level);
        }

        float3 direction = float3(omega, 0.0f);
        float3 ortho = direction - dot(direction, view_vec) * view_vec;
        float3 axis = normalize(cross(ortho, view_vec));
        /* Project the normal on the slice. n is its angle from the view
         * vector, positive toward `direction`. */
        float3 projected = view_normal - axis * dot(view_normal, axis);
        float projected_length = length(projected);
        float cos_n = saturate(dot(projected, view_vec) / projected_length);
        float sign_n = sign(dot(ortho, projected));
        float n = sign_n * gtao_acos(cos_n);
        float sin_n = sign_n * sqrt(1.0f - cos_n * cos_n);
        /* These are the tangent plane's horizons, cos(n + pi / 2) and
         * cos(n - pi / 2). */
        float low0 = -sin_n;
        float low1 = sin_n;
        float horizon0 = low0;
        float horizon1 = low1;
        [unroll] for (uint step = 0u; step < step_count; step++) {
            horizon0 = gtao_horizon(pixels0[step], z0[step], ray, center, view_vec, falloff_mul, falloff_add, low0,
                                    horizon0);
            horizon1 = gtao_horizon(pixels1[step], z1[step], ray, center, view_vec, falloff_mul, falloff_add, low1,
                                    horizon1);
        }
        /* XeGTAO adds this fudge to avoid a slight darkening on steep slopes. */
        projected_length = lerp(projected_length, 1.0f, 0.05f);
        float h0 = -gtao_acos(horizon1);
        float h1 = gtao_acos(horizon0);
        float arc0 = (cos_n + 2.0f * h0 * sin_n - cos(2.0f * h0 - n)) * 0.25f;
        float arc1 = (cos_n + 2.0f * h1 * sin_n - cos(2.0f * h1 - n)) * 0.25f;
        visibility += projected_length * (arc0 + arc1);
        omega = float2(omega.x * turn.x - omega.y * turn.y, omega.x * turn.y + omega.y * turn.x);
    }
    visibility /= (float)slice_count;
    return clamp(visibility, 0.03f, kGtaoTermScale);
}

/* Returns the AO of the receiver at `view_pos`, before the denoiser and the
 * power, from 0.03 to kGtaoTermScale. It takes `slice_count` slices
 * (post.c) with 3 steps per side, or 2 steps in low quality. */
float gtao_visibility(uint2 source_pixel, uint2 depth_size, float3 view_pos, float3 view_normal, float radius,
                      float2 noise, uint slice_count, bool low)
{
    if (low)
        return gtao_visibility_steps(source_pixel, depth_size, view_pos, view_normal, radius, noise, slice_count,
                                     2u);
    return gtao_visibility_steps(source_pixel, depth_size, view_pos, view_normal, radius, noise, slice_count, 3u);
}
#endif

float3 world_pos_from_view(float3 view_pos)
{
    float3 world_offset;
    world_offset.x = dot(float3(view_rot[0].x, view_rot[1].x, view_rot[2].x), view_pos);
    world_offset.y = dot(float3(view_rot[0].y, view_rot[1].y, view_rot[2].y), view_pos);
    world_offset.z = dot(float3(view_rot[0].z, view_rot[1].z, view_rot[2].z), view_pos);
    return shadow_camera_pos.xyz + world_offset;
}

/* The world-space step from the receiver to where the ray through
 * `next_uv` meets the receiver's plane. Unlike ddx and ddy, it doesn't
 * jump across a ship's outline to the surface behind. Where the plane is
 * seen edge-on, the step is limited to the view distance. */
float3 receiver_plane_step(float3 view_pos, float3 view_normal, float2 next_uv)
{
    float3 ray = view_pos_at(next_uv, 1.0f);
    float facing = dot(view_normal, ray);
    facing = facing < 0.0f ? min(facing, -1.0e-6f) : max(facing, 1.0e-6f);
    float distance = clamp(dot(view_normal, view_pos) / facing, 0.5f * view_pos.z, 2.0f * view_pos.z);
    float3 step = ray * distance - view_pos;
    return float3(dot(float3(view_rot[0].x, view_rot[1].x, view_rot[2].x), step),
                  dot(float3(view_rot[0].y, view_rot[1].y, view_rot[2].y), step),
                  dot(float3(view_rot[0].z, view_rot[1].z, view_rot[2].z), step));
}

/* Reconstruct the opaque surface represented by the prepass. Shadow
 * visibility is evaluated once per half-resolution pixel, then shares
 * AO's bilateral passes. Use the geometric G-buffer normal for bias;
 * direct-light orientation is applied later by the material shader. */
float receiver_shadow(float3 world_pos, float3 world_pos_dx, float3 world_pos_dy,
                      float3 world_normal, uint2 source_pixel)
{
    uint  cascade;
    float cascade_blend;
    float shadow_coverage;
    return directional_shadow_visibility(
        world_pos, world_normal, 1.0f, world_pos_dx, world_pos_dy,
        float2(source_pixel) + 0.5f, false, cascade, cascade_blend, shadow_coverage);
}

/* The key light's shadow 1 m out along the normal, for a surface in its
 * shadow turning away from it: what covers the space in front of the
 * surface, not its own curve. One comparison; the blur softens it. */
float key_shadow(float3 world_pos, float3 world_normal, float shadow, uint2 source_pixel)
{
    if (visibility_params.z <= 0.0f || shadow >= 1.0f || dot(world_normal, shadow_light_dir.xyz) >= 0.7f)
        return shadow;
    uint  cascade;
    float cascade_blend;
    float shadow_coverage;
    return directional_shadow_visibility(world_pos + world_normal * visibility_params.z, shadow_light_dir.xyz,
                                         1.0f, float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f),
                                         float2(source_pixel) + 0.5f, true, cascade, cascade_blend,
                                         shadow_coverage);
}

#if !AERON_SSAO_RECEIVER_LOCAL_PASS
Texture3D<float> g_occupancy : register(t4, space2);
SamplerState g_occupancy_sampler : register(s4, space2);

/* What a cone of 8 degrees along the mirror direction meets in the probe
 * occlusion's occupancy (cells of 0.25 m): 16 steps from 0.45 m to 40 m,
 * growing with the distance and the cone's width, each reading the mip as
 * wide as the cone. 1: nothing in the way. */
float occlusion_cone(float3 world_pos, float3 world_normal)
{
    float3 R  = reflect(normalize(world_pos - shadow_camera_pos.xyz), world_normal);
    float4 wp = float4(world_pos, 1.0f);
    float3 p0 = float3(dot(occupancy_rows[0], wp), dot(occupancy_rows[1], wp), dot(occupancy_rows[2], wp));
    float3 d  = normalize(float3(dot(occupancy_rows[0].xyz, R), dot(occupancy_rows[1].xyz, R),
                                 dot(occupancy_rows[2].xyz, R)));
    float3 n  = normalize(float3(dot(occupancy_rows[0].xyz, world_normal), dot(occupancy_rows[1].xyz, world_normal),
                                 dot(occupancy_rows[2].xyz, world_normal)));
    p0 += n * 0.2f; /* 5 cm off the surface */
    /* Only across the occluders' boxes the ray passes. */
    float3 inv   = 1.0f / select(abs(d) > 1.0e-6f, d, select(d >= 0.0f, 1.0e-6f, -1.0e-6f));
    float  enter = 1.0e30f;
    float  leave = -1.0e30f;
    [unroll] for (uint b = 0u; b < 4u; ++b) {
        if (occupancy_boxes[2u * b].w == 0.0f) continue;
        float3 ta = (occupancy_boxes[2u * b].xyz - p0) * inv;
        float3 tb = (occupancy_boxes[2u * b + 1u].xyz - p0) * inv;
        float  e  = max(max(min(ta.x, tb.x), min(ta.y, tb.y)), min(ta.z, tb.z));
        float  l  = min(min(max(ta.x, tb.x), max(ta.y, tb.y)), max(ta.z, tb.z));
        if (l >= max(e, 1.8f) && e <= 160.0f) {
            enter = min(enter, e);
            leave = max(leave, l);
        }
    }
    if (leave < 0.0f) return 1.0f;
    const float tan_half = 0.1405f;
    const float growth   = pow(160.0f / 1.8f, 1.0f / 15.0f);
    float       t        = max(enter, 1.8f);
    float       alpha    = 0.0f;
    [loop] for (uint k = 0u; k < 16u; ++k) {
        float  width = max(2.0f * t * tan_half, 1.0f);
        float3 p     = p0 + d * t;
        if (t > leave || any(p < 0.0f) || any(p > occupancy_dims.xyz)) break;
        float occupied = g_occupancy.SampleLevel(g_occupancy_sampler, p / occupancy_dims.xyz, min(log2(width), 4.0f));
        alpha += (1.0f - alpha) * occupied;
        if (alpha > 0.99f) break;
        t = max(t + 0.75f * width, t * growth);
    }
    return 1.0f - alpha;
}
#endif

float4 main(VSOut i) : SV_Target0
{
    /* A half-resolution pixel centre lies between full-resolution G-buffer
     * pixel centres. Select one concrete pixel from its 2x2 footprint and
     * reconstruct through that pixel's centre; combining a nearest depth
     * with the half-resolution UV creates a receiver that is not on the
     * sampled surface and can alias against the shadow-map texel lattice. */
    uint depth_w, depth_h;
    g_depth.GetDimensions(depth_w, depth_h);
    uint2 depth_size = uint2(depth_w, depth_h);
    uint2 visibility_size = (depth_size + 1u) / 2u;
    uint2 visibility_pixel = min(uint2(i.uv * float2(visibility_size)), visibility_size - 1u);
    uint2 source_pixel = min(visibility_pixel * 2u + 1u, depth_size - 1u);
    float2 receiver_uv = (float2(source_pixel) + 0.5f) / float2(depth_size);

    float depth = g_depth.SampleLevel(g_depth_sampler, receiver_uv, 0.0f).r;
    /* A holds the depth of the source pixel, so the material shaders only
     * take the visibility of their own surface (read_screen_visibility). */
    if (depth <= 0.0f) return float4(1.0f, 1.0f, 1.0f, 0.0f); /* sky never occludes */

    float3 view_pos = view_pos_from(receiver_uv, depth);

    /* Geometric world normal from the G-buffer (written by the prepass at
     * full res — the true face normal, free of the Gouraud tilt and of the
     * grid that per-pixel half-res reconstruction here produced). Decode
     * the octahedral encoding, then rotate world→view for the hemisphere.
     * The R16G16_SNORM samples in [-1, 1], the octahedral output range. */
    float2 enc = g_normal.SampleLevel(g_normal_sampler, receiver_uv, 0.0f).rg;
    float3 world_normal = oct_decode(enc);
    const uint normal_flags = oct_flags(enc);
    bool receiver_local = (normal_flags & OCT_FLAG_RECEIVER_LOCAL) != 0u;
    float3 world_pos = world_pos_from_view(view_pos);
    /* The steps to the next visibility pixel, 2 full-resolution pixels
     * away, on the receiver's plane. They size the shadow filter to the
     * shadow texels the pixel covers, and give the receiver plane's depth
     * slope. ddx and ddy would cross a ship's outline to the surface
     * behind, which gives the largest filter there, and they are undefined
     * where another pixel of the 2x2 quad shows the sky and has returned. */
    float3 receiver_normal = float3(dot(view_rot[0].xyz, world_normal), dot(view_rot[1].xyz, world_normal),
                                    dot(view_rot[2].xyz, world_normal));
    float3 world_pos_dx =
        receiver_plane_step(view_pos, receiver_normal, receiver_uv + float2(2.0f / depth_size.x, 0.0f));
    float3 world_pos_dy =
        receiver_plane_step(view_pos, receiver_normal, receiver_uv + float2(0.0f, 2.0f / depth_size.y));
#if AERON_SSAO_RECEIVER_LOCAL_PASS
    if (!receiver_local) discard;
    return float4(0.0f, receiver_shadow(world_pos, world_pos_dx, world_pos_dy, world_normal, source_pixel), 0.0f,
                  0.0f);
#else
    float shadow = 1.0f;
    if (!receiver_local || visibility_params.y == 0.0f) {
        shadow = receiver_shadow(world_pos, world_pos_dx, world_pos_dy, world_normal, source_pixel);
    }
    float key = occupancy_dims.w != 0.0f ? occlusion_cone(world_pos, world_normal)
                                         : key_shadow(world_pos, world_normal, shadow, source_pixel);
    /* A surface with baked sky occlusion doesn't read the AO
     * (OCT_FLAG_NO_AO), so the pass doesn't compute it. */
    if (visibility_params.x == 0.0f || (normal_flags & OCT_FLAG_NO_AO) != 0u)
        return float4(1.0f, shadow, key, depth);
    float3 view_normal;
    view_normal.x = dot(view_rot[0].xyz, world_normal);
    view_normal.y = dot(view_rot[1].xyz, world_normal);
    view_normal.z = dot(view_rot[2].xyz, world_normal);
    view_normal = normalize(view_normal);

    bool low = low_quality != 0.0f;
    float rotation_noise;
    float radius_noise;
    if (low) {
        /* Match the noise to the low-quality blur's 5x5 texels. Both linear
         * maps are invertible modulo 5, so every 5x5 block holds each of
         * the 25 rotation and radius values exactly once. The blur then
         * cancels the pattern on continuous surfaces. With white noise, the
         * uneven values would leave broad clumps fixed on the screen. */
        uint2 tile = (uint2)i.position.xy % 5u;
        uint rotation_index =
            ((tile.x + 2u * tile.y) % 5u)
            + 5u * ((2u * tile.x + tile.y) % 5u);
        uint radius_index =
            ((2u * tile.x + tile.y) % 5u)
            + 5u * ((tile.x + tile.y) % 5u);
        rotation_noise = ((float)rotation_index + 0.5f) * (1.0f / 25.0f);
        radius_noise = ((float)radius_index + 0.5f) * (1.0f / 25.0f);
    } else {
        /* Keep this noise exactly as it is: it was tuned and approved. High
         * quality's wider blur removes this high-frequency interleaved
         * gradient noise. */
        rotation_noise = frac(52.9829189f *
                              frac(dot(i.position.xy,
                                       float2(0.06711056f, 0.00583715f))));
        uint jh = (uint)i.position.x * 3266489917u
                + (uint)i.position.y * 668265263u;
        jh ^= jh >> 15; jh *= 0x2c1b3c6du;
        jh ^= jh >> 12; jh *= 0x297a2d39u;
        jh ^= jh >> 15;
        radius_noise = (float)jh * (1.0f / 4294967296.0f);
    }
    float ang = rotation_noise * 6.2831853f;
    float3 random_vec = float3(cos(ang), sin(ang), 0.0f);
    float3 T = normalize(random_vec - view_normal *
                                       dot(random_vec, view_normal));
    float3 B = cross(view_normal, T);

    int taps = low ? KERNEL_LOW_COUNT : KERNEL_COUNT;

    /* Clamp the radius on screen.
     *
     * The kernel radius is in view units, so its size on screen is
     * radius_view / (tan_h_half * view_z), and it shrinks with distance.
     * Below about 1 texel, every tap lands in the same depth texel, and the
     * kernel's rotation aliases against the texel grid as a fixed pattern
     * (the grid on distant hulls). Above a few texels, the AO is well
     * sampled. Far above that, the taps separate into visible offset copies
     * of the occlusion on near surfaces.
     *
     * So the radius is clamped to keep its size on screen in a good range:
     *   - min_screen_frac raises the radius on distant surfaces. This
     *     removes the grid. 0 turns it off.
     *   - max_screen_frac caps the radius on near surfaces to keep the taps
     *     dense. 0 turns it off.
     * Both are fractions of the NDC half-width, so the size in texels is
     * about frac * ao_w. The bias and the range scale with the clamped
     * radius, so their tuned ratio holds. */
    float r_eff = ssao_effective_radius(radius_view, min_screen_frac, max_screen_frac, tan_h_half, view_pos.z);

    /* GTAO uses its own noise and no radius jitter. The denoiser in the
     * blur passes smooths its output (scene_ssao_gtao_denoise.hlsli). */
    if (visibility_params.w != 0.0f) {
        float visibility = gtao_visibility(source_pixel, depth_size, view_pos, view_normal, r_eff,
                                           gtao_noise(visibility_pixel, (uint)gtao_params.y), (uint)gtao_params.z,
                                           low);
        float gtao = max(1.0f - (1.0f - visibility) * intensity, 0.0f);
        return float4(gtao, saturate(shadow), saturate(key), depth);
    }

    /* Per-pixel radius jitter spreads each discrete tap into a radial band,
     * avoiding visibly separate offset occlusion copies on near surfaces.
     * LOW uses the matched radius stratum above; HIGH retains its approved
     * integer-mixed white-noise distribution. */
    r_eff *= 1.0f + sample_jitter * (radius_noise - 0.5f); /* [1-j/2, 1+j/2] */

    float bias_eff = bias_view * (r_eff / radius_view);

    float occlusion = 0.0f;
    if (low) {
        [loop] for (int k = 0; k < KERNEL_LOW_COUNT; k++) {
            occlusion += evaluate_kernel_sample(
                view_pos, T, B, view_normal, KERNEL_LOW[k], r_eff, bias_eff);
        }
    } else {
        [loop] for (int k = 0; k < KERNEL_COUNT; k++) {
            occlusion += evaluate_kernel_sample(
                view_pos, T, B, view_normal, KERNEL_HIGH[k], r_eff, bias_eff);
        }
    }

    float ao = 1.0f - (occlusion / (float)taps) * intensity;
    return float4(saturate(float3(ao, shadow, key)), depth);
#endif
}
