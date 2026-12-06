// The light step, pass 2: the total of the estimates of each texel of the
// batch, over the entries of its tile.
#include "emissive_light_common.hlsli"

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint i = id.x + id.y * g_stride;
	if (i >= g_tile_count * 64u)
		return;
	uint tile = g_tile_base + i / 64u, k = i % 64u;
	float total = keep_buffers(i);
	uint end = g_tree_points[g_reach_at + tile + 1];
	for (uint r = g_tree_points[g_reach_at + tile]; r < end; ++r)
		total += g_estimates[(r - g_entry_base) * 64u + k];
	g_out[i] = asuint(total);
}
