/* GTAO's denoiser (scene_ssao.hlsli), ported from Intel's XeGTAO
 * (XeGTAO_Denoise, MIT licence) with its default of one pass: a 3x3
 * average of the AO, weighted by how continuous the depth is between
 * neighbours. XeGTAO computes the edges in its main pass and packs them in
 * 2 bits each; here they are computed from the depth buffer when needed,
 * at the source pixel of each visibility texel, and rounded the same way.
 *
 * The including shader declares g_visibility, g_depth and their samplers. */

#ifndef SCENE_SSAO_GTAO_DENOISE_HLSLI
#define SCENE_SSAO_GTAO_DENOISE_HLSLI

#include "scene_ssao_depth.hlsli"

/* The view depth of visibility texel `texel`, clamped to the target. */
float gtao_denoise_depth(int2 texel, int2 visibility_size, uint2 depth_size, float near_z)
{
    texel = clamp(texel, int2(0, 0), visibility_size - 1);
    uint2 source = min(uint2(texel) * 2u + 1u, depth_size - 1u);
    float depth = g_depth.Load(int3(source, 0)).r;
    return depth > 0.0f ? near_z / depth : kSsaoSkyDepth;
}

/* How continuous the depth is toward the left, right, top and bottom
 * neighbours: 1 on a smooth surface, 0 across an edge
 * (XeGTAO_CalculateEdges, then rounded to XeGTAO's 2 bits). */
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

/* The denoised AO of visibility texel `c`. XeGTAO gives the centre a
 * weight of 1.2 (DenoiseBlurBeta) in its last pass, and a fifth of it in
 * the passes before. */
float gtao_denoise(int2 c, int2 visibility_size, uint2 depth_size, float near_z, bool last_pass)
{
    const float center_weight = last_pass ? 1.2f : 1.2f / 5.0f;
    const float diagonal_weight = 0.85f * 0.5f;

    float z_c = gtao_denoise_depth(c, visibility_size, depth_size, near_z);
    float z_l = gtao_denoise_depth(c + int2(-1, 0), visibility_size, depth_size, near_z);
    float z_r = gtao_denoise_depth(c + int2(1, 0), visibility_size, depth_size, near_z);
    float z_t = gtao_denoise_depth(c + int2(0, -1), visibility_size, depth_size, near_z);
    float z_b = gtao_denoise_depth(c + int2(0, 1), visibility_size, depth_size, near_z);
    float z_ll = gtao_denoise_depth(c + int2(-2, 0), visibility_size, depth_size, near_z);
    float z_rr = gtao_denoise_depth(c + int2(2, 0), visibility_size, depth_size, near_z);
    float z_tt = gtao_denoise_depth(c + int2(0, -2), visibility_size, depth_size, near_z);
    float z_bb = gtao_denoise_depth(c + int2(0, 2), visibility_size, depth_size, near_z);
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

    float sum = gtao_denoise_ao(c, visibility_size) * center_weight;
    float weight_sum = center_weight;
    sum += gtao_denoise_ao(c + int2(-1, 0), visibility_size) * edges_c.x;
    sum += gtao_denoise_ao(c + int2(1, 0), visibility_size) * edges_c.y;
    sum += gtao_denoise_ao(c + int2(0, -1), visibility_size) * edges_c.z;
    sum += gtao_denoise_ao(c + int2(0, 1), visibility_size) * edges_c.w;
    sum += gtao_denoise_ao(c + int2(-1, -1), visibility_size) * weight_tl;
    sum += gtao_denoise_ao(c + int2(1, -1), visibility_size) * weight_tr;
    sum += gtao_denoise_ao(c + int2(-1, 1), visibility_size) * weight_bl;
    sum += gtao_denoise_ao(c + int2(1, 1), visibility_size) * weight_br;
    weight_sum += dot(edges_c, 1.0f) + weight_tl + weight_tr + weight_bl + weight_br;
    return sum / weight_sum;
}

#endif
