// The light step, pass 1: each pair's estimate, the emitter's peak times the
// total importance of its cut. The cut is the nodes of the emitter's tree
// ESTIMATE_DEPTH levels below its root, and the points of the leaves above
// them, that can light the texel. Its total is closer to the light than the
// root's importance, and also 0 only when no point can light the texel.
#include "emissive_light_common.hlsli"

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint pair, r, k;
	if (!pair_of(id, pair, r, k))
		return;
	uint4 entry = g_entries[r - g_entry_base];
	uint at = texel_of(entry.x, k);
	float4 t0 = g_texels[at], t2 = g_texels[at + 2];
	float4 e0 = g_scene[2 * entry.y];
	float total = keep_buffers(pair);
	if (asuint(t2.w) != 0u && e0.y > 0.0f) {
		float3 p = t0.xyz, normal = t2.xyz;
		float floor_squared = t0.w;
		uint stack[2 * ESTIMATE_DEPTH + 2];
		int depth_of[2 * ESTIMATE_DEPTH + 2];
		int top = 0;
		stack[top] = asuint(e0.z);
		depth_of[top++] = 0;
		while (top > 0) {
			--top;
			uint node = stack[top];
			int depth = depth_of[top];
			uint count = node_count(node), first = node_first(node);
			if (count != 0u) {
				for (uint i = 0; i < count; ++i)
					total += point_importance(g_tree_points[first + i], p, normal, floor_squared);
			} else if (depth == ESTIMATE_DEPTH) {
				total += node_importance(node, p, normal, floor_squared);
			} else {
				stack[top] = first;
				depth_of[top++] = depth + 1;
				stack[top] = first + 1;
				depth_of[top++] = depth + 1;
			}
		}
	}
	g_out[pair] = asuint(e0.x * total);
}
