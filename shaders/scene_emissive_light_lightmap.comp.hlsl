/* The emissive light's lightmap pass (emissive_light.c). It computes the
 * light of each texel in the block's tiles, with one 8 x 4 thread group per
 * tile. Each thread computes two texels, four rows apart, so that the work
 * of each entry (reading it and its colour, and finding its texels) is
 * shared by two texels. Each texel adds up the baked light of the
 * emitters that reach its tile, multiplied by their colours from the colour
 * pass. Emitters whose colour is zero are skipped, so their light isn't
 * read. Tiles that the block doesn't list are never sampled, so they aren't
 * written. */

cbuffer EmissiveLightLightmap : register(b0, space2)
{
    /* x: tiles, y: thread groups per row of the dispatch, z: log2 of the
     * tiles per side of a layer of the light textures. */
    uint4 counts;
};

/* The entries' light (aeron/asset/flight_emissive_light.h): BC4 for the
 * emitters with one channel, BC6H for the RGB ones. They are read with
 * Load, so the samplers aren't used. */
Texture2DArray<float>  g_bc4          : register(t0, space0);
SamplerState           g_bc4_sampler  : register(s0, space0);
Texture2DArray<float4> g_bc6h         : register(t1, space0);
SamplerState           g_bc6h_sampler : register(s1, space0);
/* x | y << 16 (in tiles), first entry, entry count, the number of entries
 * with RGB light. Those come first. */
StructuredBuffer<uint4> g_tiles : register(t2, space0);
/* emitter | scale (fp16) << 16, slot. */
StructuredBuffer<uint2> g_entries : register(t3, space0);
/* rgb: the emitter's colour. */
StructuredBuffer<float4> g_colours : register(t4, space0);
RWTexture2D<float4> g_lightmap : register(u0, space1);

/* The texel of the light textures that holds texel `local` of tile
 * `slot`. */
int4 light_texel(uint slot, uint2 local)
{
    uint shift = counts.z;
    uint mask  = (1u << shift) - 1u;
    uint2 texel = uint2(slot & mask, (slot >> shift) & mask) * 8u + local;
    return int4(texel, slot >> (2u * shift), 0);
}

[numthreads(8, 4, 1)]
void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID)
{
    uint t = group.y * counts.y + group.x;
    if (t >= counts.x)
        return;
    uint4 tile = g_tiles[t];
    int4 below = int4(0, 4, 0, 0);
    float3 top_sum = float3(0.0f, 0.0f, 0.0f);
    float3 bottom_sum = float3(0.0f, 0.0f, 0.0f);
    uint rgb_end = tile.y + tile.w;
    [loop]
    for (uint q = tile.y; q < rgb_end; ++q) {
        uint2  entry  = g_entries[q];
        float3 colour = g_colours[entry.x & 0xFFFFu].rgb;
        if (all(colour == 0.0f))
            continue;
        float3 weight = colour * f16tof32(entry.x >> 16);
        int4   at     = light_texel(entry.y, local.xy);
        top_sum += weight * g_bc6h.Load(at).rgb;
        bottom_sum += weight * g_bc6h.Load(at + below).rgb;
    }
    [loop]
    for (uint q = rgb_end; q < tile.y + tile.z; ++q) {
        uint2  entry  = g_entries[q];
        float3 colour = g_colours[entry.x & 0xFFFFu].rgb;
        if (all(colour == 0.0f))
            continue;
        float3 weight = colour * f16tof32(entry.x >> 16);
        int4   at     = light_texel(entry.y, local.xy);
        /* The BC4 values are square roots. */
        float top    = g_bc4.Load(at);
        float bottom = g_bc4.Load(at + below);
        top_sum += weight * (top * top);
        bottom_sum += weight * (bottom * bottom);
    }
    uint2 texel = uint2(tile.x & 0xFFFFu, tile.x >> 16) * 8u + local.xy;
    g_lightmap[texel] = float4(top_sum, 1.0f);
    g_lightmap[texel + uint2(0u, 4u)] = float4(bottom_sum, 1.0f);
}
