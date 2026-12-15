// Makes the rays that the bounce and the sky visibility cast from the
// lightmap's texels (emissive_light_gpu_bounce.c). A texel can have points
// over its area. Its rays then start from these points in turn. Each
// dispatch handles a batch of tiles.

// Each texel takes 4 elements, an EmissiveGpuTexel (emissive_light_gpu_bake.h).
StructuredBuffer<float4> g_texels : register(t0, space0);
// emissive_light_trace.hlsli describes the BVH.
StructuredBuffer<float4> g_bvh : register(t1, space0);
// Each texel takes POINTS elements. The buffer is empty when texels have no points.
StructuredBuffer<float4> g_points : register(t2, space0);

cbuffer Params : register(b0, space2) {
	// The batch starts at this texel, counted as tile * 64 + texel of the tile.
	uint g_texel_base;
	uint g_texel_count;
	// The lightmap has this size in texels.
	uint g_width, g_height;
	// The triangles, the masked triangles and the alpha bytes start at these
	// elements of g_bvh.
	uint g_tris_at, g_masked_at, g_alpha_at;
	// A row of the dispatch has this many threads.
	uint g_stride;
	// The shader adds the number of rays that it casts to g_out[g_rays_at].
	uint g_rays_at;
	// Each pass of the bounce casts different rays.
	uint g_pass;
	uint g_pad1, g_pad2;
};

#include "emissive_light_random.hlsli"
#include "emissive_light_trace.hlsli"

#define PI 3.14159265358979323846f
// This must match EMISSIVE_GPU_TEXEL_POINTS.
#define POINTS 16u
// Cockpits and hangars are smaller than this, but some ships are longer.
// Their rays miss the surfaces beyond this length, which change the result
// very little.
#define RAY_LENGTH 1000.0f

// Makes ray number `ray` of a texel of the batch. The two numbers of `u`, from
// 0 to 1, choose its direction, with a cosine distribution around the texel's
// normal. Returns false for a ray that must not be cast, because it points
// below the texel's triangle or because no triangle reads the texel.
bool texel_ray(uint texel, uint ray, float2 u, out float3 origin, out float3 direction, out uint shown) {
	float4 t0 = g_texels[4u * texel], t1 = g_texels[4u * texel + 1u], t2 = g_texels[4u * texel + 2u];
	uint points = asuint(g_texels[4u * texel + 3u].w);
	float3 front = t1.xyz, normal = t2.xyz;
	float3 p = points > 0u ? g_points[texel * POINTS + (ray + hash(g_texel_base + texel)) % points].xyz : t0.xyz;
	float3 axis = abs(normal.x) < 0.9f ? float3(1.0f, 0.0f, 0.0f) : float3(0.0f, 1.0f, 0.0f);
	float3 a = normalize(cross(normal, axis));
	float3 b = cross(normal, a);
	float phi = 2.0f * PI * u.x, radius = sqrt(u.y);
	direction = radius * (cos(phi) * a + sin(phi) * b) + sqrt(1.0f - u.y) * normal;
	origin = p + lift_at(p) * front;
	shown = asuint(t1.w);
	return asuint(t2.w) != 0u && dot(direction, front) > 0.0f;
}
