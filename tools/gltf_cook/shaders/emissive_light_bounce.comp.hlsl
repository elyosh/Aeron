// The rays of the emissive light's bounce (emissive_light_gpu_bounce.c).
// Each texel casts BOUNCE_RAYS rays, spread by the cosine around its normal,
// and each thread casts one of them. gather_tile in
// emissive_light_lightmap.c adds up the light that they find, and the share
// of the rays that leave the model. A ray gives the lightmap texel that holds
// the front face that it hits, as y * width + x. Otherwise it gives SKY when
// it hits nothing, BELOW when it points below the texel's triangle, and NONE
// when it hits the back of a triangle or a triangle without texels
// (EMISSIVE_BOUNCE_* in emissive_light_gpu_bounce.h). The rays of a texel
// with points over its area start from its points in turn. The texels come
// in batches of tiles.

StructuredBuffer<float4> g_texels : register(t0, space0);  // 4 per texel of the batch, as the light step's
StructuredBuffer<uint> g_corner_uvs : register(t1, space0); // the block's corner UVs, 3 per triangle
StructuredBuffer<float4> g_bvh : register(t2, space0);     // nodes, triangles, masked triangles, alpha
StructuredBuffer<float4> g_points : register(t3, space0);  // POINTS per texel of the batch, when texels have points
RWStructuredBuffer<uint> g_out : register(u0, space1);

cbuffer Params : register(b0, space2) {
	uint g_texel_base;  // the batch's first texel, as tile * 64 + texel of the tile
	uint g_texel_count; // the batch's texels
	uint g_width;       // the lightmap's
	uint g_height;
	uint g_tris_at;     // where the triangles start in g_bvh
	uint g_masked_at;   // where the masked triangles start in g_bvh
	uint g_alpha_at;    // where the alpha bytes start in g_bvh
	uint g_stride;      // threads per row of the dispatch
	uint g_rays_at;     // the ray counter in g_out
	uint g_pass;        // the bounce's pass: each pass casts other rays
	uint g_pad1, g_pad2;
};

#include "emissive_light_random.hlsli"
#include "emissive_light_trace.hlsli"

#define PI 3.14159265358979323846f
#define LIFT 0.00005f
#define BOUNCE_RAYS 64u
// The most points of a texel: EMISSIVE_GPU_TEXEL_POINTS.
#define POINTS 16u
#define NONE 0xFFFFFFFFu
#define SKY 0xFFFFFFFEu
#define BELOW 0xFFFFFFFDu
#define NO_UV 0xFFFFFFFFu
// Farther than any surface of a cockpit or a hangar. A ship can be longer:
// its rays then miss the surfaces beyond this, which give very little light.
#define BOUNCE_LENGTH 1000.0f

groupshared uint g_group_rays;

// Returns the lightmap texel at corner weights wb and wc of the model's
// triangle t, or NONE when the triangle has no texels.
uint hit_texel(uint t, float wb, float wc) {
	uint uv0 = g_corner_uvs[3 * t], uv1 = g_corner_uvs[3 * t + 1], uv2 = g_corner_uvs[3 * t + 2];
	if (uv0 == NO_UV)
		return NONE;
	float wa = 1.0f - wb - wc;
	float u = wa * (float)(uv0 & 0xFFFFu) + wb * (float)(uv1 & 0xFFFFu) + wc * (float)(uv2 & 0xFFFFu);
	float v = wa * (float)(uv0 >> 16) + wb * (float)(uv1 >> 16) + wc * (float)(uv2 >> 16);
	uint x = (uint)clamp((int)floor(u / 65535.0f * (float)g_width), 0, (int)g_width - 1);
	uint y = (uint)clamp((int)floor(v / 65535.0f * (float)g_height), 0, (int)g_height - 1);
	return y * g_width + x;
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	if (index == 0u)
		g_group_rays = 0u;
	GroupMemoryBarrierWithGroupSync();
	uint pair = id.x + id.y * g_stride;
	uint texel = pair / BOUNCE_RAYS, ray = pair % BOUNCE_RAYS;
	uint result = BELOW;
	if (texel < g_texel_count) {
		float4 t0 = g_texels[4u * texel], t1 = g_texels[4u * texel + 1u], t2 = g_texels[4u * texel + 2u];
		uint points = asuint(g_texels[4u * texel + 3u].w);
		float3 front = t1.xyz, normal = t2.xyz;
		float3 p = points > 0u
					   ? g_points[texel * POINTS + (ray + hash(g_texel_base + texel)) % points].xyz
					   : t0.xyz;
		uint sample = 2u * (ray + g_pass * BOUNCE_RAYS);
		float u1 = random01(g_texel_base + texel, sample), u2 = random01(g_texel_base + texel, sample + 1u);
		float3 axis = abs(normal.x) < 0.9f ? float3(1.0f, 0.0f, 0.0f) : float3(0.0f, 1.0f, 0.0f);
		float3 a = normalize(cross(normal, axis));
		float3 b = cross(normal, a);
		float phi = 2.0f * PI * u1, radius = sqrt(u2);
		float3 direction = radius * (cos(phi) * a + sin(phi) * b) + sqrt(1.0f - u2) * normal;
		if (asuint(t2.w) != 0u && dot(direction, front) > 0.0f) {
			InterlockedAdd(g_group_rays, 1u);
			uint record;
			float2 weights;
			result = SKY;
			if (closest(p + LIFT * front, direction, BOUNCE_LENGTH, asuint(t1.w), record, weights)) {
				float4 ab = g_bvh[g_tris_at + 3u * record + 1u], ac = g_bvh[g_tris_at + 3u * record + 2u];
				uint flags = asuint(g_bvh[g_tris_at + 3u * record].w);
				float3 hit_front = cross(ab.xyz, ac.xyz) * ((flags & FLAG_FLIPPED) != 0u ? -1.0f : 1.0f);
				result = dot(direction, hit_front) < 0.0f ? hit_texel(asuint(ac.w), weights.x, weights.y) : NONE;
			}
		}
		g_out[pair] = result;
	}
	GroupMemoryBarrierWithGroupSync();
	if (index == 0u && g_group_rays != 0u)
		InterlockedAdd(g_out[g_rays_at], g_group_rays);
}
