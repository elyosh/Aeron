// The light step, pass 3: each pair's samples. The pair gets its share of the
// texel's samples, by its estimate, and builds its cut again. Then each
// sample picks a node or point of the cut in proportion to its importance.
// From a node, it walks down to a leaf, taking each child in proportion to
// its importance with what is left of its random number, and picks one of
// the leaf's points the same way. It adds the point's light, divided by the
// chance of picking the point, with its shadow ray. Samples are stratified.
// A texel with points over its area builds its cut from its centre, with
// bounds that hold for all its points, and sample s starts from one of its
// points in turn, from a point that depends on the pair: the walk below the
// cut, the leaf's point and the shadow ray are from that point.
#include "emissive_light_common.hlsli"

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint pair, r, k;
	if (!pair_of(id, pair, r, k))
		return;
	uint4 entry = g_entries[r - g_entry_base];
	uint at = texel_of(entry.x, k);
	float4 t0 = g_texels[at], t1 = g_texels[at + 1], t2 = g_texels[at + 2], t3 = g_texels[at + 3];
	float4 e0 = g_scene[2 * entry.y], e1 = g_scene[2 * entry.y + 1];
	uint channels = asuint(e0.w);
	uint out_at = entry.z + k;
	if (asuint(t2.w) == 0u) {
		// A texel that no triangle reads.
		for (uint c = 0; c < channels; ++c)
			g_out[out_at + c * 64u] = 0u;
		return;
	}
	float estimate = g_estimates[pair];
	float texel_total = g_totals[(entry.x - g_tile_base) * 64u + k] + keep_buffers(pair);
	float share = texel_total > 0.0f ? (float)g_samples * estimate / texel_total : 0.0f;
	uint samples = !(estimate > 0.0f) ? 0u : share > (float)g_min_samples ? (uint)round(share) : g_min_samples;
	float3 sum = float3(0.0f, 0.0f, 0.0f);
	uint rays = 0;
	if (samples > 0u) {
		float3 p = t0.xyz, front = t1.xyz, normal = t2.xyz, smooth_offset = t3.xyz;
		// The emitter's own floor is larger when its points are further apart than usual.
		float floor_squared = max(t0.w, e1.y);
		uint shown = asuint(t1.w) | asuint(e1.x);
		uint points = asuint(t3.w);
		float spread = texel_spread(at, points, p);
		uint turn = points > 0u ? hash(pair_seed(r, k)) % points : 0u;

		// The cut, as the estimate builds it.
		uint cut_index[CUT_SIZE];
		float cut_importance[CUT_SIZE];
		uint cut_count = 0;
		float cut_total = 0.0f;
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
				for (uint i = 0; i < count; ++i) {
					uint pt = g_tree_points[first + i];
					float importance = point_importance(pt, p, normal, floor_squared, spread);
					if (importance > 0.0f) {
						cut_index[cut_count] = pt | CUT_POINT;
						cut_importance[cut_count++] = importance;
						cut_total += importance;
					}
				}
			} else if (depth == ESTIMATE_DEPTH) {
				float importance = node_importance(node, p, normal, floor_squared, spread);
				if (importance > 0.0f) {
					cut_index[cut_count] = node;
					cut_importance[cut_count++] = importance;
					cut_total += importance;
				}
			} else {
				stack[top] = first;
				depth_of[top++] = depth + 1;
				stack[top] = first + 1;
				depth_of[top++] = depth + 1;
			}
		}

		for (uint s = 0; s < samples && cut_count > 0u; ++s) {
			float3 q = points > 0u ? texel_point(at, (s + turn) % points) : p;
			// Stratified: sample s of n takes u in [s / n, (s + 1) / n).
			float u = ((float)s + random01(pair_seed(r, k), s)) / (float)samples;
			float target = u * cut_total;
			uint i = 0;
			while (i + 1 < cut_count && target >= cut_importance[i]) {
				target -= cut_importance[i];
				++i;
			}
			float chance = cut_importance[i] / cut_total;
			uint pt;
			float factor;
			if (cut_index[i] & CUT_POINT) {
				pt = cut_index[i] & ~CUT_POINT;
				factor = 1.0f / chance;
			} else {
				// Down the tree: each child in proportion to its importance,
				// with what is left of u.
				float v = target / cut_importance[i];
				v = v < 0.0f ? 0.0f : below_one(v);
				uint node = cut_index[i];
				bool dead = false;
				while (node_count(node) == 0u) {
					uint child = node_first(node);
					float a = node_importance(child, q, normal, floor_squared, 0.0f);
					float b = node_importance(child + 1, q, normal, floor_squared, 0.0f);
					if (!(a + b > 0.0f)) {
						dead = true;
						break;
					}
					float left = a / (a + b);
					if (v < left) {
						v = below_one(v / left);
						chance *= left;
						node = child;
					} else {
						v = below_one((v - left) / (1.0f - left));
						chance *= 1.0f - left;
						node = child + 1;
					}
				}
				if (dead)
					continue;
				// One of the leaf's points, in proportion to its importance.
				uint first = node_first(node), count = node_count(node);
				float importance[LEAF_POINTS];
				float leaf_total = 0.0f;
				for (uint j = 0; j < count; ++j) {
					importance[j] = point_importance(g_tree_points[first + j], q, normal, floor_squared, 0.0f);
					leaf_total += importance[j];
				}
				if (!(leaf_total > 0.0f))
					continue;
				float pick = v * leaf_total;
				uint j = 0;
				while (j + 1 < count && (importance[j] <= 0.0f || pick >= importance[j])) {
					pick -= importance[j];
					++j;
				}
				if (!(importance[j] > 0.0f))
					continue;
				factor = leaf_total / (chance * importance[j]);
				pt = g_tree_points[first + j];
			}
			float g = transfer(q, front, normal, smooth_offset, pt, shown, floor_squared, rays);
			if (!(g > 0.0f))
				continue;
			// When u is 0 (about once in 16 million samples), the walk can
			// pick a point with a tiny importance, and chance * importance
			// becomes 0, so factor is infinite. g is about as small as the
			// importance, so the sample would only bring about as much
			// light as the others. Leave it out, so the light stays finite.
			if (!(factor * g <= 3.402823466e38f))
				continue;
			sum += g_scene[g_points_at + 3 * pt + 2].xyz * factor * g;
		}
		sum /= (float)samples;
	}
	for (uint c = 0; c < channels; ++c)
		g_out[out_at + c * 64u] = asuint(sum[c]);
	if (rays > 0u)
		InterlockedAdd(g_out[g_rays_at], rays);
}
