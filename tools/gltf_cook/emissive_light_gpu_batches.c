#include "emissive_light_gpu_batches.h"

#include <string.h>

bool emissive_gpu_batches_open(EmissiveGpuBatches* batches, AeronEmissiveLightGpu* gpu,
							   const EmissiveGpuBatchSizes* sizes) {
	memset(batches, 0, sizeof *batches);
	batches->gpu = gpu;
	batches->result = sizes->result;
	for (int s = 0; s < 2; ++s) {
		EmissiveGpuBatch* batch = &batches->slots[s];
		for (uint32_t b = 0; b < EMISSIVE_GPU_BATCH_BUFFERS; ++b) {
			if (!sizes->buffers[b].size)
				continue;
			batch->buffers[b] =
				compute_gpu_buffer(&gpu->compute, sizes->buffers[b].size, sizes->buffers[b].write);
			if (!batch->buffers[b])
				return false;
		}
		batch->upload = compute_gpu_transfer(&gpu->compute, sizes->upload, true);
		batch->download = batch->upload ? compute_gpu_transfer(&gpu->compute, sizes->download, false) : NULL;
		if (!batch->download)
			return false;
	}
	return true;
}

static void wait_all(EmissiveGpuBatches* batches) {
	for (int s = 0; s < 2; ++s) {
		EmissiveGpuBatch* batch = &batches->slots[s];
		if (batch->fence)
			compute_gpu_wait(&batches->gpu->compute, batch->fence);
		batch->fence = NULL;
	}
}

void emissive_gpu_batches_close(EmissiveGpuBatches* batches) {
	if (!batches->gpu)
		return;
	ComputeGpu* compute = &batches->gpu->compute;
	wait_all(batches);
	for (int s = 0; s < 2; ++s) {
		EmissiveGpuBatch* batch = &batches->slots[s];
		for (uint32_t b = 0; b < EMISSIVE_GPU_BATCH_BUFFERS; ++b)
			compute_gpu_release(compute, batch->buffers[b]);
		compute_gpu_release_transfer(compute, batch->upload);
		compute_gpu_release_transfer(compute, batch->download);
	}
	memset(batches, 0, sizeof *batches);
}

static bool submit_batch(EmissiveGpuBatches* batches, EmissiveGpuBatch* batch,
						 const EmissiveGpuBatchWork* work) {
	SDL_GPUDevice* device = batches->gpu->compute.device;
	uint8_t* mapped = SDL_MapGPUTransferBuffer(device, batch->upload, false);
	if (!mapped)
		return false;
	batch->upload_count = 0;
	work->fill(work->context, batch, mapped);
	SDL_UnmapGPUTransferBuffer(device, batch->upload);

	SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(device);
	if (!commands)
		return false;
	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
	for (uint32_t u = 0; u < batch->upload_count; ++u)
		if (batch->uploads[u].bytes)
			SDL_UploadToGPUBuffer(copy,
								  &(SDL_GPUTransferBufferLocation) { batch->upload, batch->uploads[u].from },
								  &(SDL_GPUBufferRegion) { batch->buffers[batch->uploads[u].buffer],
														   batch->uploads[u].to, batch->uploads[u].bytes },
								  false);
	SDL_EndGPUCopyPass(copy);

	work->record(work->context, batch, commands);

	copy = SDL_BeginGPUCopyPass(commands);
	SDL_DownloadFromGPUBuffer(
		copy, &(SDL_GPUBufferRegion) { batch->buffers[batches->result], 0, batch->download_bytes },
		&(SDL_GPUTransferBufferLocation) { batch->download, 0 });
	SDL_EndGPUCopyPass(copy);
	batch->fence = compute_gpu_submit(commands);
	return batch->fence != NULL;
}

static bool read_batch(EmissiveGpuBatches* batches, EmissiveGpuBatch* batch,
					   const EmissiveGpuBatchWork* work) {
	ComputeGpu* compute = &batches->gpu->compute;
	const bool done = compute_gpu_wait(compute, batch->fence);
	batch->fence = NULL;
	const void* mapped = done ? SDL_MapGPUTransferBuffer(compute->device, batch->download, false) : NULL;
	if (!mapped)
		return false;
	work->read(work->context, batch, mapped);
	SDL_UnmapGPUTransferBuffer(compute->device, batch->download);
	return true;
}

bool emissive_gpu_batches_run(EmissiveGpuBatches* batches, uint64_t count, const EmissiveGpuBatchWork* work) {
	bool ok = true;
	EmissiveGpuBatch* previous = NULL;
	for (uint64_t first = 0, b = 0; ok && first < count; ++b) {
		EmissiveGpuBatch* batch = &batches->slots[b % 2];
		batch->first = first;
		batch->end = work->end(work->context, first);
		/* Submit this batch before reading the one before it, so that the GPU
		 * always has work. */
		ok = submit_batch(batches, batch, work) && (!previous || read_batch(batches, previous, work));
		previous = batch;
		first = batch->end;
	}
	ok = ok && (!previous || read_batch(batches, previous, work));
	wait_all(batches);
	return ok;
}
