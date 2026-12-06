// The light step of the emissive light bake on the GPU
// (emissive_light_gpu_bake.c). It does what bake_tile in
// emissive_light_lightmap.c does, with the same estimates, cuts, tree walk,
// transfer and shadow rays, except that its random numbers come from a hash
// and that each sample walks the tree on its own. Each thread handles one
// pair: an entry (a tile and an emitter that reaches it) and one texel of the
// tile. The pairs come in batches of tiles.

StructuredBuffer<float4> g_texels : register(t0, space0);  // 4 per texel of the batch's tiles
StructuredBuffer<uint4> g_entries : register(t1, space0);  // the batch's: tile, emitter, first value in g_out, 0
StructuredBuffer<float4> g_scene : register(t2, space0);   // emitters, tree nodes, points
StructuredBuffer<uint> g_tree_points : register(t3, space0); // the trees' points, then each tile's first entry
StructuredBuffer<float4> g_bvh : register(t4, space0);     // nodes, triangles, masked triangles, alpha
StructuredBuffer<float> g_estimates : register(t5, space0); // per pair of the batch
StructuredBuffer<float> g_totals : register(t6, space0);    // per texel of the batch
RWStructuredBuffer<uint> g_out : register(u0, space1);

cbuffer Params : register(b0, space2) {
	uint g_entry_base; // the batch's first entry
	uint g_entry_count;
	uint g_tile_base; // the batch's first tile
	uint g_tile_count;
	uint g_nodes_at; // where the tree nodes start in g_scene
	uint g_points_at;
	uint g_tris_at; // where the triangles start in g_bvh
	uint g_stride;  // threads per row of the dispatch
	uint g_samples;
	uint g_min_samples;
	uint g_never; // never 12345: see keep_buffers
	uint g_reach_at; // where the tiles' first entries start in g_tree_points
	uint g_pad;
	uint g_rays_at;   // the ray counter in g_out
	uint g_masked_at; // where the masked triangles start in g_bvh
	uint g_alpha_at;  // where the alpha bytes start in g_bvh
};

#define PI 3.14159265358979323846f
#define LIFT 0.00005f
#define TERMINATOR_OFFSET 0.1f
#define ESTIMATE_DEPTH 4
#define CUT_SIZE 128
#define CUT_POINT 0x80000000u
#define LEAF_POINTS 8
#define TRACE_STACK 64
#define KIND_MASKED 1u
#define NO_PART 0xFFu
#define ONE_BELOW 0.99999994f

// Metal drops the buffers that a shader doesn't use, which would move the
// bindings of the others. g_never is never 12345, so this does nothing.
float keep_buffers(uint i) {
	if (g_never != 12345u)
		return 0.0f;
	return g_texels[i].x + (float)g_entries[i].x + g_scene[i].x + (float)g_tree_points[i] + g_bvh[i].x +
		   g_estimates[i] + g_totals[i];
}

uint hash(uint x) {
	x ^= x >> 16;
	x *= 0x7feb352dU;
	x ^= x >> 15;
	x *= 0x846ca68bU;
	x ^= x >> 16;
	return x;
}

// A random number in [0, 1) for sample b of pair a.
float random01(uint a, uint b) { return (float)(hash(a ^ hash(b + 0x9E3779B9u)) >> 8) * (1.0f / 16777216.0f); }

float below_one(float u) { return u < 1.0f ? u : ONE_BELOW; }

float sin_from_cos(float c) { return sqrt(max(0.0f, 1.0f - c * c)); }

// Tree node n is 3 float4: centre, radius; axis, cos_spread; sin_spread,
// weight, first, count. See node_importance in emissive_light_tree.c.
float node_importance(uint n, float3 p, float3 normal, float floor_squared) {
	float4 n0 = g_scene[g_nodes_at + 3 * n], n1 = g_scene[g_nodes_at + 3 * n + 1], n2 = g_scene[g_nodes_at + 3 * n + 2];
	float3 w = p - n0.xyz;
	float d2 = dot(w, w);
	float radius = n0.w, radius_squared = radius * radius;
	float distance_squared = max(max(d2, radius_squared), floor_squared);
	float weight = n2.y;
	if (!(d2 > radius_squared))
		return weight / distance_squared;
	float inverse = 1.0f / sqrt(d2);
	w *= inverse;
	float sin_b = radius * inverse, cos_b = sin_from_cos(sin_b);
	float emitted = 1.0f;
	float cos_spread = n1.w, sin_spread = n2.x;
	if (cos_spread > -1.0f) {
		float cos_w = dot(n1.xyz, w);
		if (!(cos_w > cos_spread)) {
			float sin_w = sin_from_cos(cos_w);
			float cos_x = cos_w * cos_spread + sin_w * sin_spread;
			float sin_x = sin_w * cos_spread - cos_w * sin_spread;
			emitted = cos_x > cos_b ? 1.0f : cos_x * cos_b + sin_x * sin_b;
			if (!(emitted > 0.0f))
				return 0.0f;
		}
	}
	float cos_i = -dot(normal, w);
	float received = 1.0f;
	if (!(cos_i > cos_b)) {
		received = cos_i * cos_b + sin_from_cos(cos_i) * sin_b;
		if (!(received > 0.0f))
			return 0.0f;
	}
	return weight * emitted * received / distance_squared;
}

// Point x is 3 float4: position, weight; normal, two_sided; value.
float point_importance(uint x, float3 p, float3 normal, float floor_squared) {
	float4 x0 = g_scene[g_points_at + 3 * x], x1 = g_scene[g_points_at + 3 * x + 1];
	float3 w = x0.xyz - p;
	float d2 = dot(w, w);
	if (!(d2 > 0.0f))
		return 0.0f;
	w /= sqrt(d2);
	float cos_x = -dot(w, x1.xyz);
	cos_x = asuint(x1.w) != 0u ? abs(cos_x) : cos_x;
	float cos_r = dot(w, normal);
	if (!(cos_x > 0.0f) || !(cos_r > 0.0f))
		return 0.0f;
	return x0.w * cos_x * cos_r / max(d2, floor_squared);
}

uint node_first(uint n) { return asuint(g_scene[g_nodes_at + 3 * n + 2].z); }
uint node_count(uint n) { return asuint(g_scene[g_nodes_at + 3 * n + 2].w); }

// ---- Shadow rays ----------------------------------------------------------
//
// The BVH's nodes are 2 float4: min, first child or triangle; max, triangle
// count (0 for an inner node, whose children are next to each other). A
// triangle is 3 float4: a, kind | part << 8; b - a, its masked triangle;
// c - a, 0. A masked triangle is 4 float4: the corners' UVs; the base colour
// transform's offset and scale, the alpha factor and the alpha cutoff; and
// its alpha page: first byte, width, height. See emissive_trace_gpu_scene.

// The slab test of emissive_light_trace.c.
bool ray_box(uint node, float3 origin, float3 inverse, float length, out float enter) {
	float3 a = (g_bvh[2 * node].xyz - origin) * inverse;
	float3 b = (g_bvh[2 * node + 1].xyz - origin) * inverse;
	float3 lo = min(a, b);
	float3 hi = max(a, b) * 1.0000003576f;
	float near_ = max(max(lo.x, lo.y), max(lo.z, 0.0f));
	float far_ = min(min(hi.x, hi.y), min(hi.z, length));
	enter = near_;
	return near_ <= far_;
}

// masked_solid of emissive_light_trace.c: whether masked triangle m is solid
// where the ray meets it, at corner weights u and v.
bool masked_solid(uint m, float u, float v) {
	float4 uv01 = g_bvh[g_masked_at + 4 * m], uv2_offset = g_bvh[g_masked_at + 4 * m + 1];
	float4 scale_alpha = g_bvh[g_masked_at + 4 * m + 2], page = g_bvh[g_masked_at + 4 * m + 3];
	float alpha = scale_alpha.z;
	uint width = asuint(page.y), height = asuint(page.z);
	if (width != 0u) {
		float w = 1.0f - u - v;
		float s = w * uv01.x + u * uv01.z + v * uv2_offset.x;
		float t = w * uv01.y + u * uv01.w + v * uv2_offset.y;
		float ax = uv2_offset.z + (s - floor(s)) * scale_alpha.x;
		float ay = uv2_offset.w + (t - floor(t)) * scale_alpha.y;
		int tx = clamp((int)(ax * (float)width), 0, (int)width - 1);
		int ty = clamp((int)(ay * (float)height), 0, (int)height - 1);
		uint at = asuint(page.x) + (uint)ty * width + (uint)tx;
		uint word = asuint(g_bvh[g_alpha_at + at / 16u][(at / 4u) % 4u]);
		alpha *= (float)((word >> (8u * (at % 4u))) & 0xFFu) / 255.0f;
	}
	return !(alpha < scale_alpha.w);
}

// emissive_trace_occluded: whether the ray hits a triangle between 0 and
// `length`, both excluded.
bool occluded(float3 origin, float3 direction, float length, uint shown) {
	float3 inverse = 1.0f / direction;
	uint stack[TRACE_STACK];
	int depth = 0;
	float enter;
	if (ray_box(0, origin, inverse, length, enter))
		stack[depth++] = 0;
	while (depth > 0) {
		uint node = stack[--depth];
		float4 lo = g_bvh[2 * node], hi = g_bvh[2 * node + 1];
		uint first = asuint(lo.w), count = asuint(hi.w);
		if (count == 0) {
			// The nearer child goes on top, so that it is visited first.
			uint left = first, right = first + 1;
			float left_enter, right_enter;
			bool left_hit = ray_box(left, origin, inverse, length, left_enter);
			bool right_hit = ray_box(right, origin, inverse, length, right_enter);
			if (left_hit && right_hit) {
				bool left_first = left_enter <= right_enter;
				stack[depth++] = left_first ? right : left;
				stack[depth++] = left_first ? left : right;
			} else if (left_hit) {
				stack[depth++] = left;
			} else if (right_hit) {
				stack[depth++] = right;
			}
			continue;
		}
		for (uint k = first; k < first + count; ++k) {
			float4 t0 = g_bvh[g_tris_at + 3 * k];
			uint flags = asuint(t0.w);
			uint part = (flags >> 8) & 0xFFu;
			if (part != NO_PART && !(shown & (1u << part)))
				continue;
			float4 ab = g_bvh[g_tris_at + 3 * k + 1];
			float3 ac = g_bvh[g_tris_at + 3 * k + 2].xyz;
			// Möller-Trumbore, both faces, as ray_triangle.
			float3 pv = cross(direction, ac);
			float determinant = dot(ab.xyz, pv);
			if (abs(determinant) < 1e-20f)
				continue;
			float3 from_a = origin - t0.xyz;
			float wb = dot(from_a, pv) / determinant;
			if (wb < 0.0f || wb > 1.0f)
				continue;
			float3 q = cross(from_a, ab.xyz);
			float wc = dot(direction, q) / determinant;
			if (wc < 0.0f || wb + wc > 1.0f)
				continue;
			float distance = dot(ac, q) / determinant;
			if (!(distance > 0.0f) || !(distance < length))
				continue;
			if ((flags & 0xFFu) == KIND_MASKED && !masked_solid(asuint(ab.w), wb, wc))
				continue;
			return true;
		}
	}
	return false;
}

// transfer of emissive_light_lightmap.c: the light that point x gives the
// receiver, with its shadow ray. `rays` counts the transfers that pass the
// cosine tests, as the CPU bake counts them.
float transfer(float3 surface, float3 front, float3 shading, float3 smooth_offset, uint x, uint shown,
			   float floor_squared, inout uint rays) {
	float4 x0 = g_scene[g_points_at + 3 * x], x1 = g_scene[g_points_at + 3 * x + 1];
	float3 w = x0.xyz - surface;
	float d2 = dot(w, w);
	if (!(d2 > 0.0f))
		return 0.0f;
	float d = sqrt(d2);
	w /= d;
	float cos_x = -dot(w, x1.xyz);
	cos_x = asuint(x1.w) != 0u ? abs(cos_x) : cos_x;
	float cos_receiver = dot(w, shading);
	if (!(cos_x > 0.0f) || !(cos_receiver > 0.0f))
		return 0.0f;
	++rays;
	float facing = dot(w, front);
	float amount = cos_receiver < TERMINATOR_OFFSET ? saturate(2.0f - (facing + cos_receiver) / TERMINATOR_OFFSET)
													: saturate(1.0f - facing / TERMINATOR_OFFSET);
	float3 origin = surface + amount * smooth_offset;
	if (facing > 0.0f)
		origin += LIFT * front;
	else if (!(amount * dot(smooth_offset, front) > LIFT))
		return 0.0f;
	float3 ray = x0.xyz - origin;
	float length = sqrt(dot(ray, ray));
	ray /= length;
	if (length > 2.0f * LIFT && occluded(origin, ray, length - LIFT, shown))
		return 0.0f;
	return cos_x * cos_receiver / (PI * (d2 > floor_squared ? d2 : floor_squared));
}

// The pair of thread `id`: entry r and texel k of its tile.
bool pair_of(uint3 id, out uint pair, out uint r, out uint k) {
	pair = id.x + id.y * g_stride;
	r = g_entry_base + pair / 64u;
	k = pair % 64u;
	return pair < g_entry_count * 64u;
}

// The texel of a pair: 4 float4 of position, floor_squared; front, receiver
// part bit; normal, owned; smooth offset, 0.
uint texel_of(uint tile, uint k) { return 4u * ((tile - g_tile_base) * 64u + k); }

