// The light step, pass 1: each pair's estimate, the emitter's peak times the
// total importance of its cut. The cut is the nodes of the emitter's tree
// ESTIMATE_DEPTH levels below its root, and the points of the leaves above
// them, that can light the texel. Its total is closer to the light than the
// root's importance, and also 0 only when no point can light the texel. For
// a texel with points over its area, the cut is made from its centre with
// bounds that hold for all its points.
#include "emissive_light_common.hlsli"

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint pair, r, k;
	if (!pair_of(id, pair, r, k))
		return;
	uint4 entry = g_entries[r - g_entry_base];
	uint at = texel_of(entry.x, k);
	float4 t0 = g_texels[at], t2 = g_texels[at + 2], t3 = g_texels[at + 3];
	float4 e0 = g_scene[2 * entry.y];
	float total = keep_buffers(pair);
	if (asuint(t2.w) != 0u && e0.y > 0.0f) {
		float3 p = t0.xyz, normal = t2.xyz;
		// The emitter's own floor is larger when its points are further apart than usual.
		float floor_squared = max(t0.w, g_scene[2 * entry.y + 1].y);
		float spread = texel_spread(at, asuint(t3.w), p);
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
					total += point_importance(g_tree_points[first + i], p, normal, floor_squared, spread);
			} else if (depth == ESTIMATE_DEPTH) {
				total += node_importance(node, p, normal, floor_squared, spread);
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
