#include "emissive_light_gpu_rays.h"

#include <stdlib.h>
#include <string.h>

/* The Params of shaders/emissive_light_rays.comp.hlsl. */
typedef struct RaysParams {
	uint32_t ray_count, shown, tris_at, masked_at;
	uint32_t alpha_at, stride, pad[2];
} RaysParams;

/* The buffers of one batch. Two batches are in flight: one on the GPU, the
 * other filled or read by the CPU. */
typedef struct Slot {
	SDL_GPUBuffer *rays, *hits;
	SDL_GPUTransferBuffer *upload, *download;
	SDL_GPUFence* fence;
	uint64_t first;
	uint32_t count;
} Slot;

struct EmissiveGpuRays {
	AeronEmissiveLightGpu* gpu;
	SDL_GPUBuffer* bvh;
	RaysParams base;
	Slot slots[2];
};

static void release_slot(EmissiveGpuRays* rays, Slot* slot) {
	ComputeGpu* compute = &rays->gpu->compute;
	if (slot->fence)
		compute_gpu_wait(compute, slot->fence);
	compute_gpu_release(compute, slot->rays);
	compute_gpu_release(compute, slot->hits);
	compute_gpu_release_transfer(compute, slot->upload);
	compute_gpu_release_transfer(compute, slot->download);
	memset(slot, 0, sizeof *slot);
}

void emissive_gpu_rays_close(EmissiveGpuRays* rays) {
	if (!rays)
		return;
	for (int s = 0; s < 2; ++s)
		release_slot(rays, &rays->slots[s]);
	compute_gpu_release(&rays->gpu->compute, rays->bvh);
	free(rays);
}

EmissiveGpuRays* emissive_gpu_rays_open(AeronEmissiveLightGpu* gpu, const EmissiveTracer* tracer,
										uint32_t shown_parts, EmissiveGpuResult* result) {
	EmissiveGpuRays* rays = calloc(1, sizeof *rays);
	EmissiveTraceGpuScene scene;
	if (!rays || !emissive_trace_gpu_scene(tracer, &scene)) {
		free(rays);
		*result = EMISSIVE_GPU_OUT_OF_MEMORY;
		return NULL;
	}
	rays->gpu = gpu;
	rays->bvh = compute_gpu_upload(&gpu->compute, scene.data, scene.size * 16);
	free(scene.data);
	rays->base = (RaysParams) {
		.shown = shown_parts,
		.tris_at = scene.tris_at,
		.masked_at = scene.masked_at,
		.alpha_at = scene.alpha_at,
	};
	const uint64_t ray_bytes = (uint64_t)EMISSIVE_GPU_RAYS_BATCH * sizeof(EmissiveGpuRay);
	const uint64_t hit_bytes = (uint64_t)EMISSIVE_GPU_RAYS_BATCH * sizeof(EmissiveGpuHit);
	bool ok = rays->bvh != NULL;
	for (int s = 0; ok && s < 2; ++s) {
		Slot* slot = &rays->slots[s];
		slot->rays = compute_gpu_buffer(&gpu->compute, ray_bytes, false);
		slot->hits = compute_gpu_buffer(&gpu->compute, hit_bytes, true);
		slot->upload = compute_gpu_transfer(&gpu->compute, ray_bytes, true);
		slot->download = compute_gpu_transfer(&gpu->compute, hit_bytes, false);
		ok = slot->rays && slot->hits && slot->upload && slot->download;
	}
	if (!ok) {
		emissive_gpu_rays_close(rays);
		*result = EMISSIVE_GPU_NO_ROOM;
		return NULL;
	}
	*result = EMISSIVE_GPU_DONE;
	return rays;
}

/* Fills the slot's rays, then uploads them, traces them and downloads
 * their hits. */
static bool submit_batch(EmissiveGpuRays* rays, Slot* slot, EmissiveGpuMakeRaysFn make, void* context) {
	SDL_GPUDevice* device = rays->gpu->compute.device;
	EmissiveGpuRay* mapped = SDL_MapGPUTransferBuffer(device, slot->upload, false);
	if (!mapped)
		return false;
	make(context, slot->first, slot->count, mapped);
	SDL_UnmapGPUTransferBuffer(device, slot->upload);

	SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(device);
	if (!commands)
		return false;
	const uint32_t ray_bytes = slot->count * (uint32_t)sizeof(EmissiveGpuRay);
	const uint32_t hit_bytes = slot->count * (uint32_t)sizeof(EmissiveGpuHit);
	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
	SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { slot->upload, 0 },
						  &(SDL_GPUBufferRegion) { slot->rays, 0, ray_bytes }, false);
	SDL_EndGPUCopyPass(copy);

	RaysParams params = rays->base;
	params.ray_count = slot->count;
	uint32_t gx, gy;
	SDL_GPUBuffer* reads[2] = { slot->rays, rays->bvh };
	compute_gpu_groups((slot->count + 63u) / 64u, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(rays->gpu, commands, EMISSIVE_PIPELINE_RAYS, reads, 2, slot->hits, &params,
						  sizeof params, gx, gy, 1);

	copy = SDL_BeginGPUCopyPass(commands);
	SDL_DownloadFromGPUBuffer(copy, &(SDL_GPUBufferRegion) { slot->hits, 0, hit_bytes },
							  &(SDL_GPUTransferBufferLocation) { slot->download, 0 });
	SDL_EndGPUCopyPass(copy);
	slot->fence = compute_gpu_submit(commands);
	return slot->fence != NULL;
}

/* Waits for the batch and passes its hits to `take`. */
static bool read_batch(EmissiveGpuRays* rays, Slot* slot, EmissiveGpuTakeHitsFn take, void* context) {
	const bool done = compute_gpu_wait(&rays->gpu->compute, slot->fence);
	slot->fence = NULL;
	const EmissiveGpuHit* mapped =
		done ? SDL_MapGPUTransferBuffer(rays->gpu->compute.device, slot->download, false) : NULL;
	if (!mapped)
		return false;
	take(context, slot->first, slot->count, mapped);
	SDL_UnmapGPUTransferBuffer(rays->gpu->compute.device, slot->download);
	return true;
}

EmissiveGpuResult emissive_gpu_rays_trace(EmissiveGpuRays* rays, uint64_t count, EmissiveGpuMakeRaysFn make,
										  EmissiveGpuTakeHitsFn take, void* context) {
	/* Fill batch b and submit it, then take the hits of batch b - 1 while
	 * the GPU traces batch b. */
	bool ok = true;
	Slot* previous = NULL;
	uint64_t b = 0;
	for (uint64_t first = 0; ok && first < count; first += EMISSIVE_GPU_RAYS_BATCH, ++b) {
		Slot* slot = &rays->slots[b % 2];
		slot->first = first;
		slot->count =
			(uint32_t)(count - first < EMISSIVE_GPU_RAYS_BATCH ? count - first : EMISSIVE_GPU_RAYS_BATCH);
		ok = submit_batch(rays, slot, make, context) &&
			 (!previous || read_batch(rays, previous, take, context));
		previous = slot;
	}
	if (ok && previous)
		ok = read_batch(rays, previous, take, context);
	/* After a failure, wait for the batch that may still be on the GPU. */
	for (int s = 0; s < 2; ++s)
		if (rays->slots[s].fence) {
			compute_gpu_wait(&rays->gpu->compute, rays->slots[s].fence);
			rays->slots[s].fence = NULL;
		}
	return ok ? EMISSIVE_GPU_DONE : EMISSIVE_GPU_NO_ROOM;
}
