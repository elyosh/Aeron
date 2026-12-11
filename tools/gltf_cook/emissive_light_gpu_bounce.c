#include "emissive_light_gpu_bounce.h"

#include "aeron/asset/flight_emissive_light.h"

#include <stdlib.h>
#include <string.h>

#define TILE_TEXELS AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS
/* The tiles of a batch: 4M rays, 16 MiB of hits. */
/* TEST ONLY: was 1024u. Fewer tiles with more rays per texel, so that the
 * buffers keep their size. */
#define BATCH_TILES (1024u * 64u / EMISSIVE_BOUNCE_RAYS)
/* The upload buffer holds the texels, then a zero for the ray counter, then
 * the texels' points from POINTS_AT when the input has them. */
#define TEXEL_BYTES ((uint64_t)BATCH_TILES * TILE_TEXELS * sizeof(EmissiveGpuTexel))
#define POINTS_AT (TEXEL_BYTES + 16)

/* The Params of shaders/emissive_light_bounce.comp.hlsl. */
typedef struct BounceParams {
	uint32_t texel_base, texel_count, width, height;
	uint32_t tris_at, masked_at, alpha_at, stride;
	uint32_t rays_at, pass, rays, pad; /* rays: TEST ONLY */
} BounceParams;

/* The buffers of one batch. Two batches are in flight: one on the GPU, the
 * other filled or read by the CPU. */
typedef struct Slot {
	SDL_GPUBuffer *texels, *out;
	SDL_GPUBuffer* points; /* NULL when the input has no points */
	SDL_GPUTransferBuffer *upload, *download;
	SDL_GPUFence* fence;
	uint32_t tile_first, tile_end;
} Slot;

typedef struct Bounce {
	AeronEmissiveLightGpu* gpu;
	const EmissiveGpuBounceInput* in;
	SDL_GPUBuffer *corner_uvs, *bvh;
	BounceParams base;
	Slot slots[2];
} Bounce;

static EmissiveGpuResult upload_scene(Bounce* bounce) {
	const EmissiveGpuBounceInput* in = bounce->in;
	EmissiveTraceGpuScene bvh;
	if (!emissive_trace_gpu_scene(in->tracer, &bvh))
		return EMISSIVE_GPU_OUT_OF_MEMORY;
	bounce->bvh = compute_gpu_upload(&bounce->gpu->compute, bvh.data, bvh.size * 16);
	bounce->corner_uvs = compute_gpu_upload(&bounce->gpu->compute, in->corner_uvs,
											(uint64_t)in->corner_count * sizeof *in->corner_uvs);
	free(bvh.data);
	bounce->base = (BounceParams) {
		.width = in->width,
		.height = in->height,
		.tris_at = bvh.tris_at,
		.masked_at = bvh.masked_at,
		.alpha_at = bvh.alpha_at,
		.pass = in->pass,
		.rays = EMISSIVE_BOUNCE_RAYS, /* TEST ONLY */
	};
	return bounce->bvh && bounce->corner_uvs ? EMISSIVE_GPU_DONE : EMISSIVE_GPU_NO_ROOM;
}

static bool make_slots(Bounce* bounce) {
	const uint64_t out_bytes = ((uint64_t)BATCH_TILES * TILE_TEXELS * EMISSIVE_BOUNCE_RAYS + 1) * 4;
	const uint64_t point_bytes =
		bounce->in->points ? (uint64_t)BATCH_TILES * TILE_TEXELS * EMISSIVE_GPU_TEXEL_POINTS * 16 : 0;
	for (int s = 0; s < 2; ++s) {
		Slot* slot = &bounce->slots[s];
		AeronEmissiveLightGpu* gpu = bounce->gpu;
		slot->texels = compute_gpu_buffer(&gpu->compute, TEXEL_BYTES, false);
		slot->out = compute_gpu_buffer(&gpu->compute, out_bytes, true);
		slot->points = point_bytes ? compute_gpu_buffer(&gpu->compute, point_bytes, false) : NULL;
		slot->upload = compute_gpu_transfer(&gpu->compute, POINTS_AT + point_bytes, true);
		slot->download = compute_gpu_transfer(&gpu->compute, out_bytes, false);
		if (!slot->texels || !slot->out || (point_bytes && !slot->points) || !slot->upload || !slot->download)
			return false;
	}
	return true;
}

/* Fills the slot's upload buffer: the texels of its tiles, a zero for the
 * ray counter and the texels' points. */
static bool fill_batch(Bounce* bounce, Slot* slot) {
	const EmissiveGpuBounceInput* in = bounce->in;
	uint8_t* mapped = SDL_MapGPUTransferBuffer(bounce->gpu->compute.device, slot->upload, false);
	if (!mapped)
		return false;
	const uint32_t tiles = slot->tile_end - slot->tile_first;
	in->texels(in->context, slot->tile_first, slot->tile_end, (EmissiveGpuTexel*)mapped,
			   in->points ? (float*)(mapped + POINTS_AT) : NULL);
	memset(mapped + (size_t)tiles * TILE_TEXELS * sizeof(EmissiveGpuTexel), 0, 4);
	SDL_UnmapGPUTransferBuffer(bounce->gpu->compute.device, slot->upload);
	return true;
}

/* Uploads the batch, traces its rays and downloads their hits. */
static bool submit_batch(Bounce* bounce, Slot* slot) {
	AeronEmissiveLightGpu* gpu = bounce->gpu;
	SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(gpu->compute.device);
	if (!commands)
		return false;
	const uint32_t texels = (slot->tile_end - slot->tile_first) * TILE_TEXELS;
	const uint32_t texel_bytes = texels * (uint32_t)sizeof(EmissiveGpuTexel);
	const uint32_t hit_bytes = texels * EMISSIVE_BOUNCE_RAYS * 4;
	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
	SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { slot->upload, 0 },
						  &(SDL_GPUBufferRegion) { slot->texels, 0, texel_bytes }, false);
	SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { slot->upload, texel_bytes },
						  &(SDL_GPUBufferRegion) { slot->out, hit_bytes, 4 }, false);
	if (slot->points)
		SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { slot->upload, (uint32_t)POINTS_AT },
							  &(SDL_GPUBufferRegion) { slot->points, 0, texels * EMISSIVE_GPU_TEXEL_POINTS * 16 },
							  false);
	SDL_EndGPUCopyPass(copy);

	BounceParams params = bounce->base;
	params.texel_base = slot->tile_first * TILE_TEXELS;
	params.texel_count = texels;
	params.rays_at = texels * EMISSIVE_BOUNCE_RAYS;
	uint32_t gx, gy;
	SDL_GPUBuffer* reads[4] = { slot->texels, bounce->corner_uvs, bounce->bvh,
								slot->points ? slot->points : gpu->compute.empty };
	compute_gpu_groups(texels * EMISSIVE_BOUNCE_RAYS / 64u, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(gpu, commands, EMISSIVE_PIPELINE_BOUNCE, reads, 4, slot->out, &params, sizeof params,
						  gx, gy, 1);

	copy = SDL_BeginGPUCopyPass(commands);
	SDL_DownloadFromGPUBuffer(copy, &(SDL_GPUBufferRegion) { slot->out, 0, hit_bytes + 4 },
							  &(SDL_GPUTransferBufferLocation) { slot->download, 0 });
	SDL_EndGPUCopyPass(copy);
	slot->fence = compute_gpu_submit(commands);
	return slot->fence != NULL;
}

/* Waits for the batch and passes its hits to the input's `hits`. */
static bool read_batch(Bounce* bounce, Slot* slot, uint64_t* rays) {
	const EmissiveGpuBounceInput* in = bounce->in;
	const bool done = compute_gpu_wait(&bounce->gpu->compute, slot->fence);
	slot->fence = NULL;
	const uint8_t* mapped =
		done ? SDL_MapGPUTransferBuffer(bounce->gpu->compute.device, slot->download, false) : NULL;
	if (!mapped)
		return false;
	const size_t hits = (size_t)(slot->tile_end - slot->tile_first) * TILE_TEXELS * EMISSIVE_BOUNCE_RAYS;
	uint32_t batch_rays;
	memcpy(&batch_rays, mapped + hits * 4, 4);
	*rays += batch_rays;
	in->hits(in->context, slot->tile_first, slot->tile_end, (const uint32_t*)mapped);
	SDL_UnmapGPUTransferBuffer(bounce->gpu->compute.device, slot->download);
	return true;
}

EmissiveGpuResult emissive_gpu_bounce(AeronEmissiveLightGpu* gpu, const EmissiveGpuBounceInput* in,
									  uint64_t* rays) {
	Bounce bounce = { .gpu = gpu, .in = in };
	EmissiveGpuResult result = upload_scene(&bounce);
	if (result == EMISSIVE_GPU_DONE && !make_slots(&bounce))
		result = EMISSIVE_GPU_NO_ROOM;
	/* Fill batch b and submit it, then add up the light of batch b - 1
	 * while the GPU traces batch b. */
	Slot* previous = NULL;
	for (uint32_t first = 0, b = 0; result == EMISSIVE_GPU_DONE && first < in->tile_count;
		 first += BATCH_TILES, ++b) {
		Slot* slot = &bounce.slots[b % 2];
		slot->tile_first = first;
		slot->tile_end = in->tile_count - first < BATCH_TILES ? in->tile_count : first + BATCH_TILES;
		if (!fill_batch(&bounce, slot) || !submit_batch(&bounce, slot) ||
			(previous && !read_batch(&bounce, previous, rays)))
			result = EMISSIVE_GPU_NO_ROOM;
		previous = slot;
	}
	if (result == EMISSIVE_GPU_DONE && previous && !read_batch(&bounce, previous, rays))
		result = EMISSIVE_GPU_NO_ROOM;
	for (int s = 0; s < 2; ++s) {
		Slot* slot = &bounce.slots[s];
		if (slot->fence)
			compute_gpu_wait(&gpu->compute, slot->fence);
		compute_gpu_release(&gpu->compute, slot->texels);
		compute_gpu_release(&gpu->compute, slot->out);
		compute_gpu_release(&gpu->compute, slot->points);
		compute_gpu_release_transfer(&gpu->compute, slot->upload);
		compute_gpu_release_transfer(&gpu->compute, slot->download);
	}
	compute_gpu_release(&gpu->compute, bounce.corner_uvs);
	compute_gpu_release(&gpu->compute, bounce.bvh);
	return result;
}
