#include "emissive_light_gpu_bounce.h"

#include "emissive_light_gpu_batches.h"

#include "aeron/asset/flight_emissive_light.h"

#include <string.h>

#define TILE_TEXELS AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS
/* A batch has this many tiles. That makes 4M rays and 16 MiB of hits for the
 * bounce, and 67M rays for the sky visibility. */
#define BATCH_TILES 1024u
#define BATCH_TEXELS (BATCH_TILES * TILE_TEXELS)
/* The upload buffer holds the texels, then the zeros that the shader's
 * counters start from, then the texels' points from POINTS_AT
 * when the input has them. */
#define TEXEL_BYTES ((uint64_t)BATCH_TEXELS * sizeof(EmissiveGpuTexel))
#define POINTS_AT (TEXEL_BYTES + (BATCH_TEXELS + 4) * 4)

/* This must match Params in shaders/emissive_light_texel_rays.hlsli. */
typedef struct BounceParams {
	uint32_t texel_base, texel_count, width, height;
	uint32_t tris_at, masked_at, alpha_at, stride;
	uint32_t rays_at, pass, pad[2];
} BounceParams;

/* Names the buffers of a batch. */
enum {
	BUFFER_TEXELS,
	BUFFER_OUT,
	BUFFER_POINTS, /* is NULL when the input has no points */
};

typedef struct Bounce {
	AeronEmissiveLightGpu* gpu;
	const EmissiveGpuBounceInput* in;
	/* The sky visibility is written here. This is NULL for the bounce. */
	float* sky;
	uint32_t texel_rays;
	/* The shader writes this many words per texel, then one word with the
	 * number of rays that it cast. */
	uint32_t texel_words;
	uint64_t* rays;
	SDL_GPUBuffer* corner_uvs; /* only the bounce has this buffer */
} Bounce;

static uint32_t batch_texels(const EmissiveGpuBatch* batch) {
	return (uint32_t)(batch->end - batch->first) * TILE_TEXELS;
}

static uint64_t bounce_batch_end(void* context, uint64_t first) {
	const Bounce* bounce = context;
	const uint64_t count = bounce->in->tile_count;
	return count - first < BATCH_TILES ? count : first + BATCH_TILES;
}

static void fill_bounce_batch(void* context, EmissiveGpuBatch* batch, uint8_t* mapped) {
	const Bounce* bounce = context;
	const EmissiveGpuBounceInput* in = bounce->in;
	const uint32_t texels = batch_texels(batch);
	const uint32_t texel_bytes = texels * (uint32_t)sizeof(EmissiveGpuTexel);
	/* The words at the end of the output that the shader adds to must start at
	 * zero. The bounce only adds to the ray count. The sky visibility also adds
	 * to the word of each texel. */
	const uint32_t counter_bytes = (bounce->sky ? texels + 1 : 1) * 4;
	in->texels(in->context, (uint32_t)batch->first, (uint32_t)batch->end, (EmissiveGpuTexel*)mapped,
			   in->points ? (float*)(mapped + POINTS_AT) : NULL);
	memset(mapped + texel_bytes, 0, counter_bytes);
	batch->download_bytes = (texels * bounce->texel_words + 1) * 4;
	batch->uploads[batch->upload_count++] =
		(EmissiveGpuBatchUpload) { .buffer = BUFFER_TEXELS, .bytes = texel_bytes };
	batch->uploads[batch->upload_count++] =
		(EmissiveGpuBatchUpload) { .from = texel_bytes,
								   .buffer = BUFFER_OUT,
								   .to = batch->download_bytes - counter_bytes,
								   .bytes = counter_bytes };
	if (in->points)
		batch->uploads[batch->upload_count++] =
			(EmissiveGpuBatchUpload) { .from = (uint32_t)POINTS_AT,
									   .buffer = BUFFER_POINTS,
									   .bytes = texels * EMISSIVE_GPU_TEXEL_POINTS * 16 };
}

static void record_bounce_batch(void* context, const EmissiveGpuBatch* batch,
								SDL_GPUCommandBuffer* commands) {
	const Bounce* bounce = context;
	const EmissiveGpuBounceInput* in = bounce->in;
	const uint32_t texels = batch_texels(batch);
	BounceParams params = {
		.texel_base = (uint32_t)batch->first * TILE_TEXELS,
		.texel_count = texels,
		.width = in->width,
		.height = in->height,
		.tris_at = in->scene->tris_at,
		.masked_at = in->scene->masked_at,
		.alpha_at = in->scene->alpha_at,
		.rays_at = texels * bounce->texel_words,
		.pass = in->pass,
	};
	uint32_t gx, gy;
	SDL_GPUBuffer* points = batch->buffers[BUFFER_POINTS];
	SDL_GPUBuffer* reads[4] = { batch->buffers[BUFFER_TEXELS], in->scene->bvh,
								points ? points : bounce->gpu->compute.empty, bounce->corner_uvs };
	compute_gpu_groups(texels * (bounce->texel_rays / 64u), &gx, &gy, &params.stride);
	emissive_gpu_dispatch(bounce->gpu, commands,
						  bounce->sky ? EMISSIVE_PIPELINE_SKY : EMISSIVE_PIPELINE_BOUNCE, reads,
						  bounce->sky ? 3 : 4, batch->buffers[BUFFER_OUT], &params, sizeof params, gx, gy, 1);
}

/* Passes the batch's hits to the input's `hits`, or writes its sky visibility. */
static void read_bounce_batch(void* context, const EmissiveGpuBatch* batch, const void* mapped) {
	const Bounce* bounce = context;
	const uint32_t* out = mapped;
	const size_t texels = batch_texels(batch);
	*bounce->rays += out[texels * bounce->texel_words];
	if (bounce->sky) {
		float* sky = &bounce->sky[(size_t)batch->first * TILE_TEXELS];
		for (size_t k = 0; k < texels; ++k) {
			const uint32_t open = out[k] >> 16, cast = out[k] & 0xFFFFu;
			sky[k] = cast ? (float)open / (float)cast : 1.0f;
		}
	} else {
		bounce->in->hits(bounce->in->context, (uint32_t)batch->first, (uint32_t)batch->end, out);
	}
}

static EmissiveGpuResult run(Bounce* bounce) {
	ComputeGpu* compute = &bounce->gpu->compute;
	const EmissiveGpuBounceInput* in = bounce->in;
	if (!bounce->sky) {
		bounce->corner_uvs =
			compute_gpu_upload(compute, in->corner_uvs, (uint64_t)in->corner_count * sizeof *in->corner_uvs);
		if (!bounce->corner_uvs)
			return EMISSIVE_GPU_NO_ROOM;
	}
	const uint64_t out_bytes = ((uint64_t)BATCH_TEXELS * bounce->texel_words + 1) * 4;
	const uint64_t point_bytes = in->points ? (uint64_t)BATCH_TEXELS * EMISSIVE_GPU_TEXEL_POINTS * 16 : 0;
	const EmissiveGpuBatchSizes sizes = {
		.buffers = { [BUFFER_TEXELS] = { TEXEL_BYTES, false },
					 [BUFFER_OUT] = { out_bytes, true },
					 [BUFFER_POINTS] = { point_bytes, false } },
		.upload = POINTS_AT + point_bytes,
		.download = out_bytes,
		.result = BUFFER_OUT,
	};
	const EmissiveGpuBatchWork work = { bounce_batch_end, fill_bounce_batch, record_bounce_batch,
										read_bounce_batch, bounce };
	EmissiveGpuBatches batches;
	const bool ok = emissive_gpu_batches_open(&batches, bounce->gpu, &sizes) &&
					emissive_gpu_batches_run(&batches, in->tile_count, &work);
	emissive_gpu_batches_close(&batches);
	compute_gpu_release(compute, bounce->corner_uvs);
	return ok ? EMISSIVE_GPU_DONE : EMISSIVE_GPU_NO_ROOM;
}

EmissiveGpuResult emissive_gpu_bounce(AeronEmissiveLightGpu* gpu, const EmissiveGpuBounceInput* in,
									  uint64_t* rays) {
	Bounce bounce = {
		.gpu = gpu,
		.in = in,
		.texel_rays = EMISSIVE_BOUNCE_RAYS,
		.texel_words = EMISSIVE_BOUNCE_RAYS,
		.rays = rays,
	};
	return run(&bounce);
}

EmissiveGpuResult emissive_gpu_sky(AeronEmissiveLightGpu* gpu, const EmissiveGpuBounceInput* in, float* sky,
								   uint64_t* rays) {
	Bounce bounce = {
		.gpu = gpu, .in = in, .sky = sky, .texel_rays = EMISSIVE_SKY_RAYS, .texel_words = 1, .rays = rays
	};
	return run(&bounce);
}
