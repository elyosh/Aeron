#include "bcn_gpu.h"

#include "bc6h_codec.h"
#include "compute_gpu.h"
#include "envmap.h"

#include <SDL3/SDL.h>

#include <stdlib.h>
#include <string.h>

extern const ComputeShaders bcn_gpu_shaders;

enum {
	BATCH_BLOCKS = 65536, /* one dispatch encodes up to this many blocks */
	GROUP_BLOCKS = 64,    /* must match numthreads in the shaders */
	BATCHES = 8,          /* this many batches can be on the GPU at once */
	OUT_BYTES = 16,
	BC6H_TASK_BLOCKS = 1024, /* one task converts up to this many blocks to half floats */
};

static const struct {
	const char* shader;
	uint32_t block_bytes; /* counts the input pixels, not the encoded block */
} CODECS[] = {
	[BCN_GPU_BC7] = { "bcn_gpu_bc7", 64 },
	[BCN_GPU_BC6H] = { "bcn_gpu_bc6h", BC6H_HALF_BLOCK * sizeof(uint16_t) },
};

/* This must match the cbuffer in the shaders. */
typedef struct Params {
	uint32_t block_count, zero, pad[2];
} Params;

/* A thread owns a batch from take_batch to finish_batch. */
typedef struct Batch {
	SDL_GPUTransferBuffer* upload;
	SDL_GPUTransferBuffer* download;
	SDL_GPUBuffer* source;
	SDL_GPUBuffer* encoded;
	bool taken; /* `lock` protects this */
	/* start_batch sets these. */
	size_t first;
	uint32_t count;
	SDL_GPUFence* fence;
} Batch;

struct AeronBcnGpu {
	ComputeGpu gpu;
	BcnGpuCodec codec;
	SDL_GPUComputePipeline* pipeline;
	SDL_Mutex* lock;
	SDL_Condition* freed; /* is signaled when a batch becomes free */
	Batch batches[BATCHES];
};

/* Writes the pixels of `count` blocks, from block `first`, to `out`. */
typedef void (*FillBlocks)(const void* context, size_t first, uint32_t count, void* out);

AeronBcnGpu* aeron_bcn_gpu_open(BcnGpuCodec codec) {
	AeronBcnGpu* gpu = calloc(1, sizeof *gpu);
	if (!gpu) {
		SDL_OutOfMemory();
		return NULL;
	}
	gpu->codec = codec;
	const char* shader = CODECS[codec].shader;
	bool ok = (gpu->lock = SDL_CreateMutex()) && (gpu->freed = SDL_CreateCondition()) &&
			  compute_gpu_open(&gpu->gpu, compute_shader_formats(&bcn_gpu_shaders, shader)) &&
			  (gpu->pipeline = compute_gpu_pipeline(&gpu->gpu, &bcn_gpu_shaders, shader, 1, GROUP_BLOCKS, 1));
	const uint64_t source_bytes = (uint64_t)BATCH_BLOCKS * CODECS[codec].block_bytes;
	const uint64_t out_bytes = (uint64_t)BATCH_BLOCKS * OUT_BYTES;
	for (int i = 0; ok && i < BATCHES; ++i) {
		Batch* b = &gpu->batches[i];
		ok = (b->upload = compute_gpu_transfer(&gpu->gpu, source_bytes, true)) &&
			 (b->download = compute_gpu_transfer(&gpu->gpu, out_bytes, false)) &&
			 (b->source = compute_gpu_buffer(&gpu->gpu, source_bytes, false)) &&
			 (b->encoded = compute_gpu_buffer(&gpu->gpu, out_bytes, true));
	}
	if (ok)
		return gpu;
	/* Closing can set another error, so keep the reason. */
	char reason[256];
	SDL_strlcpy(reason, SDL_GetError(), sizeof reason);
	aeron_bcn_gpu_close(gpu);
	SDL_SetError("%s", reason);
	return NULL;
}

void aeron_bcn_gpu_close(AeronBcnGpu* gpu) {
	if (!gpu)
		return;
	if (gpu->gpu.device) {
		for (int i = 0; i < BATCHES; ++i) {
			compute_gpu_release_transfer(&gpu->gpu, gpu->batches[i].upload);
			compute_gpu_release_transfer(&gpu->gpu, gpu->batches[i].download);
			compute_gpu_release(&gpu->gpu, gpu->batches[i].source);
			compute_gpu_release(&gpu->gpu, gpu->batches[i].encoded);
		}
		if (gpu->pipeline)
			SDL_ReleaseGPUComputePipeline(gpu->gpu.device, gpu->pipeline);
	}
	compute_gpu_close(&gpu->gpu);
	SDL_DestroyCondition(gpu->freed);
	SDL_DestroyMutex(gpu->lock);
	free(gpu);
}

const char* aeron_bcn_gpu_name(const AeronBcnGpu* gpu) {
	return SDL_GetStringProperty(SDL_GetGPUDeviceProperties(gpu->gpu.device), SDL_PROP_GPU_DEVICE_NAME_STRING,
								 "unknown");
}

/* When no batch is free, this waits for one if `wait` is set, and returns NULL
 * otherwise. */
static Batch* take_batch(AeronBcnGpu* gpu, bool wait) {
	Batch* found = NULL;
	SDL_LockMutex(gpu->lock);
	for (;;) {
		for (int i = 0; i < BATCHES && !found; ++i)
			if (!gpu->batches[i].taken)
				found = &gpu->batches[i];
		if (found || !wait)
			break;
		SDL_WaitCondition(gpu->freed, gpu->lock);
	}
	if (found)
		found->taken = true;
	SDL_UnlockMutex(gpu->lock);
	return found;
}

/* On failure, the fence of the batch is NULL. finish_batch must still be called,
 * to free the batch. */
static bool start_batch(AeronBcnGpu* gpu, Batch* b, FillBlocks fill, const void* context, size_t first,
						uint32_t count) {
	const uint32_t source_bytes = count * CODECS[gpu->codec].block_bytes;
	b->first = first;
	b->count = count;
	b->fence = NULL;
	void* mapped = SDL_MapGPUTransferBuffer(gpu->gpu.device, b->upload, false);
	if (!mapped)
		return false;
	fill(context, first, count, mapped);
	SDL_UnmapGPUTransferBuffer(gpu->gpu.device, b->upload);

	SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(gpu->gpu.device);
	if (!commands)
		return false;
	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
	SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { b->upload, 0 },
						  &(SDL_GPUBufferRegion) { b->source, 0, source_bytes }, false);
	SDL_EndGPUCopyPass(copy);
	const Params params = { .block_count = count };
	compute_gpu_dispatch(commands, gpu->pipeline, &b->source, 1, b->encoded, &params, sizeof params,
						 (count + GROUP_BLOCKS - 1) / GROUP_BLOCKS, 1, 1);
	copy = SDL_BeginGPUCopyPass(commands);
	SDL_DownloadFromGPUBuffer(copy, &(SDL_GPUBufferRegion) { b->encoded, 0, count * OUT_BYTES },
							  &(SDL_GPUTransferBufferLocation) { b->download, 0 });
	SDL_EndGPUCopyPass(copy);
	b->fence = compute_gpu_submit(commands);
	return b->fence != NULL;
}

/* Waits for the batch, copies its blocks and frees it. `out` points to the first
 * block of the whole image, not of the batch. */
static bool finish_batch(AeronBcnGpu* gpu, Batch* b, uint8_t* out) {
	bool ok = compute_gpu_wait(&gpu->gpu, b->fence);
	b->fence = NULL;
	const void* mapped = ok ? SDL_MapGPUTransferBuffer(gpu->gpu.device, b->download, false) : NULL;
	ok = mapped != NULL;
	if (ok) {
		memcpy(out + b->first * OUT_BYTES, mapped, (size_t)b->count * OUT_BYTES);
		SDL_UnmapGPUTransferBuffer(gpu->gpu.device, b->download);
	}
	SDL_LockMutex(gpu->lock);
	b->taken = false;
	SDL_SignalCondition(gpu->freed);
	SDL_UnlockMutex(gpu->lock);
	return ok;
}

static bool encode(AeronBcnGpu* gpu, FillBlocks fill, const void* context, size_t count, uint8_t* out) {
	/* This queue holds the batches that this call has on the GPU. The oldest
	 * one is at `head`. */
	Batch* running[BATCHES];
	int head = 0, running_count = 0;
	size_t next = 0;
	bool ok = true;
	while ((ok && next < count) || running_count) {
		if (ok && next < count) {
			/* Only wait for a free batch when this call has none. Otherwise,
			 * threads that each have some batches could wait for each other
			 * forever. */
			Batch* b = take_batch(gpu, running_count == 0);
			if (b) {
				const size_t left = count - next;
				const uint32_t size = left < BATCH_BLOCKS ? (uint32_t)left : BATCH_BLOCKS;
				ok = start_batch(gpu, b, fill, context, next, size);
				next += size;
				running[(head + running_count++) % BATCHES] = b;
				continue;
			}
		}
		Batch* oldest = running[head];
		head = (head + 1) % BATCHES;
		--running_count;
		ok = finish_batch(gpu, oldest, out) && ok;
	}
	return ok;
}

static void fill_bc7(const void* context, size_t first, uint32_t count, void* out) {
	memcpy(out, (const uint8_t*)context + first * 64u, (size_t)count * 64u);
}

bool aeron_bcn_gpu_encode_bc7(AeronBcnGpu* gpu, const uint8_t* blocks, size_t count, uint8_t* out) {
	if (gpu->codec != BCN_GPU_BC7)
		return SDL_SetError("this GPU encoder isn't for BC7");
	return encode(gpu, fill_bc7, blocks, count, out);
}

typedef struct HalfImage {
	const float* rgb;
	int w, h, jobs;
} HalfImage;

typedef struct HalfTask {
	const HalfImage* image;
	size_t first;
	uint32_t count;
	uint16_t* out;
} HalfTask;

static void half_task(void* context, int index) {
	const HalfTask* t = context;
	const uint32_t from = (uint32_t)index * BC6H_TASK_BLOCKS;
	const uint32_t count = t->count - from < BC6H_TASK_BLOCKS ? t->count - from : BC6H_TASK_BLOCKS;
	bc6h_codec_half_blocks(t->out + (size_t)from * BC6H_HALF_BLOCK, t->image->rgb, t->image->w, t->image->h,
						   t->first + from, count);
}

static void fill_bc6h(const void* context, size_t first, uint32_t count, void* out) {
	HalfTask task = { context, first, count, out };
	envmap_parallel_for((int)((count + BC6H_TASK_BLOCKS - 1) / BC6H_TASK_BLOCKS), task.image->jobs, half_task,
						&task);
}

bool aeron_bcn_gpu_encode_bc6h_image(AeronBcnGpu* gpu, const float* rgb, int w, int h, int jobs,
									 uint8_t* out) {
	if (gpu->codec != BCN_GPU_BC6H)
		return SDL_SetError("this GPU encoder isn't for BC6H");
	if (w < 1 || h < 1)
		return SDL_SetError("the image is empty");
	const HalfImage image = { rgb, w, h, jobs };
	return encode(gpu, fill_bc6h, &image, bc6h_codec_image_size(w, h) / OUT_BYTES, out);
}
