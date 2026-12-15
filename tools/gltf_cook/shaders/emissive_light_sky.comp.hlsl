// Casts the rays that find the sky visibility (emissive_light_gpu_bounce.c).
// Each thread casts one ray. For each texel, the output holds the number of
// rays that leave the model in the high 16 bits, and the number of rays cast
// in the low 16 bits.
//
// The directions follow the R2 sequence, which covers the hemisphere more
// evenly than random numbers and so gives less noise. Each texel shifts the
// sequence by a random amount. Without this, neighbouring texels would have
// similar errors, and the denoiser could not tell them from real shading.

#include "emissive_light_texel_rays.hlsli"

RWStructuredBuffer<uint> g_out : register(u0, space1);

// This must match EMISSIVE_SKY_RAYS.
#define SKY_RAYS 1024u
// The R2 sequence steps by 1 / p and 1 / p^2, where p = 1.3247 is the real
// solution of p^3 = p + 1. These are the steps times 2^32, so that integer
// overflow keeps the fraction.
#define R2_X 3242174889u
#define R2_Y 2447445414u

groupshared uint g_group_rays;
groupshared uint g_group_open;

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	if (index == 0u) {
		g_group_rays = 0u;
		g_group_open = 0u;
	}
	GroupMemoryBarrierWithGroupSync();
	// SKY_RAYS is a multiple of 64, so all the threads of a group work on the
	// same texel.
	uint pair = id.x + id.y * g_stride;
	uint texel = pair / SKY_RAYS, ray = pair % SKY_RAYS;
	if (texel < g_texel_count) {
		uint seed = hash(g_texel_base + texel);
		uint2 steps = uint2(seed + ray * R2_X, hash(seed ^ 0x9E3779B9u) + ray * R2_Y);
		float2 u = (float2)(steps >> 8) * (1.0f / 16777216.0f);
		float3 origin, direction;
		uint shown;
		if (texel_ray(texel, ray, u, origin, direction, shown)) {
			InterlockedAdd(g_group_rays, 1u);
			if (!occluded(origin, direction, RAY_LENGTH, shown))
				InterlockedAdd(g_group_open, 1u);
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (index == 0u && g_group_rays != 0u) {
		InterlockedAdd(g_out[texel], (g_group_open << 16) + g_group_rays);
		InterlockedAdd(g_out[g_rays_at], g_group_rays);
	}
}
