/*
 * Motion-blur NeighborMax (High tier). Takes the 5×5 maximum-magnitude
 * velocity over the TileMax buffer, so each tile inherits the dominant
 * motion of its neighbours — this is what lets a fast object's blur
 * spill into the surrounding (possibly static) tiles. The reconstruct
 * gathers along this velocity for the High tier.
 *
 * The kernel radius sets how far the velocity dilates onto the
 * background, which must reach at least as far as the gather (≈ half the
 * blur-length clamp) or the object's silhouette softens over a shorter
 * band than its interior smears — reading as a sharp edge. ±2 tiles
 * covers the ~1.5-tile gather reach used by the resolve.
 *
 * The output's z is how far any velocity of the neighbourhood can be from
 * the chosen vector, in output pixels (see scene_mb_tilemax.comp.hlsl).
 */
#define MB_NEIGHBOR_RADIUS 2

cbuffer MbTileUniforms : register(b0, space3)
{
    float2 tile_texel;   /* 1/tile_w, 1/tile_h (= src_texel) */
    float2 output_size; /* UV displacement to output pixels */
    float2 _step_dir;    /* unused by NeighborMax */
    float2 _pad;
};

Texture2D    g_tile    : register(t0, space2);
SamplerState g_sampler : register(s0, space2);   /* CLAMP_TO_EDGE */

struct VSOut
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

float4 main(VSOut i) : SV_Target0
{
    float2 best     = float2(0.0f, 0.0f);
    float  best_len = -1.0f;
    [unroll] for (int dy = -MB_NEIGHBOR_RADIUS; dy <= MB_NEIGHBOR_RADIUS; dy++) {
        [unroll] for (int dx = -MB_NEIGHBOR_RADIUS; dx <= MB_NEIGHBOR_RADIUS; dx++) {
            float2 uv = i.uv + float2(dx, dy) * tile_texel;
            float2 v  = g_tile.SampleLevel(g_sampler, uv, 0.0f).rg;
            float2 pixel_velocity = v * output_size;
            float  l  = dot(pixel_velocity, pixel_velocity);
            if (l > best_len) { best_len = l; best = v; }
        }
    }

    /* A velocity of a tile lies within the tile's spread of its vector,
     * so within that spread plus the vector's distance from `best`. */
    float spread = 0.0f;
    [unroll] for (int sy = -MB_NEIGHBOR_RADIUS; sy <= MB_NEIGHBOR_RADIUS; sy++) {
        [unroll] for (int sx = -MB_NEIGHBOR_RADIUS; sx <= MB_NEIGHBOR_RADIUS; sx++) {
            float2 uv = i.uv + float2(sx, sy) * tile_texel;
            float3 t  = g_tile.SampleLevel(g_sampler, uv, 0.0f).rgb;
            spread = max(spread, length((t.rg - best) * output_size) + t.b);
        }
    }
    return float4(best, spread, 0.0f);
}
