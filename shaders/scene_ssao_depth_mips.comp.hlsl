/* The depth levels that GTAO's far steps read (scene_ssao.hlsli): view-space
 * depth at 1/2, 1/4, 1/8 and 1/16 of the depth buffer's size, in the four
 * mips of one texture. Texel c of mip k covers the depth pixels from
 * c * 2^(k+1), 2^(k+1) on a side. The sky is kSsaoSkyDepth.
 *
 * Each texel is a weighted mean of the four below it, as XeGTAO's prefilter
 * makes it (XeGTAO_DepthMIPFilter). A depth that is nearer than the farthest
 * of the four by more than the AO radius gets no weight, so a thin object in
 * front doesn't spread over a texel of the surface behind it.
 *
 * A group of 8x8 threads covers 16x16 depth pixels and writes its 8x8, 4x4,
 * 2x2 and 1x1 texels of the four mips. */

#include "scene_ssao_depth.hlsli"

cbuffer SsaoDepthMips : register(b0, space2)
{
    uint2  depth_size;
    float  near_z;
    float  tan_h_half;
    float  radius_view;
    float  min_screen_frac;
    float  max_screen_frac;
    float  _pad;
    uint4  mip_width;
    uint4  mip_height;
};

Texture2D          g_depth   : register(t0, space0);
SamplerState       g_sampler : register(s0, space0);
RWTexture2D<float> g_mip0    : register(u0, space1);
RWTexture2D<float> g_mip1    : register(u1, space1);
RWTexture2D<float> g_mip2    : register(u2, space1);
RWTexture2D<float> g_mip3    : register(u3, space1);

groupshared float g_tile0[8][8];
groupshared float g_tile1[4][4];
groupshared float g_tile2[2][2];

float view_depth(int2 pixel)
{
    pixel = clamp(pixel, int2(0, 0), int2(depth_size) - 1);
    float depth = g_depth.Load(int3(pixel, 0)).r;
    return depth > 0.0f ? near_z / depth : kSsaoSkyDepth;
}

float filter_depths(float d0, float d1, float d2, float d3)
{
    float farthest = max(max(d0, d1), max(d2, d3));
    /* XeGTAO uses 3/4 of the radius here. */
    float radius = 0.75f * ssao_effective_radius(radius_view, min_screen_frac, max_screen_frac, tan_h_half, farthest);
    float range = kSsaoFalloffRange * radius;
    float mul = -1.0f / range;
    float add = (radius - range) / range + 1.0f;
    float w0 = saturate((farthest - d0) * mul + add);
    float w1 = saturate((farthest - d1) * mul + add);
    float w2 = saturate((farthest - d2) * mul + add);
    float w3 = saturate((farthest - d3) * mul + add);
    return (w0 * d0 + w1 * d1 + w2 * d2 + w3 * d3) / (w0 + w1 + w2 + w3);
}

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID)
{
    uint2 t = local.xy;

    uint2 texel = group.xy * 8u + t;
    int2 pixel = int2(texel) * 2;
    float depth = filter_depths(view_depth(pixel), view_depth(pixel + int2(1, 0)),
                                view_depth(pixel + int2(0, 1)), view_depth(pixel + int2(1, 1)));
    if (texel.x < mip_width.x && texel.y < mip_height.x)
        g_mip0[texel] = depth;
    g_tile0[t.y][t.x] = depth;
    GroupMemoryBarrierWithGroupSync();

    if (all(t < 4u)) {
        uint2 c = t * 2u;
        texel = group.xy * 4u + t;
        depth = filter_depths(g_tile0[c.y][c.x], g_tile0[c.y][c.x + 1u], g_tile0[c.y + 1u][c.x],
                              g_tile0[c.y + 1u][c.x + 1u]);
        if (texel.x < mip_width.y && texel.y < mip_height.y)
            g_mip1[texel] = depth;
        g_tile1[t.y][t.x] = depth;
    }
    GroupMemoryBarrierWithGroupSync();

    if (all(t < 2u)) {
        uint2 c = t * 2u;
        texel = group.xy * 2u + t;
        depth = filter_depths(g_tile1[c.y][c.x], g_tile1[c.y][c.x + 1u], g_tile1[c.y + 1u][c.x],
                              g_tile1[c.y + 1u][c.x + 1u]);
        if (texel.x < mip_width.z && texel.y < mip_height.z)
            g_mip2[texel] = depth;
        g_tile2[t.y][t.x] = depth;
    }
    GroupMemoryBarrierWithGroupSync();

    if (all(t == 0u)) {
        texel = group.xy;
        depth = filter_depths(g_tile2[0][0], g_tile2[0][1], g_tile2[1][0], g_tile2[1][1]);
        if (texel.x < mip_width.w && texel.y < mip_height.w)
            g_mip3[texel] = depth;
    }
}
