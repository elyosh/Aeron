#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BOUNCE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BOUNCE_H

/* The rays of the emissive light's bounce on the GPU
 * (shaders/emissive_light_bounce.comp.hlsl). The CPU adds up the light that
 * the rays find for a batch of tiles while the GPU traces the next batch. */

#include "emissive_light_gpu.h"
#include "emissive_light_gpu_bake.h"
#include "emissive_light_trace.h"

#include <stdint.h>

/* The rays per texel. */
#define EMISSIVE_BOUNCE_RAYS 64u

/* Takes the hits of tiles [first, end): for each texel of each tile,
 * EMISSIVE_BOUNCE_RAYS lightmap texels, as y * width + x, or UINT32_MAX for
 * a ray that finds no light. */
typedef void (*EmissiveGpuHitsFn)(void* context, uint32_t first, uint32_t end, const uint32_t* hits);

typedef struct EmissiveGpuBounceInput {
	const EmissiveTracer* tracer;
	const uint32_t* corner_uvs; /* the block's, 3 per triangle */
	uint32_t corner_count;
	uint32_t width, height; /* the lightmap's */
	uint32_t tile_count;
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
