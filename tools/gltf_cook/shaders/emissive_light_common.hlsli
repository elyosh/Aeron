// The light step of the emissive light bake (emissive_light_gpu_bake.c): the
// light that each emitter that reaches a tile gives each texel of the tile.
// Each texel takes about g_samples samples, split between the emitters in
// proportion to the light that each one is estimated to give it, and each
// emitter that can light the texel gets at least g_min_samples. A sample picks a point of the
// emitter with the emitter's light tree (emissive_light_tree.h), in
// proportion to the light that the point can give the texel, and casts a
// shadow ray to it. Each thread handles one pair: an entry (a tile and an
// emitter that reaches it) and one texel of the tile. The pairs come in
// batches of tiles.
//
// A texel can have points over its area (EmissiveGpuTexel.points in
// emissive_light_gpu_bake.h). Its samples then start from its points in
// turn. Its estimate and its cut are made from its centre, with bounds that
// hold for all its points, so that a light that only some of its points can
// see still gets samples. Below the cut, each sample walks the tree from its
// own point.
//
// The shaders that define OMNI (emissive_light_*_omni.comp.hlsl) are for
// texels that take light from every direction, as if each one were a small
// sphere: the cosine at the receiver is 1. The interior light bake finds the
// mean light at its grid points with them. The other shaders are compiled
// as before, so the cockpit bake gives the same result.

StructuredBuffer<float4> g_texels : register(t0, space0);  // 4 per texel of the batch's tiles
// The batch's entries: tile, emitter, first value in g_out, 0. Then each
// thread's pair, 4 per uint4: 64 * the entry's index in the batch + texel.
StructuredBuffer<uint4> g_entries : register(t1, space0);
StructuredBuffer<float4> g_scene : register(t2, space0);   // emitters, tree nodes, points
StructuredBuffer<uint> g_tree_points : register(t3, space0); // the trees' points, then each tile's first entry
StructuredBuffer<float4> g_bvh : register(t4, space0);     // nodes, triangles, masked triangles, alpha
StructuredBuffer<float> g_estimates : register(t5, space0); // per pair of the batch
StructuredBuffer<float> g_totals : register(t6, space0);    // per texel of the batch
StructuredBuffer<float4> g_points : register(t7, space0);  // POINTS per texel of the batch, when texels have points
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

#include "emissive_light_random.hlsli"
#include "emissive_light_trace.hlsli"

#define PI 3.14159265358979323846f
// Cycles' default shadow_terminator_geometry_offset (see transfer).
#define TERMINATOR_OFFSET 0.1f
// The cut is the tree ESTIMATE_DEPTH levels below its root, so it holds at
// most 2^4 nodes, or the points of as many leaves.
#define ESTIMATE_DEPTH 4
#define CUT_SIZE 128
// Set in an index of a cut when it is a point, not a node.
#define CUT_POINT 0x80000000u
// The most points of a leaf: LEAF_POINTS of emissive_light_tree.c.
#define LEAF_POINTS 8
#define ONE_BELOW 0.99999994f
// The most points of a texel: EMISSIVE_GPU_TEXEL_POINTS.
#define POINTS 16u

// Metal drops the buffers that a shader doesn't use, which would move the
// bindings of the others. g_never is never 12345, so this does nothing.
float keep_buffers(uint i) {
	if (g_never != 12345u)
		return 0.0f;
	return g_texels[i].x + (float)g_entries[i].x + g_scene[i].x + (float)g_tree_points[i] + g_bvh[i].x +
		   g_estimates[i] + g_totals[i] + g_points[i].x;
}

float below_one(float u) { return u < 1.0f ? u : ONE_BELOW; }

float sin_from_cos(float c) { return sqrt(max(0.0f, 1.0f - c * c)); }

// Returns the largest cosine of an angle within b of the angle whose cosine
// is c, b given by its cosine and sine: cos(max(0, angle - b)).
float widen(float c, float cos_b, float sin_b) { return c > cos_b ? 1.0f : c * cos_b + sin_from_cos(c) * sin_b; }

// Returns whether every point of a node faces away from every receiver
// within `spread` of p: whether no point can light them. w is p minus the
// node's centre, and `longest` is at least the distance from such a
// receiver to any point of the node. The node's normals are within the cone
// of `axis` and cos_spread, and its points reach axis_min behind its centre
// along the axis.
//
// For a receiver q, a point x and its normal m, at an angle of at most a
// from the axis: dot(q - x, axis) is at most h = dot(w, axis) + spread -
// axis_min, and when h <= 0, dot(q - x, m) is at most h cos(a) + |q - x|
// sin(a), so at most h cos_spread + longest sin_spread. When that is 0 or
// less, x faces away from q. The test needs cos_spread > 0.
bool faces_away(float3 w, float longest, float3 axis, float cos_spread, float axis_min, float spread) {
	if (!(cos_spread > 0.0f))
		return false;
	float h = dot(w, axis) + spread - axis_min;
	if (h > 0.0f)
		return false;
	return !(h * cos_spread + longest * sin_from_cos(cos_spread) > 0.0f);
}

// Returns how much light tree node n can give the receiver at p with normal
// `normal`: its weight, over the squared distance to its centre (at least
// its radius, squared, and floor_squared), times bounds of the cosines at
// both ends. The bounds are 0 only when every point of the node faces away
// from the receiver, or is behind it.
//
// b is the half-angle of the cone of directions from the receiver to the
// node's sphere. A cosine bound is cos(max(0, angle - b)): 1 when the angle
// is at most b, which skips the sines.
//
// The bounds also hold for every receiver within `spread` of p, with the
// same normal: the cone is the one of the node's sphere grown by `spread`.
// With a spread of 0, they are the bounds at p.
//
// The importance is 0 when every point of the node faces away from the
// receiver, which faces_away tests. The cosine bounds can't show that near
// the node: inside the grown sphere they don't hold, and the importance is
// the node's weight over its radius squared; just outside it, the cone of
// directions to the sphere is so wide that they are about 1. Without the
// test, a small lamp on a surface gets most of the samples of the texels
// around it, though it gives them no light.
//
// A node is 3 float4: centre, radius; axis, cos_spread; axis_min, weight,
// first, count.
float node_importance(uint n, float3 p, float3 normal, float floor_squared, float spread) {
	float4 n0 = g_scene[g_nodes_at + 3 * n], n1 = g_scene[g_nodes_at + 3 * n + 1], n2 = g_scene[g_nodes_at + 3 * n + 2];
	float3 w = p - n0.xyz;
	float d2 = dot(w, w);
	float radius = n0.w, radius_squared = radius * radius;
	float distance_squared = max(max(d2, radius_squared), floor_squared);
	float weight = n2.y;
	float reach = radius + spread;
	float cos_spread = n1.w;
	float distance = sqrt(d2);
	if (faces_away(w, distance + reach, n1.xyz, cos_spread, n2.x, spread))
		return 0.0f;
	if (!(d2 > reach * reach))
		return weight / distance_squared;
	float inverse = 1.0f / distance;
	w *= inverse;
	float sin_b = reach * inverse, cos_b = sin_from_cos(sin_b);
	float emitted = 1.0f;
	if (cos_spread > -1.0f) {
		float cos_w = dot(n1.xyz, w);
		if (!(cos_w > cos_spread)) {
			float sin_spread = sin_from_cos(cos_spread);
			float sin_w = sin_from_cos(cos_w);
			float cos_x = cos_w * cos_spread + sin_w * sin_spread;
			float sin_x = sin_w * cos_spread - cos_w * sin_spread;
			emitted = cos_x > cos_b ? 1.0f : cos_x * cos_b + sin_x * sin_b;
			if (!(emitted > 0.0f))
				return 0.0f;
		}
	}
#ifdef OMNI
	return weight * emitted / distance_squared;
#else
	float cos_i = -dot(normal, w);
	float received = 1.0f;
	if (!(cos_i > cos_b)) {
		received = cos_i * cos_b + sin_from_cos(cos_i) * sin_b;
		if (!(received > 0.0f))
			return 0.0f;
	}
	return weight * emitted * received / distance_squared;
#endif
}

// Returns the light that point x gives the receiver, without what may be in
// the way, up to a constant: the terms of transfer. With a spread, it is a
// bound for every receiver within `spread` of p, with the same normal: each
// cosine is widened by the half-angle of the cone of directions from x to
// the sphere of radius `spread` around p. A point is 3 float4: position,
// weight; normal, two_sided; value.
float point_importance(uint x, float3 p, float3 normal, float floor_squared, float spread) {
	float4 x0 = g_scene[g_points_at + 3 * x], x1 = g_scene[g_points_at + 3 * x + 1];
	float3 w = x0.xyz - p;
	float d2 = dot(w, w);
	if (spread > 0.0f) {
		if (!(d2 > spread * spread))
			return x0.w / max(d2, floor_squared);
		float inverse = 1.0f / sqrt(d2);
		w *= inverse;
		float sin_b = spread * inverse, cos_b = sin_from_cos(sin_b);
		float cos_x = -dot(w, x1.xyz);
		cos_x = widen(asuint(x1.w) != 0u ? abs(cos_x) : cos_x, cos_b, sin_b);
		if (!(cos_x > 0.0f))
			return 0.0f;
#ifdef OMNI
		return x0.w * cos_x / max(d2, floor_squared);
#else
		float cos_r = widen(dot(w, normal), cos_b, sin_b);
		if (!(cos_r > 0.0f))
			return 0.0f;
		return x0.w * cos_x * cos_r / max(d2, floor_squared);
#endif
	}
	if (!(d2 > 0.0f))
		return 0.0f;
	w /= sqrt(d2);
	float cos_x = -dot(w, x1.xyz);
	cos_x = asuint(x1.w) != 0u ? abs(cos_x) : cos_x;
#ifdef OMNI
	if (!(cos_x > 0.0f))
		return 0.0f;
	return x0.w * cos_x / max(d2, floor_squared);
#else
	float cos_r = dot(w, normal);
	if (!(cos_x > 0.0f) || !(cos_r > 0.0f))
		return 0.0f;
	return x0.w * cos_x * cos_r / max(d2, floor_squared);
#endif
}

uint node_first(uint n) { return asuint(g_scene[g_nodes_at + 3 * n + 2].z); }
uint node_count(uint n) { return asuint(g_scene[g_nodes_at + 3 * n + 2].w); }

// Returns the light that point x of an emitter gives the receiver at
// `surface`, for a unit of x's value: cos at x * cos at the receiver /
// (pi * d^2), with d^2 at least floor_squared. Zero when either side faces
// away, or when something is in the way. `front` is the receiver's
// triangle's front face, `shading` its normal there, and `smooth_offset` its
// offset to the smooth surface there. `rays` counts the transfers that pass the cosine tests.
//
// The shadow ray starts as in Cycles (shadow_ray_offset). On a low-poly
// curved surface, the neighbouring triangles would shadow the light that
// the smooth normal receives at grazing angles, and each triangle would
// show as a band. So when the light is within about TERMINATOR_OFFSET (a
// cosine) of grazing the shading normal or the triangle, or behind the
// triangle, the ray starts on the smooth surface instead. A ray toward the
// front of the triangle can't hit that triangle: Cycles leaves it out of
// the ray's tests, and here the ray starts a little in front of it
// (lift_at). The ray stops as far before the emitter's point, so that it
// doesn't hit the emitter's triangle. A ray toward the back of the triangle
// can hit it.
//
// With OMNI, the cosine at the receiver is 1, and the shadow ray starts at
// the receiver's point.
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
#ifdef OMNI
	if (!(cos_x > 0.0f))
		return 0.0f;
	++rays;
	float end_lift = lift_at(x0.xyz);
	if (d > 2.0f * end_lift && occluded(surface, w, d - end_lift, shown))
		return 0.0f;
	return cos_x / (PI * (d2 > floor_squared ? d2 : floor_squared));
#else
	float cos_receiver = dot(w, shading);
	if (!(cos_x > 0.0f) || !(cos_receiver > 0.0f))
		return 0.0f;
	++rays;
	float facing = dot(w, front);
	float amount = cos_receiver < TERMINATOR_OFFSET ? saturate(2.0f - (facing + cos_receiver) / TERMINATOR_OFFSET)
													: saturate(1.0f - facing / TERMINATOR_OFFSET);
	float3 origin = surface + amount * smooth_offset;
	float lift = lift_at(origin);
	if (facing > 0.0f)
		origin += lift * front;
	else if (!(amount * dot(smooth_offset, front) > lift))
		return 0.0f;
	float3 ray = x0.xyz - origin;
	float length = sqrt(dot(ray, ray));
	ray /= length;
	float end_lift = lift_at(x0.xyz);
	if (length > 2.0f * end_lift && occluded(origin, ray, length - end_lift, shown))
		return 0.0f;
	return cos_x * cos_receiver / (PI * (d2 > floor_squared ? d2 : floor_squared));
#endif
}

// The seed of the random numbers of entry r and texel k.
uint pair_seed(uint r, uint k) { return r * 64u + k; }

// The pair of thread `id`: entry r and texel k of its tile, and the pair's
// index in the batch, 64 * (r - g_entry_base) + k. The GPU runs the threads
// of a group in step, so a thread without work waits for the others. The
// pairs after g_entries' entries put the pairs with work in the same
// groups: first the pairs whose texel a triangle reads, emitter by emitter,
// then the others.
bool pair_of(uint3 id, out uint pair, out uint r, out uint k) {
	uint thread = id.x + id.y * g_stride;
	pair = 0u;
	r = 0u;
	k = 0u;
	if (thread >= g_entry_count * 64u)
		return false;
	pair = g_entries[g_entry_count + thread / 4u][thread % 4u];
	r = g_entry_base + pair / 64u;
	k = pair % 64u;
	return true;
}

// The texel of a pair: 4 float4 of position, floor_squared; front, receiver
// part bit; normal, owned; smooth offset, number of points.
uint texel_of(uint tile, uint k) { return 4u * ((tile - g_tile_base) * 64u + k); }

// Point j of the texel at `at` (texel_of).
float3 texel_point(uint at, uint j) { return g_points[at / 4u * POINTS + j].xyz; }

// The largest distance from p to the n points of the texel at `at`.
float texel_spread(uint at, uint n, float3 p) {
	float most = 0.0f;
	for (uint j = 0; j < n; ++j) {
		float3 d = texel_point(at, j) - p;
		most = max(most, dot(d, d));
	}
	return sqrt(most);
}

