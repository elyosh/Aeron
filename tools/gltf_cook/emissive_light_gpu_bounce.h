#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BOUNCE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BOUNCE_H

/* Casts the rays of the emissive light's bounce
 * (shaders/emissive_light_bounce.comp.hlsl) and of the sky visibility
 * (shaders/emissive_light_sky.comp.hlsl) on the GPU. The CPU adds up the
 * light that the bounce's rays find for a batch of tiles while the GPU
 * traces the next batch. */

#include "emissive_light_gpu.h"
#include "emissive_light_gpu_bake.h"
#include "emissive_light_trace.h"

#include <stdint.h>

/* Each pass of the bounce casts this many rays per texel. */
#define EMISSIVE_BOUNCE_RAYS 64u
/* The sky visibility casts this many rays per texel. With only 64, small
 * charts are visibly noisy in a cockpit: few of the rays reach the sky, and
 * the denoiser has few texels to work with. */
#define EMISSIVE_SKY_RAYS 1024u

/* Marks a ray that doesn't hit the front of a surface with texels. */
#define EMISSIVE_BOUNCE_NONE UINT32_MAX

/* Takes the hits of tiles [first, end): for each texel of each tile, what
 * its EMISSIVE_BOUNCE_RAYS rays hit, as a lightmap texel y * width + x or
 * EMISSIVE_BOUNCE_NONE. */
typedef void (*EmissiveGpuHitsFn)(void* context, uint32_t first, uint32_t end, const uint32_t* hits);

typedef struct EmissiveGpuBounceInput {
	const EmissiveGpuScene* scene;
	const uint32_t* corner_uvs; /* the block's, 3 per triangle */
	uint32_t corner_count;
	uint32_t width, height; /* the lightmap's */
	uint32_t tile_count;
	/* Each pass casts other rays from the same texels. */
	uint32_t pass;
	/* The texels can have points over their area (EmissiveGpuTexel.points).
	 * Their rays start from them in turn. */
	bool points;
	/* Fills the texels of a batch: the light step's texels, with their
	 * points out of walls. */
	EmissiveGpuTexelFn texels;
	EmissiveGpuHitsFn hits;
	void* context;
} EmissiveGpuBounceInput;

/* Traces the rays of every tile, in order, and passes their hits to
 * in->hits one batch at a time. Adds the rays that it traces to *rays. The
 * caller holds the GPU. On failure, the batches before the failed one have
 * gone to in->hits. */
EmissiveGpuResult emissive_gpu_bounce(AeronEmissiveLightGpu* gpu, const EmissiveGpuBounceInput* in,
									  uint64_t* rays);

/* Writes the sky visibility of each texel to `sky`, 64 values per tile. It
 * is the share of the texel's rays that leave the model. Rays that point
 * below the texel's triangle don't count, so a texel with nothing around it
 * always gets 1, even when its smooth normal leans away from its triangle.
 * Texels that no triangle reads also get 1. The corner_uvs, pass and hits of
 * `in` aren't used. Adds the number of rays that it traces to *rays. The
 * caller holds the GPU. */
EmissiveGpuResult emissive_gpu_sky(AeronEmissiveLightGpu* gpu, const EmissiveGpuBounceInput* in, float* sky,
								   uint64_t* rays);

#endif
