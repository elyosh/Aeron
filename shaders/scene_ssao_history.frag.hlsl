/* GTAO's history (post.c): averages each visibility texel's AO over the
 * last frames. GTAO varies its directions on every frame
 * (scene_ssao.hlsli), so the average takes many more of them than one
 * frame does. It does the job that TAA does for XeGTAO.
 *
 * The texel's surface is found in the previous frame through the motion
 * vectors (or, when the prepass didn't write them this frame, through the
 * previous camera alone). Each of the four history texels around that
 * point counts when its depth matches the surface's, either as it is now
 * or as the previous camera saw it, which allows for both a moving object
 * and a moving camera. Without a match, the texel starts again from this
 * frame's AO. The history is kept within the AO of the texel's 3x3
 * neighbourhood, so that it follows a shadow that moves over a surface.
 *
 * Inputs: t0, this frame's visibility (R the denoised AO, A the reverse-Z
 * depth of the source pixel); t1, the history (R the AO, G the frames it
 * holds, A the depth); t2, the motion vectors (full resolution, UV now
 * minus UV before).
 * Outputs: the visibility with the averaged AO, and the next history. */

#include "scene_ssao_depth.hlsli"

cbuffer SsaoHistoryUniforms : register(b0, space3)
{
    /* This frame's NDC and reverse-Z depth to the previous frame's clip
     * space, for a surface that didn't move. */
    row_major float4x4 reprojection;
    float near_z;
    /* 1 when the history holds the previous frame of this view. */
    float history_valid;
    /* 1 when the motion vectors are this frame's. */
    float use_motion;
    /* The most frames the average holds. */
    float max_frames;
    /* The depth buffer's size, which the motion vectors share. */
    float2 depth_size;
    float2 _pad;
    /* The temporal upscaler's jitter, in UV: xy this frame's, zw the
     * previous frame's. A point is seen this much further right and down;
     * the motion vectors and the reprojection leave it out. */
    float4 jitter;
};

Texture2D<float4> g_visibility : register(t0, space2);
Texture2D<float4> g_history    : register(t1, space2);
Texture2D<float2> g_motion     : register(t2, space2);
SamplerState g_visibility_sampler : register(s0, space2);
SamplerState g_history_sampler    : register(s1, space2);
SamplerState g_motion_sampler     : register(s2, space2);

struct VSOut
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

struct FSOut
{
    float4 visibility : SV_Target0;
    float4 history    : SV_Target1;
};

/* A history texel's depth matches when it is within this share of the
 * view distance. */
static const float kHistoryDepthTolerance = 0.05f;

FSOut main(VSOut i)
{
    uint width, height;
    g_visibility.GetDimensions(width, height);
    int2 size = int2(width, height);
    /* From uv, not SV_Position: the compiler drops unread inputs, and D3D12
     * links a pixel shader's inputs to the vertex shader's outputs by
     * register. Reading only SV_Position put it in register 0, where
     * scene_fullscreen_quad.vert writes TEXCOORD0, and the pipeline failed. */
    int2 texel = min(int2(i.uv * float2(size)), size - 1);
    float4 current = g_visibility.Load(int3(texel, 0));

    FSOut o;
    o.visibility = current;
    o.history = float4(current.r, 1.0f, 0.0f, current.a);
    if (current.a <= 0.0f || history_valid == 0.0f)
        return o;

    /* The texel's source pixel (scene_ssao.hlsli) and where it was. */
    uint2 depth_pixels = uint2(depth_size);
    uint2 source = min(uint2(texel) * 2u + 1u, depth_pixels - 1u);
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
    /* Texel j holds depth pixel 2j + 1 (read_screen_visibility). */
    float2 position = (uv_before * depth_size - 1.5f) * 0.5f;
    float2 base = floor(position);
    float2 fraction = position - base;
    float ao_sum = 0.0f;
    float frames_sum = 0.0f;
    float weight_sum = 0.0f;
    [unroll] for (int k = 0; k < 4; k++) {
        int2 offset = int2(k & 1, k >> 1);
        float4 h = g_history.Load(int3(clamp(int2(base) + offset, int2(0, 0), size - 1), 0));
        if (h.a <= 0.0f)
            continue;
        float z = near_z / h.a;
        bool match = abs(z - z_now) < kHistoryDepthTolerance * z_now ||
                     abs(z - z_static) < kHistoryDepthTolerance * z_static;
        if (!match)
            continue;
        float2 bilinear = lerp(1.0f - fraction, fraction, float2(offset));
        float w = bilinear.x * bilinear.y;
        ao_sum += h.r * w;
        frames_sum += h.g * w;
        weight_sum += w;
    }
    if (weight_sum < 1.0e-3f)
        return o;

    float ao_min = current.r;
    float ao_max = current.r;
    [unroll] for (int y = -1; y <= 1; y++) {
        [unroll] for (int x = -1; x <= 1; x++) {
            float4 n = g_visibility.Load(int3(clamp(texel + int2(x, y), int2(0, 0), size - 1), 0));
            if (n.a > 0.0f) {
                ao_min = min(ao_min, n.r);
                ao_max = max(ao_max, n.r);
            }
        }
    }
    float history_ao = clamp(ao_sum / weight_sum, ao_min, ao_max);
    float frames = min(frames_sum / weight_sum + 1.0f, max_frames);
    float ao = lerp(history_ao, current.r, 1.0f / frames);
    o.visibility.r = ao;
    o.history = float4(ao, frames, 0.0f, current.a);
    return o;
}
