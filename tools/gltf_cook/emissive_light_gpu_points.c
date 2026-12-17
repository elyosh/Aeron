#include "emissive_light_gpu_points.h"

#include "emissive_light_gpu_batches.h"

#include "aeron/asset/flight_emissive_light.h"

#define TILE_TEXELS AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS
/* A batch has this many tiles. It traces at most 12M rays, most of them
 * short, and downloads 18 MB. */
#define BATCH_TILES 1024u
#define BATCH_TEXELS (BATCH_TILES * TILE_TEXELS)
/* The upload buffer holds the texels, then their points from here. */
#define POINTS_AT (BATCH_TEXELS * (uint32_t)sizeof(EmissiveGpuPointsTexel))
#define POINT_BYTES (EMISSIVE_GPU_TEXEL_POINTS * 16u)

_Static_assert(sizeof(EmissiveGpuPointsTexel) == 48, "the shader reads 3 float4 per texel");
_Static_assert(sizeof(EmissiveGpuPointsResult) == 16 + POINT_BYTES, "the shader writes 17 uint4 per texel");

/* This must match Params in shaders/emissive_light_points.comp.hlsl. */
typedef struct PointsParams {
	uint32_t texel_count, tris_at, masked_at, alpha_at;
	uint32_t stride, pad[3];
} PointsParams;

enum { BUFFER_TEXELS, BUFFER_POINTS, BUFFER_OUT };

typedef struct Points {
	AeronEmissiveLightGpu* gpu;
	const EmissiveGpuPointsInput* in;
} Points;

static uint32_t batch_texels(const EmissiveGpuBatch* batch) {
	return (uint32_t)(batch->end - batch->first) * TILE_TEXELS;
}

static uint64_t points_batch_end(void* context, uint64_t first) {
	const Points* points = context;
	const uint64_t count = points->in->tile_count;
	return count - first < BATCH_TILES ? count : first + BATCH_TILES;
}

static void fill_points_batch(void* context, EmissiveGpuBatch* batch, uint8_t* mapped) {
	const Points* points = context;
	const uint32_t texels = batch_texels(batch);
	points->in->texels(points->in->context, (uint32_t)batch->first, (uint32_t)batch->end,
					   (EmissiveGpuPointsTexel*)mapped, (float*)(mapped + POINTS_AT));
	batch->uploads[batch->upload_count++] =
		(EmissiveGpuBatchUpload) { .buffer = BUFFER_TEXELS,
								   .bytes = texels * (uint32_t)sizeof(EmissiveGpuPointsTexel) };
	batch->uploads[batch->upload_count++] = (EmissiveGpuBatchUpload) { .from = POINTS_AT,
																	   .buffer = BUFFER_POINTS,
																	   .bytes = texels * POINT_BYTES };
	batch->download_bytes = texels * (uint32_t)sizeof(EmissiveGpuPointsResult);
}

static void record_points_batch(void* context, const EmissiveGpuBatch* batch,
								SDL_GPUCommandBuffer* commands) {
	const Points* points = context;
	const EmissiveGpuScene* scene = points->in->scene;
	PointsParams params = {
		.texel_count = batch_texels(batch),
		.tris_at = scene->tris_at,
		.masked_at = scene->masked_at,
		.alpha_at = scene->alpha_at,
	};
	uint32_t gx, gy;
	SDL_GPUBuffer* reads[3] = { batch->buffers[BUFFER_TEXELS], scene->bvh, batch->buffers[BUFFER_POINTS] };
	compute_gpu_groups(params.texel_count / 64u, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(points->gpu, commands, EMISSIVE_PIPELINE_POINTS, reads, 3,
						  batch->buffers[BUFFER_OUT], &params, sizeof params, gx, gy, 1);
}

static void read_points_batch(void* context, const EmissiveGpuBatch* batch, const void* mapped) {
	const Points* points = context;
	points->in->results(points->in->context, (uint32_t)batch->first, (uint32_t)batch->end, mapped);
}

EmissiveGpuResult emissive_gpu_points(AeronEmissiveLightGpu* gpu, const EmissiveGpuPointsInput* in) {
	if (!in->tile_count)
		return EMISSIVE_GPU_DONE;
	Points points = { gpu, in };
	const uint64_t texels =
		(uint64_t)(in->tile_count < BATCH_TILES ? in->tile_count : BATCH_TILES) * TILE_TEXELS;
	const uint64_t out_bytes = texels * sizeof(EmissiveGpuPointsResult);
	const EmissiveGpuBatchSizes sizes = {
		.buffers = { [BUFFER_TEXELS] = { texels * sizeof(EmissiveGpuPointsTexel), false },
					 [BUFFER_POINTS] = { texels * POINT_BYTES, false },
					 [BUFFER_OUT] = { out_bytes, true } },
		.upload = POINTS_AT + texels * POINT_BYTES,
		.download = out_bytes,
		.result = BUFFER_OUT,
	};
	const EmissiveGpuBatchWork work = { points_batch_end, fill_points_batch, record_points_batch,
										read_points_batch, &points };
	EmissiveGpuBatches batches;
	const bool ok = emissive_gpu_batches_open(&batches, gpu, &sizes) &&
					emissive_gpu_batches_run(&batches, in->tile_count, &work);
	emissive_gpu_batches_close(&batches);
	return ok ? EMISSIVE_GPU_DONE : EMISSIVE_GPU_NO_ROOM;
}
