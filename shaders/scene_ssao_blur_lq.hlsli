/* This is the low-quality version of scene_ssao_blur.hlsli, with the same
 * inputs, uniforms and output. It takes five taps per pass instead of
 * nine, all with the same weight, so the two passes cover 5x5 texels with
 * 10 reads. The directional shadow uses the centre and its two neighbours.
 * The key light's shadow, and the AO in ao_mode 0, use all five taps.
 *
 * scene_ssao_blur_lq.frag runs the blur alone. When GTAO's history is on,
 * the horizontal pass runs scene_ssao_blur_lq_history.frag instead. It
 * runs GTAO's denoiser (ao_mode 1), then the history
 * (scene_ssao_history.hlsli).
 */

#ifndef SCENE_SSAO_BLUR_LQ_HLSLI
#define SCENE_SSAO_BLUR_LQ_HLSLI

cbuffer SSAOBlurUniforms : register(b0, space3)
{
    /* x is non-zero in the horizontal pass and 0 in the vertical one. */
    float2 direction_uv;
    float  near_z;
    /* 0 blurs the AO here, 1 runs GTAO's last denoiser pass, 2 keeps the AO
     * as it is, and 3 runs a denoiser pass that isn't the last. */
    float  ao_mode;
    /* Holds the view-space width and height of one AO texel at a view depth
     * of 1. */
    float2 view_texel_scale;
    float2 _pad1;
};

Texture2D<float4> g_visibility : register(t0, space2);
Texture2D    g_depth   : register(t1, space2);
SamplerState g_visibility_sampler : register(s0, space2);
SamplerState g_depth_sampler      : register(s1, space2);

#include "scene_ssao_gtao_denoise.hlsli"

struct VSOut
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

struct SsaoBlurOut
{
    float4 visibility;
    int2 texel;
    /* GTAO's denoiser sets this to the variance of the denoised AO's noise.
     * It stays 0 in the other modes. */
    float variance;
};

SsaoBlurOut ssao_blur(VSOut i)
{
    uint visibility_w, visibility_h;
    uint depth_w, depth_h;
    g_visibility.GetDimensions(visibility_w, visibility_h);
    g_depth.GetDimensions(depth_w, depth_h);
    uint2 visibility_size = uint2(visibility_w, visibility_h);
    uint2 depth_size = uint2(depth_w, depth_h);
    uint2 center_pixel = min(uint2(i.uv * float2(visibility_size)), visibility_size - 1u);
    uint2 center_source = min(center_pixel * 2u + 1u, depth_size - 1u);
    SsaoBlurOut o;
    o.texel = int2(center_pixel);
    o.variance = 0.0f;
    float2 center_visibility_uv = (float2(center_pixel) + 0.5f) / float2(visibility_size);
    float2 center_depth_uv = (float2(center_source) + 0.5f) / float2(depth_size);

    /* Sky pixels keep their visibility, as in scene_ssao_blur.hlsli. */
    float center_depth = g_depth.SampleLevel(g_depth_sampler, center_depth_uv, 0.0f).r;
    if (center_depth <= 0.0f) {
        o.visibility = g_visibility.SampleLevel(g_visibility_sampler, center_visibility_uv, 0.0f);
        return o;
    }
    float center_z = near_z / center_depth;

    bool horizontal = abs(direction_uv.x) > 0.0f;
    float axis_texel_world =
        center_z * (horizontal ? view_texel_scale.x : view_texel_scale.y);

    /* Read all the taps first: their weights need the depth slope. */
    float zk [5];
    float4 visibility[5];
    bool  okk[5];
    [unroll] for (int g = 0; g < 5; g++) {
        int k = g - 2;
        int2 tap_pixel = int2(center_pixel) +
            (horizontal ? int2(k, 0) : int2(0, k));
        tap_pixel = clamp(tap_pixel, int2(0, 0), int2(visibility_size) - 1);
        uint2 tap_source = min(uint2(tap_pixel) * 2u + 1u, depth_size - 1u);
        float2 tap_visibility_uv = (float2(tap_pixel) + 0.5f) / float2(visibility_size);
        float2 tap_depth_uv = (float2(tap_source) + 0.5f) / float2(depth_size);
        float d = g_depth.SampleLevel(g_depth_sampler, tap_depth_uv, 0.0f).r;
        okk[g] = d > 0.0f;
        zk[g] = okk[g] ? near_z / d : 0.0f;
        visibility[g] = g_visibility.SampleLevel(g_visibility_sampler, tap_visibility_uv, 0.0f);
    }

    /* As in scene_ssao_blur.hlsli, weight each tap by its distance from the
     * plane through the centre. */
    float slope = okk[1] && okk[3] ? (zk[3] - zk[1]) * 0.5f : 0.0f;

    float ao_sum     = 0.0f;
    float weight_sum = 0.0f;
    float key_sum    = 0.0f;
    float shadow_sum = 0.0f;
    float shadow_weight_sum = 0.0f;
    [unroll] for (int t = 0; t < 5; t++) {
        if (!okk[t]) continue;
        float offset = (float)(t - 2);
        float expected = center_z + slope * offset;
        float tap_world = axis_texel_world * max(1.0f, abs(offset));
        float normalized_error =
            abs(zk[t] - expected) / max(tap_world, 1e-6f);
        float w = exp(-normalized_error);
        ao_sum += visibility[t].x * w;
        weight_sum += w;
        key_sum    += visibility[t].z * w;

        int sample_offset = t - 2;
        if (abs(sample_offset) <= 1) {
            float shadow_spatial_weight = sample_offset == 0 ? 2.0f : 1.0f;
            float shadow_weight = w * shadow_spatial_weight;
            shadow_sum += visibility[t].y * shadow_weight;
            shadow_weight_sum += shadow_weight;
        }
    }

    float ao = weight_sum > 0.0f ? ao_sum / weight_sum : visibility[2].x;
    float shadow = shadow_weight_sum > 0.0f
        ? shadow_sum / shadow_weight_sum
        : visibility[2].y;
    float key = weight_sum > 0.0f ? key_sum / weight_sum : visibility[2].z;
    if (ao_mode == 1.0f || ao_mode == 3.0f) {
        /* Give the denoiser the taps along the axis, so that it doesn't read
         * them again. */
        float axis_z[5];
        float axis_ao[3];
        [unroll] for (int a = 0; a < 5; a++)
            axis_z[a] = okk[a + 0] ? zk[a + 0] : kSsaoSkyDepth;
        [unroll] for (int a = 0; a < 3; a++)
            axis_ao[a] = visibility[a + 1].x;
        float2 denoised = gtao_denoise(int2(center_pixel), int2(visibility_size), depth_size, near_z, ao_mode == 1.0f,
                                       horizontal, axis_z, axis_ao);
        ao = denoised.x;
        o.variance = denoised.y;
    } else if (ao_mode == 2.0f) {
        ao = visibility[2].x;
    }
    o.visibility = float4(ao, shadow, key, center_depth);
    return o;
}

#endif
