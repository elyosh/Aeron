#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_H

/* The GPU of the emissive light bake (aeron_emissive_light_gpu_open): an SDL
 * GPU device of its own, the bake's compute pipelines and the denoiser's
 * weights. Bakes on several threads can share it. They take turns: a bake
 * holds it from the start of its light step to the end of its denoising, so
 * the GPU memory of only one bake is in use at a time. */

#include "emissive_light.h"

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_mutex.h>

#include <stdbool.h>
#include <stdint.h>

typedef enum EmissivePipeline {
	EMISSIVE_PIPELINE_ESTIMATE,
	EMISSIVE_PIPELINE_TOTAL,
	EMISSIVE_PIPELINE_SAMPLE,
	EMISSIVE_PIPELINE_BOUNCE,
	EMISSIVE_PIPELINE_DENOISE_INPUT,
	EMISSIVE_PIPELINE_DENOISE_CONV,
	EMISSIVE_PIPELINE_DENOISE_CONV_POOL,
	EMISSIVE_PIPELINE_DENOISE_CONV_CONCAT,
	EMISSIVE_PIPELINE_DENOISE_OUTPUT,
	EMISSIVE_PIPELINE_COUNT
} EmissivePipeline;

/* The convolutions of the denoiser's U-Net, in the order that they run. */
typedef enum EmissiveDenoiseLayer {
	EMISSIVE_ENC_CONV0,
	EMISSIVE_ENC_CONV1,
	EMISSIVE_ENC_CONV2,
	EMISSIVE_ENC_CONV3,
	EMISSIVE_ENC_CONV4,
	EMISSIVE_ENC_CONV5A,
	EMISSIVE_ENC_CONV5B,
	EMISSIVE_DEC_CONV4A,
	EMISSIVE_DEC_CONV4B,
	EMISSIVE_DEC_CONV3A,
	EMISSIVE_DEC_CONV3B,
	EMISSIVE_DEC_CONV2A,
	EMISSIVE_DEC_CONV2B,
	EMISSIVE_DEC_CONV1A,
	EMISSIVE_DEC_CONV1B,
	EMISSIVE_DEC_CONV0,
	EMISSIVE_DENOISE_LAYERS
} EmissiveDenoiseLayer;

typedef struct EmissiveConvWeights {
	SDL_GPUBuffer* weight; /* float4s of [ic][3][3][oc], oc padded to a multiple of 8 */
	SDL_GPUBuffer* bias;   /* oc padded to a multiple of 8 */
	uint32_t ic, oc;
} EmissiveConvWeights;

/* The largest GPU buffer that the bake makes. Some Vulkan drivers can't
 * bind a larger storage buffer. The tensors of the denoiser for a lightmap
 * of AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE fit. */
#define EMISSIVE_GPU_MAX_BUFFER (128u << 20)

struct AeronEmissiveLightGpu {
	SDL_GPUDevice* device;
	SDL_Mutex* lock;
	SDL_GPUComputePipeline* pipelines[EMISSIVE_PIPELINE_COUNT];
	EmissiveConvWeights layers[EMISSIVE_DENOISE_LAYERS];
	/* Bound in the slots of the buffers that a dispatch doesn't read. */
	SDL_GPUBuffer* empty;
	bool quit_video; /* the GPU started SDL's video subsystem */
};

void emissive_gpu_lock(AeronEmissiveLightGpu* gpu);
void emissive_gpu_unlock(AeronEmissiveLightGpu* gpu);

/* Makes a storage buffer for the compute shaders, writable with `write`.
 * Returns NULL when it is larger than EMISSIVE_GPU_MAX_BUFFER or when the
 * GPU has no room for it. */
SDL_GPUBuffer* emissive_gpu_buffer(AeronEmissiveLightGpu* gpu, uint64_t size, bool write);
/* Makes a transfer buffer, for uploads or for downloads. Returns NULL when
 * it is larger than EMISSIVE_GPU_MAX_BUFFER or when there is no room. */
SDL_GPUTransferBuffer* emissive_gpu_transfer(AeronEmissiveLightGpu* gpu, uint64_t size, bool upload);
/* Uploads `size` bytes to a new read-only buffer and waits. Returns NULL
 * when the GPU has no room for it or the upload fails. */
SDL_GPUBuffer* emissive_gpu_upload(AeronEmissiveLightGpu* gpu, const void* data, uint64_t size);
void emissive_gpu_release(AeronEmissiveLightGpu* gpu, SDL_GPUBuffer* buffer);
void emissive_gpu_release_transfer(AeronEmissiveLightGpu* gpu, SDL_GPUTransferBuffer* buffer);

/* Runs a dispatch of `pipeline` in a compute pass of its own: `reads` in
 * the read-only slots, `out` in the read-write slot and `params` in the
 * uniform slot. */
void emissive_gpu_dispatch(AeronEmissiveLightGpu* gpu, SDL_GPUCommandBuffer* commands,
						   EmissivePipeline pipeline, SDL_GPUBuffer* const* reads, uint32_t read_count,
						   SDL_GPUBuffer* out, const void* params, uint32_t params_size, uint32_t groups_x,
						   uint32_t groups_y, uint32_t groups_z);
/* Splits `groups` threadgroups of 64 threads into a grid that a dispatch
 * accepts. *stride is the number of threads in a row of the grid. */
void emissive_gpu_groups(uint32_t groups, uint32_t* groups_x, uint32_t* groups_y, uint32_t* stride);

/* Submits the commands. Returns their fence, or NULL on failure. */
SDL_GPUFence* emissive_gpu_submit(AeronEmissiveLightGpu* gpu, SDL_GPUCommandBuffer* commands);
/* Waits for a fence and releases it. Returns false when it is NULL or the
 * wait fails. A NULL fence is the failure of emissive_gpu_submit. */
bool emissive_gpu_wait(AeronEmissiveLightGpu* gpu, SDL_GPUFence* fence);

#endif
