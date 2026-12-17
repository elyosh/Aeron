#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BATCHES_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BATCHES_H

/* Runs a long list of work on the GPU in batches. While the GPU works on one
 * batch, the CPU reads the results of the batch before it and fills the next
 * one. */

#include "emissive_light_gpu.h"

#include <stdbool.h>
#include <stdint.h>

#define EMISSIVE_GPU_BATCH_BUFFERS 6u
#define EMISSIVE_GPU_BATCH_UPLOADS 4u

typedef struct EmissiveGpuBatchSizes {
	/* A buffer with a size of 0 isn't made, and stays NULL. */
	struct {
		uint64_t size;
		bool write;
	} buffers[EMISSIVE_GPU_BATCH_BUFFERS];

	uint64_t upload, download;
	uint32_t result; /* is the index of the buffer that is downloaded, from its start */
} EmissiveGpuBatchSizes;

/* Copies bytes from the upload buffer to one of the batch's buffers. */
typedef struct EmissiveGpuBatchUpload {
	uint32_t from;       /* is an offset in the upload buffer */
	uint32_t buffer, to; /* are the index of the buffer and an offset in it */
	uint32_t bytes;
} EmissiveGpuBatchUpload;

typedef struct EmissiveGpuBatch {
	uint64_t first, end; /* the batch does items [first, end) of the list */
	SDL_GPUBuffer* buffers[EMISSIVE_GPU_BATCH_BUFFERS];
	/* `fill` sets these. An upload of 0 bytes is skipped. */
	EmissiveGpuBatchUpload uploads[EMISSIVE_GPU_BATCH_UPLOADS];
	uint32_t upload_count;
	uint32_t download_bytes;
	/* Only emissive_light_gpu_batches.c uses these. */
	SDL_GPUTransferBuffer *upload, *download;
	SDL_GPUFence* fence;
} EmissiveGpuBatch;

typedef struct EmissiveGpuBatchWork {
	/* Returns the end of the batch that starts at item `first`. */
	uint64_t (*end)(void* context, uint64_t first);
	/* Writes the batch's data to `mapped`, the upload buffer, and sets the
	 * batch's uploads and download size. */
	void (*fill)(void* context, EmissiveGpuBatch* batch, uint8_t* mapped);
	/* Records the batch's dispatches. */
	void (*record)(void* context, const EmissiveGpuBatch* batch, SDL_GPUCommandBuffer* commands);
	/* Reads the batch's results from `mapped`, the download buffer. */
	void (*read)(void* context, const EmissiveGpuBatch* batch, const void* mapped);
	void* context;
} EmissiveGpuBatchWork;

typedef struct EmissiveGpuBatches {
	AeronEmissiveLightGpu* gpu;
	uint32_t result;
	EmissiveGpuBatch slots[2];
} EmissiveGpuBatches;

/* Makes the buffers, large enough for the largest batch. Returns false when
 * the GPU has no room for them. The caller holds the GPU until it closes
 * `batches`, and closes it after a failure too. */
bool emissive_gpu_batches_open(EmissiveGpuBatches* batches, AeronEmissiveLightGpu* gpu,
							   const EmissiveGpuBatchSizes* sizes);
/* Waits for the GPU, then frees the buffers. */
void emissive_gpu_batches_close(EmissiveGpuBatches* batches);

/* Does items [0, count), in order. Returns false when the GPU fails. The
 * batches before the failed one have then been read. */
bool emissive_gpu_batches_run(EmissiveGpuBatches* batches, uint64_t count, const EmissiveGpuBatchWork* work);

#endif
