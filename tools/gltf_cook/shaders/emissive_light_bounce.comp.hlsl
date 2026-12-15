// Casts the rays of the emissive light's bounce (emissive_light_gpu_bounce.c).
// Each thread casts one ray. When the ray hits the front of a surface with
// texels, the output is the lightmap texel there, as y * width + x.
// Otherwise it is NONE. gather_tile in emissive_light_lightmap.c adds up the
// light of these texels.

#include "emissive_light_texel_rays.hlsli"

// Each triangle takes 3 elements, as AeronFlightEmissiveLight.corner_uvs.
StructuredBuffer<uint> g_corner_uvs : register(t3, space0);
RWStructuredBuffer<uint> g_out : register(u0, space1);

// This must match EMISSIVE_BOUNCE_RAYS.
#define BOUNCE_RAYS 64u
#define NONE 0xFFFFFFFFu
#define NO_UV 0xFFFFFFFFu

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
	if (texel < g_texel_count) {
		uint result = NONE;
		uint sample = 2u * (ray + g_pass * BOUNCE_RAYS);
		float2 u = float2(random01(g_texel_base + texel, sample), random01(g_texel_base + texel, sample + 1u));
		float3 origin, direction;
		uint shown;
		if (texel_ray(texel, ray, u, origin, direction, shown)) {
			InterlockedAdd(g_group_rays, 1u);
			uint record;
			float2 weights;
			if (closest(origin, direction, RAY_LENGTH, shown, record, weights)) {
				float4 ab = g_bvh[g_tris_at + 3u * record + 1u], ac = g_bvh[g_tris_at + 3u * record + 2u];
				uint flags = asuint(g_bvh[g_tris_at + 3u * record].w);
				float3 hit_front = cross(ab.xyz, ac.xyz) * ((flags & FLAG_FLIPPED) != 0u ? -1.0f : 1.0f);
				if (dot(direction, hit_front) < 0.0f)
					result = hit_texel(asuint(ac.w), weights.x, weights.y);
			}
		}
		g_out[pair] = result;
	}
	GroupMemoryBarrierWithGroupSync();
	if (index == 0u && g_group_rays != 0u)
		InterlockedAdd(g_out[g_rays_at], g_group_rays);
}
