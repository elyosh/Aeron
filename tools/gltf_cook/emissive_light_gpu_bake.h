#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BAKE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BAKE_H

/* The light step of the emissive light bake on the GPU: the light that each
 * emitter that reaches a tile gives each texel of the tile
 * (shaders/emissive_light_common.hlsli). The bounce runs it again on the
 * brightest lit surfaces, as emitters of their own. */

#include "emissive_light_emitters.h"
#include "emissive_light_gpu.h"
#include "emissive_light_trace.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The most points of a texel over its area (EmissiveGpuTexel.points). */
#define EMISSIVE_GPU_TEXEL_POINTS 16u

/* A texel of a tile, as the shaders read it: 4 float4. */
typedef struct EmissiveGpuTexel {
	float p[3], floor_squared; /* its point, out of any wall, and its squared distance floor */
	float front[3];            /* its triangle's front face */
	uint32_t receiver;         /* its triangle's optional part bit, or 0 */
	float normal[3];           /* its vertex normal */
	uint32_t owned;            /* 0 when no triangle reads the texel */
	float smooth[3];           /* its offset to the smooth surface */
	/* How many points it has over its area, or 0. The samples and rays of a
	 * texel with points start from them in turn, and p is the centre that
	 * its estimate is made from. A texel without points uses p alone. */
	uint32_t points;
} EmissiveGpuTexel;

/* Fills the texels of tiles [first, end), 64 per tile. When the input has
 * points, `points` takes EMISSIVE_GPU_TEXEL_POINTS float4 per texel: the
 * texel's points as x, y, z, 0, from the first. Otherwise it is NULL. */
typedef void (*EmissiveGpuTexelFn)(void* context, uint32_t first, uint32_t end, EmissiveGpuTexel* texels,
								   float* points);

typedef struct EmissiveGpuLightInput {
	const EmissiveEmitters* emitters;
	const EmissiveTracer* tracer;
	uint32_t tile_count;
	/* The emitters that reach tile i are entries [reach_first[i],
	 * reach_first[i + 1]) of reach. */
	const uint32_t* reach_first;
	const uint32_t* reach;
	/* Per entry: where its light starts in `values`, 64 per channel. */
	const size_t* offset;
	/* Samples per texel, and the minimum that each emitter that can light
	 * the texel gets. */
	uint32_t samples, min_samples;
	/* Adds the light to `values` instead of writing it. */
	bool add;
	/* The texels take light from every direction, as if each one were a
	 * small sphere: the cosine at the receiver is 1. Their normal, front and
	 * smooth offset are ignored, and their shadow rays start at their point.
	 * The interior light bake finds the mean light at its grid points this
	 * way. */
	bool omni;
	/* The texels can have points over their area (EmissiveGpuTexel.points). */
	bool points;
	/* Fills the texels of a batch while the GPU works on the batch before. */
	EmissiveGpuTexelFn texels;
	void* context;
} EmissiveGpuLightInput;

typedef enum EmissiveGpuResult {
	EMISSIVE_GPU_DONE,
	EMISSIVE_GPU_NO_ROOM, /* the GPU has no room for the step, or failed */
	EMISSIVE_GPU_OUT_OF_MEMORY,
} EmissiveGpuResult;

/* Writes or adds the light of every entry into `values`, and adds the
 * shadow rays that it traces to *rays. The caller holds the GPU. */
EmissiveGpuResult emissive_gpu_light(AeronEmissiveLightGpu* gpu, const EmissiveGpuLightInput* in,
									 float* values, uint64_t* rays);

#endif
