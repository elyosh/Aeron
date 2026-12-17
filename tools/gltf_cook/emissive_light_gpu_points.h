#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_POINTS_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_POINTS_H

/* Finds, on the GPU, where the rays of the lightmap's texels start, and the
 * texels that no light can reach (shaders/emissive_light_points.comp.hlsl). */

#include "emissive_light_gpu.h"
#include "emissive_light_gpu_bake.h"

#include <stdbool.h>
#include <stdint.h>

/* The shader reads this as 3 float4. */
typedef struct EmissiveGpuPointsTexel {
	float centre[3];
	float size;     /* is the side of the texel's square, in metres */
	float front[3]; /* is the front of the texel's triangle */
	uint32_t shown; /* is the bit of the triangle's optional part, or 0 */
	uint32_t triangle;
	uint32_t point_count; /* counts the points on the triangle, up to EMISSIVE_GPU_TEXEL_POINTS */
	uint32_t turn;        /* turns the rays of the sealed test, from 0 to 65535 for a full circle */
	uint32_t owned;       /* is 0 when no triangle reads the texel */
} EmissiveGpuPointsTexel;

/* The shader writes this as 1 + EMISSIVE_GPU_TEXEL_POINTS uint4. A texel that
 * no triangle reads only has a valid `info`, of 0. */
typedef struct EmissiveGpuPointsResult {
	float centre[3]; /* is out of walls */
	uint32_t info;   /* see the functions below */
	/* These are the points that aren't covered, out of walls. They keep their
	 * order. */
	float points[EMISSIVE_GPU_TEXEL_POINTS][4];
} EmissiveGpuPointsResult;

static inline uint32_t emissive_gpu_points_count(const EmissiveGpuPointsResult* r) { return r->info & 0xFFu; }

static inline bool emissive_gpu_points_sealed(const EmissiveGpuPointsResult* r) {
	return (r->info & 0x100u) != 0;
}

static inline uint32_t emissive_gpu_points_rays(const EmissiveGpuPointsResult* r) { return r->info >> 16; }

typedef struct EmissiveGpuPointsInput {
	const EmissiveGpuScene* scene;
	uint32_t tile_count;
	/* Fills the texels of tiles [first, end), 64 per tile. `points` takes
	 * EMISSIVE_GPU_TEXEL_POINTS float4 per texel. */
	void (*texels)(void* context, uint32_t first, uint32_t end, EmissiveGpuPointsTexel* texels,
				   float* points);
	/* Takes the results of tiles [first, end), 64 per tile. */
	void (*results)(void* context, uint32_t first, uint32_t end, const EmissiveGpuPointsResult* results);
	void* context;
} EmissiveGpuPointsInput;

/* Does every tile, in order, one batch at a time. The caller holds the GPU. */
EmissiveGpuResult emissive_gpu_points(AeronEmissiveLightGpu* gpu, const EmissiveGpuPointsInput* in);

#endif
