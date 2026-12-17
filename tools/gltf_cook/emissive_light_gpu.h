#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_H

/* AeronEmissiveLightGpu (aeron_emissive_light_gpu_open) holds the GPU state
 * of the emissive light bake: its own SDL GPU device (compute_gpu.h), the
 * bake's compute pipelines and the denoiser's network (cnn.h). Bakes on
 * several threads can share it, and take turns: a bake holds it from the
 * start of its light step to the end of its denoising, so only one bake
 * uses GPU memory at a time. */

#include "cnn.h"
#include "compute_gpu.h"
#include "emissive_light.h"
#include "emissive_light_trace.h"
#include "envmap_gpu.h"

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_mutex.h>

#include <stdbool.h>
#include <stdint.h>

typedef enum EmissivePipeline {
	EMISSIVE_PIPELINE_ESTIMATE,
	EMISSIVE_PIPELINE_TOTAL,
	EMISSIVE_PIPELINE_SAMPLE,
	EMISSIVE_PIPELINE_ESTIMATE_OMNI,
	EMISSIVE_PIPELINE_SAMPLE_OMNI,
	EMISSIVE_PIPELINE_BOUNCE,
	EMISSIVE_PIPELINE_SKY,
	EMISSIVE_PIPELINE_RAYS,
	EMISSIVE_PIPELINE_POINTS,
	EMISSIVE_PIPELINE_DENOISE_INPUT,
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

struct AeronEmissiveLightGpu {
	ComputeGpu compute;
	SDL_Mutex* lock;
	SDL_GPUComputePipeline* pipelines[EMISSIVE_PIPELINE_COUNT];
	EnvmapGpu envmap; /* blurs the interior light's probes */
	Cnn denoiser;     /* holds the convolutions' pipelines */
	CnnConv layers[EMISSIVE_DENOISE_LAYERS];
};

typedef enum EmissiveGpuResult {
	EMISSIVE_GPU_DONE,
	EMISSIVE_GPU_NO_ROOM, /* the GPU has no room for the step, or failed */
	EMISSIVE_GPU_OUT_OF_MEMORY,
} EmissiveGpuResult;

/* Holds the triangles that stop a tracer's rays, on the GPU
 * (emissive_trace_gpu_scene). */
typedef struct EmissiveGpuScene {
	SDL_GPUBuffer* bvh;
	uint32_t tris_at, masked_at, alpha_at;
} EmissiveGpuScene;

void emissive_gpu_lock(AeronEmissiveLightGpu* gpu);
void emissive_gpu_unlock(AeronEmissiveLightGpu* gpu);

/* Builds and uploads the scene. The caller holds the GPU until it closes the
 * scene. After a failure, `scene` is closed. */
EmissiveGpuResult emissive_gpu_scene_open(AeronEmissiveLightGpu* gpu, const EmissiveTracer* tracer,
										  EmissiveGpuScene* scene);
/* Does nothing when the scene is zeroed or already closed. */
void emissive_gpu_scene_close(AeronEmissiveLightGpu* gpu, EmissiveGpuScene* scene);

/* Records a dispatch of `pipeline` (compute_gpu_dispatch). */
void emissive_gpu_dispatch(AeronEmissiveLightGpu* gpu, SDL_GPUCommandBuffer* commands,
						   EmissivePipeline pipeline, SDL_GPUBuffer* const* reads, uint32_t read_count,
						   SDL_GPUBuffer* out, const void* params, uint32_t params_size, uint32_t groups_x,
						   uint32_t groups_y, uint32_t groups_z);

#endif
