// The closest hits of given rays (emissive_light_gpu_rays.c), as
// emissive_trace_closest finds them. Each thread traces one ray. The
// interior light bake traces the rays of its grid points and probes with
// it. A hit gives the triangle's index in the model, with BACK set when the
// ray hits its back face, the weights of its second and third corners, and
// the distance. A ray that hits nothing gives NO_HIT.

StructuredBuffer<float4> g_rays : register(t0, space0); // 2 per ray: the origin and the length, the direction
StructuredBuffer<float4> g_bvh : register(t1, space0);  // nodes, triangles, masked triangles, alpha
RWStructuredBuffer<uint4> g_out : register(u0, space1);

cbuffer Params : register(b0, space2) {
	uint g_ray_count; // the batch's rays
	uint g_shown;     // the optional parts that are shown, bit p for part p
	uint g_tris_at;   // where the triangles start in g_bvh
	uint g_masked_at; // where the masked triangles start in g_bvh
	uint g_alpha_at;  // where the alpha bytes start in g_bvh
	uint g_stride;    // threads per row of the dispatch
	uint g_pad0, g_pad1;
};

#include "emissive_light_trace.hlsli"

#define BACK 0x80000000u

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint ray = id.x + id.y * g_stride;
	if (ray >= g_ray_count)
		return;
	float4 origin = g_rays[2u * ray], direction = g_rays[2u * ray + 1u];
	uint record;
	float2 weights;
	float distance;
	uint4 result = uint4(NO_HIT, 0u, 0u, 0u);
	if (closest_hit(origin.xyz, direction.xyz, origin.w, g_shown, record, weights, distance)) {
		float4 ab = g_bvh[g_tris_at + 3u * record + 1u], ac = g_bvh[g_tris_at + 3u * record + 2u];
		uint flags = asuint(g_bvh[g_tris_at + 3u * record].w);
		float3 front = cross(ab.xyz, ac.xyz) * ((flags & FLAG_FLIPPED) != 0u ? -1.0f : 1.0f);
		uint side = dot(direction.xyz, front) < 0.0f ? 0u : BACK;
		result = uint4(asuint(ac.w) | side, asuint(weights.x), asuint(weights.y), asuint(distance));
	}
	g_out[ray] = result;
}
