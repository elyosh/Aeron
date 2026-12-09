#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_RAYS_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_RAYS_H

/* The closest hits of given rays on the GPU
 * (shaders/emissive_light_rays.comp.hlsl). They are the hits that
 * emissive_trace_closest finds, apart from rounding. The interior light
 * bake traces the rays of its grid points and probes with them.
 *
 * The caller makes the rays one batch at a time, and reads the hits of a
 * batch while the GPU traces the next one. */

#include "emissive_light_gpu.h"
#include "emissive_light_gpu_bake.h"
#include "emissive_light_trace.h"

#include <stdint.h>

/* The most rays in a batch: 32 MiB of rays and 16 MiB of hits. */
#define EMISSIVE_GPU_RAYS_BATCH (1u << 20)

/* A ray, as the shader reads it. */
typedef struct EmissiveGpuRay {
	float origin[3];
	float length; /* a hit must be closer than this, in multiples of the direction */
	float direction[3];
	uint32_t reserved;
} EmissiveGpuRay;

/* Set in a hit's triangle when the ray hits the triangle's back face. */
#define EMISSIVE_GPU_HIT_BACK 0x80000000u

/* What a ray hits, as the shader writes it. */
typedef struct EmissiveGpuHit {
	/* The triangle's index in the model's level-0 index list, divided by
	 * 3, with EMISSIVE_GPU_HIT_BACK set for its back face.
	 * EMISSIVE_TRACE_NO_HIT when the ray hits nothing. */
	uint32_t triangle;
	float u, v;     /* the weights of the triangle's second and third corners */
	float distance; /* in multiples of the direction */
} EmissiveGpuHit;

/* Writes rays [first, first + count) into `rays`. */
typedef void (*EmissiveGpuMakeRaysFn)(void* context, uint64_t first, uint32_t count, EmissiveGpuRay* rays);
/* Takes the hits of rays [first, first + count). */
typedef void (*EmissiveGpuTakeHitsFn)(void* context, uint64_t first, uint32_t count,
									  const EmissiveGpuHit* hits);

/* A model's triangles on the GPU, ready for any number of ray passes. */
typedef struct EmissiveGpuRays EmissiveGpuRays;

/* Uploads the triangles that stop the tracer's rays. `shown_parts` gives
 * the optional parts that are shown, bit p for part p. The caller holds the
 * GPU until it closes the scene. Returns NULL with *result set when the GPU
 * has no room or memory runs out. */
EmissiveGpuRays* emissive_gpu_rays_open(AeronEmissiveLightGpu* gpu, const EmissiveTracer* tracer,
										uint32_t shown_parts, EmissiveGpuResult* result);
void emissive_gpu_rays_close(EmissiveGpuRays* rays);

/* Traces `count` rays, in batches of at most EMISSIVE_GPU_RAYS_BATCH, in
 * order. `make` fills each batch and `take` gets its hits. On failure, the
 * batches before the failed one have gone to `take`. */
EmissiveGpuResult emissive_gpu_rays_trace(EmissiveGpuRays* rays, uint64_t count, EmissiveGpuMakeRaysFn make,
										  EmissiveGpuTakeHitsFn take, void* context);

#endif
