/* The emissive light's lightmap pass (emissive_light.c). It computes the
 * light of each texel in the block's tiles, with one 8 x 8 thread group per
 * tile and one thread per texel. Each texel adds up the baked light of the
 * emitters that reach its tile, multiplied by their colours from the colour
 * pass. Emitters whose colour is zero are skipped, so their data isn't
 * read. Tiles that the block doesn't list are never sampled, so they aren't
 * written. */

cbuffer EmissiveLightLightmap : register(b0, space2)
{
    uint4 counts; /* x: tiles, y: thread groups per row of the dispatch */
};

/* x | y << 16 (in tiles), first entry, entry count, 0. */
StructuredBuffer<uint4> g_tiles : register(t0, space0);
/* emitter, data offset (in words). */
StructuredBuffer<uint2> g_entries : register(t1, space0);
/* fp16 values, two per word, the first in the low 16 bits. */
StructuredBuffer<uint> g_data : register(t2, space0);
/* rgb: the emitter's colour, w: its channel count. */
StructuredBuffer<float4> g_colours : register(t3, space0);
RWTexture2D<float4> g_lightmap : register(u0, space1);

/* Returns value `h` of the entry whose data starts at word `offset`. */
float entry_value(uint offset, uint h)
{
    uint word = g_data[offset + (h >> 1)];
    return f16tof32((h & 1u) != 0u ? word >> 16 : word & 0xFFFFu);
}

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID)
{
    uint t = group.y * counts.y + group.x;
    if (t >= counts.x)
        return;
    uint4 tile = g_tiles[t];
    uint  k    = local.y * 8u + local.x;
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    [loop]
    for (uint q = tile.y; q < tile.y + tile.z; ++q) {
        uint2  entry  = g_entries[q];
        float4 colour = g_colours[entry.x];
        if (all(colour.rgb == 0.0f))
            continue;
        if (colour.w > 1.5f)
            sum += colour.rgb * float3(entry_value(entry.y, k), entry_value(entry.y, 64u + k),
                                       entry_value(entry.y, 128u + k));
        else
            sum += colour.rgb * entry_value(entry.y, k);
    }
    uint2 texel = uint2(tile.x & 0xFFFFu, tile.x >> 16) * 8u + local.xy;
    g_lightmap[texel] = float4(sum, 1.0f);
}
