/* This is GTAO's denoiser (scene_ssao.hlsli), ported from Intel's XeGTAO
 * (XeGTAO_Denoise, MIT licence). It averages the AO over 3x3 texels, and
 * weights each neighbour by how smoothly the depth continues toward it.
 *
 * XeGTAO computes the edges in its main pass and packs them in 2 bits
 * each. This port computes them from the depth buffer when it needs them,
 * at the source pixel of each visibility texel, and rounds them the same
 * way.
 *
 * The including shader declares g_visibility, g_depth and their samplers. */

#ifndef SCENE_SSAO_GTAO_DENOISE_HLSLI
#define SCENE_SSAO_GTAO_DENOISE_HLSLI

#include "scene_ssao_depth.hlsli"

/* Returns the view depth of visibility texel `texel`, or kSsaoSkyDepth for
 * the sky. A texel outside the target reads the nearest edge texel. */
float gtao_denoise_depth(int2 texel, int2 visibility_size, uint2 depth_size, float near_z)
{
    texel = clamp(texel, int2(0, 0), visibility_size - 1);
    uint2 source = min(uint2(texel) * 2u + 1u, depth_size - 1u);
    float depth = g_depth.Load(int3(source, 0)).r;
    return depth > 0.0f ? near_z / depth : kSsaoSkyDepth;
}

/* Returns how smoothly the depth continues toward the left, right, top and
 * bottom neighbours: 1 on a smooth surface, 0 across an edge. This is
 * XeGTAO_CalculateEdges, rounded to XeGTAO's 2 bits. */
float4 gtao_denoise_edges(float center, float left, float right, float top, float bottom)
{
    float4 edges = float4(left, right, top, bottom) - center;
    float slope_lr = (edges.y - edges.x) * 0.5f;
    float slope_tb = (edges.w - edges.z) * 0.5f;
    float4 slope_adjusted = edges + float4(slope_lr, -slope_lr, slope_tb, -slope_tb);
    edges = min(abs(edges), abs(slope_adjusted));
    edges = saturate(1.25f - edges / (center * 0.011f));
    return round(edges * 2.9f) / 3.0f;
}

float gtao_denoise_ao(int2 texel, int2 visibility_size)
{
    return g_visibility.Load(int3(clamp(texel, int2(0, 0), visibility_size - 1), 0)).r;
}

/* Adds a texel to the sums: x the weights, y the squared weights, z the
 * weighted AO and w the weighted squared AO. */
void gtao_denoise_add(inout float4 sums, float ao, float weight)
{
    sums += float4(weight, weight * weight, ao * weight, ao * ao * weight);
}

/* Returns the denoised AO of visibility texel `c` in x, and the variance of
 * its noise in y. XeGTAO gives the centre a weight of 1.2
 * (DenoiseBlurBeta) in its last pass, and a fifth of that in the passes
 * before.
 *
 * The noise variance of one texel comes from how much the AO of the 3x3
 * texels varies around the denoised AO, with the same weights. If the
 * texels' noise is independent, the denoised AO's noise variance is that
 * variance times the sum of the squared weights, divided by the squared
 * sum of the weights.
 *
 * The calling blur has already read the texels along its axis
 * (`horizontal`). `axis_z` holds their view depth at offsets -2 to 2
 * (kSsaoSkyDepth for the sky), and `axis_ao` their AO at offsets -1 to 1. */
float2 gtao_denoise(int2 c, int2 visibility_size, uint2 depth_size, float near_z, bool last_pass, bool horizontal,
                    float axis_z[5], float axis_ao[3])
{
    const float center_weight = last_pass ? 1.2f : 1.2f / 5.0f;
    const float diagonal_weight = 0.85f * 0.5f;

    /* Read the texels across the axis. The blur passed the ones along it. */
    int2 across = horizontal ? int2(0, 1) : int2(1, 0);
    float z_before = gtao_denoise_depth(c - across, visibility_size, depth_size, near_z);
    float z_after = gtao_denoise_depth(c + across, visibility_size, depth_size, near_z);
    float z_before2 = gtao_denoise_depth(c - 2 * across, visibility_size, depth_size, near_z);
    float z_after2 = gtao_denoise_depth(c + 2 * across, visibility_size, depth_size, near_z);
    float ao_before = gtao_denoise_ao(c - across, visibility_size);
    float ao_after = gtao_denoise_ao(c + across, visibility_size);

    float z_c = axis_z[2];
    float z_l = horizontal ? axis_z[1] : z_before;
    float z_r = horizontal ? axis_z[3] : z_after;
    float z_t = horizontal ? z_before : axis_z[1];
    float z_b = horizontal ? z_after : axis_z[3];
    float z_ll = horizontal ? axis_z[0] : z_before2;
    float z_rr = horizontal ? axis_z[4] : z_after2;
    float z_tt = horizontal ? z_before2 : axis_z[0];
    float z_bb = horizontal ? z_after2 : axis_z[4];
    float z_tl = gtao_denoise_depth(c + int2(-1, -1), visibility_size, depth_size, near_z);
    float z_tr = gtao_denoise_depth(c + int2(1, -1), visibility_size, depth_size, near_z);
    float z_bl = gtao_denoise_depth(c + int2(-1, 1), visibility_size, depth_size, near_z);
    float z_br = gtao_denoise_depth(c + int2(1, 1), visibility_size, depth_size, near_z);

    float4 edges_c = gtao_denoise_edges(z_c, z_l, z_r, z_t, z_b);
    float4 edges_l = gtao_denoise_edges(z_l, z_ll, z_c, z_tl, z_bl);
    float4 edges_r = gtao_denoise_edges(z_r, z_c, z_rr, z_tr, z_br);
    float4 edges_t = gtao_denoise_edges(z_t, z_tl, z_tr, z_tt, z_c);
    float4 edges_b = gtao_denoise_edges(z_b, z_bl, z_br, z_c, z_bb);

    /* Each edge counts from both sides. */
    edges_c *= float4(edges_l.y, edges_r.x, edges_t.w, edges_b.z);
    /* With three or four edges, a little AO leaks in from the neighbours,
     * against aliasing. */
    const float leak_threshold = 2.5f;
    const float leak_strength = 0.5f;
    float edginess = (saturate(4.0f - leak_threshold - dot(edges_c, 1.0f)) / (4.0f - leak_threshold)) * leak_strength;
    edges_c = saturate(edges_c + edginess);

    float weight_tl = diagonal_weight * (edges_c.x * edges_l.z + edges_c.z * edges_t.x);
    float weight_tr = diagonal_weight * (edges_c.z * edges_t.y + edges_c.y * edges_r.z);
    float weight_bl = diagonal_weight * (edges_c.w * edges_b.x + edges_c.x * edges_l.w);
    float weight_br = diagonal_weight * (edges_c.y * edges_r.w + edges_c.w * edges_b.y);

    float4 sums = 0.0f;
    gtao_denoise_add(sums, axis_ao[1], center_weight);
    gtao_denoise_add(sums, horizontal ? axis_ao[0] : ao_before, edges_c.x);
    gtao_denoise_add(sums, horizontal ? axis_ao[2] : ao_after, edges_c.y);
    gtao_denoise_add(sums, horizontal ? ao_before : axis_ao[0], edges_c.z);
    gtao_denoise_add(sums, horizontal ? ao_after : axis_ao[2], edges_c.w);
    gtao_denoise_add(sums, gtao_denoise_ao(c + int2(-1, -1), visibility_size), weight_tl);
    gtao_denoise_add(sums, gtao_denoise_ao(c + int2(1, -1), visibility_size), weight_tr);
    gtao_denoise_add(sums, gtao_denoise_ao(c + int2(-1, 1), visibility_size), weight_bl);
    gtao_denoise_add(sums, gtao_denoise_ao(c + int2(1, 1), visibility_size), weight_br);
    float denoised = sums.z / sums.x;
    float spread = max(sums.w / sums.x - denoised * denoised, 0.0f);
    /* `share` is the weight of one texel in the average: 1 for the centre
     * alone, 1/9 for nine equal weights. The spread around the average
     * underestimates the variance by a factor of 1 - share, as in Bessel's
     * correction. */
    float share = sums.y / (sums.x * sums.x);
    float variance = spread / max(1.0f - share, 0.1f) * share;
    return float2(denoised, variance);
}

#endif
