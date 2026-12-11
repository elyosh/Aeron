#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BOUNCE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BOUNCE_H

/* The rays of the emissive light's bounce on the GPU
 * (shaders/emissive_light_bounce.comp.hlsl). The CPU adds up the light that
 * the rays find for a batch of tiles while the GPU traces the next batch. */

#include "emissive_light_gpu.h"
#include "emissive_light_gpu_bake.h"
#include "emissive_light_trace.h"

#include <stdint.h>
#include <stdlib.h> /* TEST ONLY */

/* The rays per texel: 64, times AERON_INTERIOR_BOUNCE_X when it is set
 * (TEST ONLY). */
#define EMISSIVE_BOUNCE_RAYS emissive_bounce_rays()

static inline uint32_t emissive_bounce_rays(void) {
	static uint32_t rays; /* TEST ONLY */
	if (!rays) {
		const char* x = getenv("AERON_INTERIOR_BOUNCE_X");
		rays = 64u * (x && atoi(x) > 0 ? (uint32_t)atoi(x) : 1u);
	}
	return rays;
}

/* What a ray hits when it isn't the front of a surface with texels. */
#define EMISSIVE_BOUNCE_BLOCKED UINT32_MAX    /* the back of a triangle, or a triangle without texels */
#define EMISSIVE_BOUNCE_SKY (UINT32_MAX - 1u) /* nothing: the ray leaves the model */
/* The ray points below the triangle of its texel, so it isn't cast. Texels
 * that no triangle reads give it for all their rays. */
#define EMISSIVE_BOUNCE_BELOW (UINT32_MAX - 2u)

/* Takes the hits of tiles [first, end): for each texel of each tile, what
 * its EMISSIVE_BOUNCE_RAYS rays hit, as a lightmap texel y * width + x or
 * one of the values above. */
typedef void (*EmissiveGpuHitsFn)(void* context, uint32_t first, uint32_t end, const uint32_t* hits);

typedef struct EmissiveGpuBounceInput {
	const EmissiveTracer* tracer;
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

#endif
