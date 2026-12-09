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
// The shaders that define OMNI (emissive_light_*_omni.comp.hlsl) are for
// texels that take light from every direction, as if each one were a small
// sphere: the cosine at the receiver is 1. The interior light bake finds the
// mean light at its grid points with them. The other shaders are compiled
// as before, so the cockpit bake gives the same result.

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

#include "emissive_light_random.hlsli"
#include "emissive_light_trace.hlsli"

#define PI 3.14159265358979323846f
#define LIFT 0.00005f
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

// Metal drops the buffers that a shader doesn't use, which would move the
// bindings of the others. g_never is never 12345, so this does nothing.
float keep_buffers(uint i) {
	if (g_never != 12345u)
		return 0.0f;
	return g_texels[i].x + (float)g_entries[i].x + g_scene[i].x + (float)g_tree_points[i] + g_bvh[i].x +
		   g_estimates[i] + g_totals[i];
}

float below_one(float u) { return u < 1.0f ? u : ONE_BELOW; }

float sin_from_cos(float c) { return sqrt(max(0.0f, 1.0f - c * c)); }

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
// A node is 3 float4: centre, radius; axis, cos_spread; sin_spread, weight,
// first, count.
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
// the way, up to a constant: the terms of transfer. A point is 3 float4:
// position, weight; normal, two_sided; value.
float point_importance(uint x, float3 p, float3 normal, float floor_squared) {
	float4 x0 = g_scene[g_points_at + 3 * x], x1 = g_scene[g_points_at + 3 * x + 1];
	float3 w = x0.xyz - p;
	float d2 = dot(w, w);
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
// the ray's tests, and here the ray starts LIFT in front of it. A ray
// toward the back of the triangle can hit it.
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
	if (d > 2.0f * LIFT && occluded(surface, w, d - LIFT, shown))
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
#endif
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

