/* The emissive light's lightmap pass (emissive_light.c). It computes the
 * light of each texel in the block's tiles, with one thread group of 32
 * threads per tile. Each texel adds up the baked light of the emitters that
 * reach its tile, multiplied by their colours from the colour pass.
 *
 * The lightmap keeps its light between runs. A run only computes the tiles
 * that an emitter whose colour changed reaches: the groups of the other
 * tiles leave at once.
 *
 * A thread computes a 2 x 2 block of texels, so that one gather reads its
 * light. The two halves of the group take every other entry of the tile, and
 * the first half then adds the second half's sums. So the work of each entry
 * (reading it and its colour, and finding its texels) is shared by four
 * texels, and each half loops over half the entries.
 *
 * Emitters whose colour is zero are skipped, so their light isn't read.
 * Tiles that the block doesn't list are never sampled, so they aren't
 * written.
 *
 * Alpha holds the block's sky visibility, or 1 without it. The lightmap
 * starts with it, and a run writes it again with the light. */

cbuffer EmissiveLightLightmap : register(b0, space2)
{
    /* x: tiles, y: thread groups per row of the dispatch, z: log2 of the
     * tiles per side of a layer of the light textures, w: asfloat, 1 / the
     * texels per side of a layer. */
    uint4 counts;
    /* x: the words of each tile's emitter mask, y: 1 to compute every
     * tile, z: 1 when g_sky holds the sky visibility. */
    uint4 masks;
};

/* The entries' light (aeron/asset/flight_emissive_light.h): BC4 for the
 * emitters with one channel, BC6H for the RGB ones. Gathers read them. They
 * gather the four texels of a 2 x 2 block, whatever the sampler's filter. */
Texture2DArray<float>  g_bc4          : register(t0, space0);
SamplerState           g_bc4_sampler  : register(s0, space0);
Texture2DArray<float4> g_bc6h         : register(t1, space0);
SamplerState           g_bc6h_sampler : register(s1, space0);
/* The block's tiles: x | y << 16 (in tiles), first entry, entry count | RGB
 * entry count << 16, and the BC6H tile of the first RGB entry. The RGB
 * entries come first. Their light is in consecutive BC6H tiles, and the
 * light of the other entries in consecutive BC4 tiles, from first entry -
 * that BC6H tile on (Aeron_FlightEmissiveLightSlot). */
StructuredBuffer<uint4> g_tiles : register(t2, space0);
/* The block's entries: emitter | scale (fp16) << 16. */
StructuredBuffer<uint> g_entries : register(t3, space0);
/* rgb: the emitter's colour. */
StructuredBuffer<float4> g_colours : register(t4, space0);
/* For each tile, masks.x words: bit e is set when emitter e reaches it. */
StructuredBuffer<uint> g_tile_emitters : register(t5, space0);
/* 8 words: bit e is set when emitter e's colour changed. */
StructuredBuffer<uint> g_changed : register(t6, space0);
/* The sky visibility: unorm8, 64 per tile in row order, 4 in each word with
 * the first in the low bits. */
StructuredBuffer<uint> g_sky : register(t7, space0);
RWTexture2D<float4> g_lightmap : register(u0, space1);

/* The second half's sums, for the first half: the four texels of each
 * thread. */
groupshared float3 s_sums[16][4];

/* Where a gather reads the 2 x 2 block at texel `block` of tile `slot` of
 * the light textures: the corner that the block's four texels share. */
float3 light_corner(uint slot, uint2 block)
{
    uint shift = counts.z;
    uint mask  = (1u << shift) - 1u;
    uint2 corner = uint2(slot & mask, (slot >> shift) & mask) * 8u + block + 1u;
    return float3(float2(corner) * asfloat(counts.w), float(slot >> (2u * shift)));
}

/* A gather's four texels in the order of the sums: top left, top right,
 * bottom left, bottom right. A gather returns bottom left, bottom right, top
 * right, top left. */
float4 block_order(float4 gathered)
{
    return gathered.wzxy;
}

[numthreads(32, 1, 1)]
void main(uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    uint t = group.y * counts.y + group.x;
    /* The whole group leaves together, before the barrier. */
    if (t >= counts.x)
        return;
    bool changed = masks.y != 0u;
    for (uint w = 0u; w < masks.x && !changed; ++w)
        changed = (g_tile_emitters[t * masks.x + w] & g_changed[w]) != 0u;
    if (!changed)
        return;
    uint4 tile = g_tiles[t];
    uint half_index = index >> 4;
    uint2 block = uint2(index & 3u, (index >> 2) & 3u) * 2u;
    float3 sums[4] = {
        float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f)
    };
    uint rgb_end = tile.y + (tile.z >> 16);
    uint end     = tile.y + (tile.z & 0xFFFFu);
    /* Entry q's light is in tile q + offset of its kind. The offsets can be
     * negative: they wrap around. */
    uint bc6h_offset = tile.w - tile.y;
    uint bc4_offset  = 0u - tile.w - (tile.z >> 16);
    [loop]
    for (uint q = tile.y + half_index; q < rgb_end; q += 2u) {
        uint   entry  = g_entries[q];
        float3 colour = g_colours[entry & 0xFFFFu].rgb;
        if (all(colour == 0.0f))
            continue;
        float3 weight = colour * f16tof32(entry >> 16);
        float3 at     = light_corner(q + bc6h_offset, block);
        float4 r = block_order(g_bc6h.GatherRed(g_bc6h_sampler, at));
        float4 g = block_order(g_bc6h.GatherGreen(g_bc6h_sampler, at));
        float4 b = block_order(g_bc6h.GatherBlue(g_bc6h_sampler, at));
        [unroll]
        for (uint k = 0; k < 4u; ++k)
            sums[k] += weight * float3(r[k], g[k], b[k]);
    }
    [loop]
    for (uint q = rgb_end + half_index; q < end; q += 2u) {
        uint   entry  = g_entries[q];
        float3 colour = g_colours[entry & 0xFFFFu].rgb;
        if (all(colour == 0.0f))
            continue;
        float3 weight = colour * f16tof32(entry >> 16);
        /* The BC4 values are square roots. */
        float4 d = block_order(g_bc4.GatherRed(g_bc4_sampler, light_corner(q + bc4_offset, block)));
        [unroll]
        for (uint k = 0; k < 4u; ++k)
            sums[k] += weight * (d[k] * d[k]);
    }
    if (half_index == 1u) {
        [unroll]
        for (uint k = 0; k < 4u; ++k)
            s_sums[index - 16u][k] = sums[k];
    }
    GroupMemoryBarrierWithGroupSync();
    if (half_index == 1u)
        return;
    /* The block's two texels of a row share a word, as block.x is even. */
    float4 sky = float4(1.0f, 1.0f, 1.0f, 1.0f);
    if (masks.z != 0u) {
        uint top    = g_sky[t * 16u + block.y * 2u + block.x / 4u];
        uint bottom = g_sky[t * 16u + block.y * 2u + 2u + block.x / 4u];
        uint shift  = (block.x & 3u) * 8u;
        uint4 bytes = uint4(top >> shift, top >> (shift + 8u), bottom >> shift, bottom >> (shift + 8u));
        sky = float4(bytes & 0xFFu) / 255.0f;
    }
    uint2 texel = uint2(tile.x & 0xFFFFu, tile.x >> 16) * 8u + block;
    g_lightmap[texel] = float4(sums[0] + s_sums[index][0], sky.x);
    g_lightmap[texel + uint2(1u, 0u)] = float4(sums[1] + s_sums[index][1], sky.y);
    g_lightmap[texel + uint2(0u, 1u)] = float4(sums[2] + s_sums[index][2], sky.z);
    g_lightmap[texel + uint2(1u, 1u)] = float4(sums[3] + s_sums[index][3], sky.w);
}
