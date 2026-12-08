/* GTAO's history averages the AO of each visibility texel over the last
 * frames. GTAO turns its directions on every frame (scene_ssao.hlsli), so
 * the average covers many more directions than one frame. This does the
 * job that TAA does for XeGTAO. The history runs at the end of the
 * horizontal blur pass, after GTAO's denoiser
 * (scene_ssao_blur_history.frag and scene_ssao_blur_lq_history.frag).
 *
 * The motion vectors give where the texel's surface was in the previous
 * frame. When the prepass didn't write them this frame, the previous
 * camera gives it instead. The four history texels around that point count
 * if their depth matches the surface's depth now, or the depth that the
 * previous camera saw. The first test handles a moving object, and the
 * second a moving camera. When no texel matches, the history starts again
 * from this frame's AO.
 *
 * The AO also changes at a texel where nothing moved when something moves
 * within the AO radius. To follow such changes without following GTAO's
 * noise, the history keeps two averages:
 *   - The short average holds short_frames frames. It can't move further
 *     from this frame's AO than kShortRange times the standard deviation
 *     of this frame's noise.
 *   - The long average holds max_frames frames, and the pass outputs it.
 *     It can't move further from the short average than kLongRange times
 *     the standard deviation of the short average's noise.
 * The short average has less noise than one frame, so the long average can
 * stay close to it without picking up its noise. TAA limits its history to
 * the range of the neighbouring texels instead, but that fails here: the
 * denoiser gives neighbouring texels the same noise, so the range moved
 * with the noise, and the history did too.
 *
 * GTAO's denoiser (scene_ssao_gtao_denoise.hlsli) also returns the
 * variance of this frame's noise. The history averages it over the long
 * average's frames, so that the limits don't change from frame to frame.
 *
 * t2 holds the history: R the long average, G its frame count, B the short
 * average and A the depth. t3 holds the full-resolution motion vectors (UV
 * now minus UV before), and t4 the history's noise variance. The including
 * shader declares g_visibility, g_depth and near_z. The pass writes the
 * visibility with the averaged AO, the next history and its noise
 * variance. */

#ifndef SCENE_SSAO_HISTORY_HLSLI
#define SCENE_SSAO_HISTORY_HLSLI

cbuffer SsaoHistoryUniforms : register(b1, space3)
{
    /* Maps this frame's NDC and reverse-Z depth to the previous frame's
     * clip space, for a surface that didn't move. */
    row_major float4x4 reprojection;
    /* This is 1 when the history holds this view's previous frame. */
    float history_valid;
    /* This is 1 when the prepass wrote the motion vectors this frame. */
    float use_motion;
    /* The long average holds at most this many frames. */
    float max_frames;
    /* The short average holds at most this many frames. */
    float short_frames;
    /* xy holds the temporal upscaler's jitter in UV for this frame, and zw
     * for the previous frame. The jitter moves each point this much right
     * and down on screen. The motion vectors and the reprojection don't
     * include it. */
    float4 jitter;
};

Texture2D<float4> g_history       : register(t2, space2);
Texture2D<float2> g_motion        : register(t3, space2);
Texture2D<float>  g_history_noise : register(t4, space2);
SamplerState g_history_sampler       : register(s2, space2);
SamplerState g_motion_sampler        : register(s3, space2);
SamplerState g_history_noise_sampler : register(s4, space2);

struct SsaoHistoryOut
{
    float4 visibility : SV_Target0;
    float4 history    : SV_Target1;
    float  noise      : SV_Target2;
};

/* A history texel matches when its depth is within this fraction of the
 * view distance. */
static const float kHistoryDepthTolerance = 0.05f;

/* These set the limits of the short and the long average (see the top of
 * the file). */
static const float kShortRange = 3.0f;
static const float kLongRange = 3.0f;

/* Updates the history of visibility texel `texel`. `current` is its
 * visibility this frame (R the denoised AO, A the reverse-Z depth of its
 * source pixel), and `variance_now` the variance of its AO's noise. */
SsaoHistoryOut ssao_history(int2 texel, float4 current, float variance_now)
{
    uint width, height;
    g_visibility.GetDimensions(width, height);
    int2 size = int2(width, height);
    uint depth_w, depth_h;
    g_depth.GetDimensions(depth_w, depth_h);
    uint2 depth_pixels = uint2(depth_w, depth_h);
    float2 depth_size = float2(depth_pixels);
    /* Visibility texel j reads its depth at pixel 2j + 1 (scene_ssao.hlsli). */
    uint2 source = min(uint2(texel) * 2u + 1u, depth_pixels - 1u);

    SsaoHistoryOut o;
    o.visibility = current;
    o.history = float4(current.r, 1.0f, current.r, current.a);
    o.noise = variance_now;
    if (current.a <= 0.0f || history_valid == 0.0f)
        return o;

    /* Find where the source pixel was in the previous frame. */
    float2 uv = (float2(source) + 0.5f) / depth_size;
    float2 uv_unjittered = uv - jitter.xy;
    float2 ndc = float2(uv_unjittered.x * 2.0f - 1.0f, 1.0f - uv_unjittered.y * 2.0f);
    float4 clip_before = mul(reprojection, float4(ndc, current.a, 1.0f));
    float2 uv_before;
    if (use_motion != 0.0f) {
        uv_before = uv_unjittered - g_motion.Load(int3(source, 0));
    } else {
        float2 ndc_before = clip_before.xy / clip_before.w;
        uv_before = float2(ndc_before.x * 0.5f + 0.5f, 0.5f - ndc_before.y * 0.5f);
    }
    uv_before += jitter.zw;
    if (any(uv_before < 0.0f) || any(uv_before > 1.0f))
        return o;

    float z_now = near_z / current.a;
    float z_static = clip_before.w;
    /* Convert to history texels: texel j sits at pixel 2j + 1. */
    float2 position = (uv_before * depth_size - 1.5f) * 0.5f;
    float2 base = floor(position);
    float2 fraction = position - base;
    /* Do all the loads first so that they run in parallel. One gather at
     * the corner that the four texels share reads their noise, in the order
     * (0, 1), (1, 1), (1, 0), (0, 0). Its sampler clamps at the edges, like
     * the loads. */
    float4 h4[4];
    [unroll] for (int k = 0; k < 4; k++)
        h4[k] = g_history.Load(int3(clamp(int2(base) + int2(k & 1, k >> 1), int2(0, 0), size - 1), 0));
    float4 gathered = g_history_noise.GatherRed(g_history_noise_sampler, (base + 1.0f) / float2(size));
    float noise4[4] = { gathered.w, gathered.z, gathered.x, gathered.y };
    float4 history_sum = 0.0f;
    float noise_sum = 0.0f;
    float weight_sum = 0.0f;
    [unroll] for (int k = 0; k < 4; k++) {
        int2 offset = int2(k & 1, k >> 1);
        float4 h = h4[k];
        if (h.a <= 0.0f)
            continue;
        float z = near_z / h.a;
        bool match = abs(z - z_now) < kHistoryDepthTolerance * z_now ||
                     abs(z - z_static) < kHistoryDepthTolerance * z_static;
        if (!match)
            continue;
        float2 bilinear = lerp(1.0f - fraction, fraction, float2(offset));
        float w = bilinear.x * bilinear.y;
        history_sum += h * w;
        noise_sum += noise4[k] * w;
        weight_sum += w;
    }
    if (weight_sum < 1.0e-3f)
        return o;

    float4 history = history_sum / weight_sum;
    float frames = min(history.g + 1.0f, max_frames);
    float noise = lerp(noise_sum / weight_sum, variance_now, 1.0f / frames);
    float sigma = sqrt(noise);
    float short_ao = clamp(history.b, current.r - kShortRange * sigma, current.r + kShortRange * sigma);
    short_ao = lerp(short_ao, current.r, 1.0f / min(frames, short_frames));
    /* An average of n frames has noise sigma / sqrt(n). An average that
     * gives each new frame a weight of 1/n has noise sigma / sqrt(2n - 1). */
    float short_sigma = sigma * rsqrt(min(frames, 2.0f * short_frames - 1.0f));
    float ao = clamp(history.r, short_ao - kLongRange * short_sigma, short_ao + kLongRange * short_sigma);
    ao = lerp(ao, current.r, 1.0f / frames);
    o.visibility.r = ao;
    o.history = float4(ao, frames, short_ao, current.a);
    o.noise = noise;
    return o;
}

#endif
