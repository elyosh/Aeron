#include "emissive_light_gpu_rays.h"

#include "emissive_light_gpu_batches.h"

#include <stdlib.h>

/* The Params of shaders/emissive_light_rays.comp.hlsl. */
typedef struct RaysParams {
	uint32_t ray_count, shown, tris_at, masked_at;
	uint32_t alpha_at, stride, pad[2];
} RaysParams;

enum { BUFFER_RAYS, BUFFER_HITS };

struct EmissiveGpuRays {
	const EmissiveGpuScene* scene;
	uint32_t shown;
	EmissiveGpuBatches batches;
};

/* Holds one call of emissive_gpu_rays_trace. */
typedef struct Trace {
	EmissiveGpuRays* rays;
	uint64_t count;
	EmissiveGpuMakeRaysFn make;
	EmissiveGpuTakeHitsFn take;
	void* context;
} Trace;

void emissive_gpu_rays_close(EmissiveGpuRays* rays) {
	if (!rays)
		return;
	emissive_gpu_batches_close(&rays->batches);
	free(rays);
}

EmissiveGpuRays* emissive_gpu_rays_open(AeronEmissiveLightGpu* gpu, const EmissiveGpuScene* scene,
										uint32_t shown_parts, EmissiveGpuResult* result) {
	EmissiveGpuRays* rays = calloc(1, sizeof *rays);
	if (!rays) {
		*result = EMISSIVE_GPU_OUT_OF_MEMORY;
		return NULL;
	}
	rays->scene = scene;
	rays->shown = shown_parts;
	const uint64_t ray_bytes = (uint64_t)EMISSIVE_GPU_RAYS_BATCH * sizeof(EmissiveGpuRay);
	const uint64_t hit_bytes = (uint64_t)EMISSIVE_GPU_RAYS_BATCH * sizeof(EmissiveGpuHit);
	const EmissiveGpuBatchSizes sizes = {
		.buffers = { [BUFFER_RAYS] = { ray_bytes, false }, [BUFFER_HITS] = { hit_bytes, true } },
		.upload = ray_bytes,
		.download = hit_bytes,
		.result = BUFFER_HITS,
	};
	if (!emissive_gpu_batches_open(&rays->batches, gpu, &sizes)) {
		emissive_gpu_rays_close(rays);
		*result = EMISSIVE_GPU_NO_ROOM;
		return NULL;
	}
	*result = EMISSIVE_GPU_DONE;
	return rays;
}

static uint64_t rays_batch_end(void* context, uint64_t first) {
	const Trace* trace = context;
	return trace->count - first < EMISSIVE_GPU_RAYS_BATCH ? trace->count : first + EMISSIVE_GPU_RAYS_BATCH;
}

static void fill_rays_batch(void* context, EmissiveGpuBatch* batch, uint8_t* mapped) {
	const Trace* trace = context;
	const uint32_t count = (uint32_t)(batch->end - batch->first);
	trace->make(trace->context, batch->first, count, (EmissiveGpuRay*)mapped);
	batch->uploads[batch->upload_count++] =
		(EmissiveGpuBatchUpload) { .buffer = BUFFER_RAYS, .bytes = count * (uint32_t)sizeof(EmissiveGpuRay) };
	batch->download_bytes = count * (uint32_t)sizeof(EmissiveGpuHit);
}

static void record_rays_batch(void* context, const EmissiveGpuBatch* batch, SDL_GPUCommandBuffer* commands) {
	const Trace* trace = context;
	const EmissiveGpuScene* scene = trace->rays->scene;
	RaysParams params = {
		.ray_count = (uint32_t)(batch->end - batch->first),
		.shown = trace->rays->shown,
		.tris_at = scene->tris_at,
		.masked_at = scene->masked_at,
		.alpha_at = scene->alpha_at,
	};
	uint32_t gx, gy;
	SDL_GPUBuffer* reads[2] = { batch->buffers[BUFFER_RAYS], scene->bvh };
	compute_gpu_groups((params.ray_count + 63u) / 64u, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(trace->rays->batches.gpu, commands, EMISSIVE_PIPELINE_RAYS, reads, 2,
						  batch->buffers[BUFFER_HITS], &params, sizeof params, gx, gy, 1);
}

static void read_rays_batch(void* context, const EmissiveGpuBatch* batch, const void* mapped) {
	const Trace* trace = context;
	trace->take(trace->context, batch->first, (uint32_t)(batch->end - batch->first), mapped);
}

EmissiveGpuResult emissive_gpu_rays_trace(EmissiveGpuRays* rays, uint64_t count, EmissiveGpuMakeRaysFn make,
										  EmissiveGpuTakeHitsFn take, void* context) {
	Trace trace = { rays, count, make, take, context };
	const EmissiveGpuBatchWork work = { rays_batch_end, fill_rays_batch, record_rays_batch, read_rays_batch,
										&trace };
	return emissive_gpu_batches_run(&rays->batches, count, &work) ? EMISSIVE_GPU_DONE : EMISSIVE_GPU_NO_ROOM;
}
