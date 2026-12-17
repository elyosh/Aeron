#include "emissive_light_gpu.h"

#include "tool_log.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] emissive light: "

/* CMakeLists.txt embeds the bake's shaders in the library. */
extern const ComputeShaders emissive_shaders;

typedef struct PipelineInfo {
	const char* name;
	uint32_t reads;
} PipelineInfo;

static const PipelineInfo PIPELINES[EMISSIVE_PIPELINE_COUNT] = {
	[EMISSIVE_PIPELINE_ESTIMATE] = { "emissive_light_estimate", 8 },
	[EMISSIVE_PIPELINE_TOTAL] = { "emissive_light_total", 8 },
	[EMISSIVE_PIPELINE_SAMPLE] = { "emissive_light_sample", 8 },
	[EMISSIVE_PIPELINE_ESTIMATE_OMNI] = { "emissive_light_estimate_omni", 8 },
	[EMISSIVE_PIPELINE_SAMPLE_OMNI] = { "emissive_light_sample_omni", 8 },
	[EMISSIVE_PIPELINE_BOUNCE] = { "emissive_light_bounce", 4 },
	[EMISSIVE_PIPELINE_SKY] = { "emissive_light_sky", 3 },
	[EMISSIVE_PIPELINE_RAYS] = { "emissive_light_rays", 2 },
	[EMISSIVE_PIPELINE_POINTS] = { "emissive_light_points", 3 },
	[EMISSIVE_PIPELINE_DENOISE_INPUT] = { "emissive_light_denoise_input", 1 },
	[EMISSIVE_PIPELINE_DENOISE_OUTPUT] = { "emissive_light_denoise_output", 1 },
};

/* Lists the layers' tensor names in the weights file, with their input and
 * output channels. A layer after an upsampling reads the upsampled channels
 * first, then the skip connection's channels. */
static const struct {
	const char* name;
	uint32_t c0, c1, oc;
} LAYERS[EMISSIVE_DENOISE_LAYERS] = {
	{ "enc_conv0", 3, 0, 32 },     { "enc_conv1", 32, 0, 32 },    { "enc_conv2", 32, 0, 48 },
	{ "enc_conv3", 48, 0, 64 },    { "enc_conv4", 64, 0, 80 },    { "enc_conv5a", 80, 0, 96 },
	{ "enc_conv5b", 96, 0, 96 },   { "dec_conv4a", 96, 64, 112 }, { "dec_conv4b", 112, 0, 112 },
	{ "dec_conv3a", 112, 48, 96 }, { "dec_conv3b", 96, 0, 96 },   { "dec_conv2a", 96, 32, 64 },
	{ "dec_conv2b", 64, 0, 64 },   { "dec_conv1a", 64, 3, 64 },   { "dec_conv1b", 64, 0, 32 },
	{ "dec_conv0", 32, 0, 3 },
};

void emissive_gpu_lock(AeronEmissiveLightGpu* gpu) { SDL_LockMutex(gpu->lock); }

void emissive_gpu_unlock(AeronEmissiveLightGpu* gpu) { SDL_UnlockMutex(gpu->lock); }

EmissiveGpuResult emissive_gpu_scene_open(AeronEmissiveLightGpu* gpu, const EmissiveTracer* tracer,
										  EmissiveGpuScene* scene) {
	memset(scene, 0, sizeof *scene);
	EmissiveTraceGpuScene data;
	if (!emissive_trace_gpu_scene(tracer, &data))
		return EMISSIVE_GPU_OUT_OF_MEMORY;
	*scene = (EmissiveGpuScene) {
		.bvh = compute_gpu_upload(&gpu->compute, data.data, data.size * 16),
		.tris_at = data.tris_at,
		.masked_at = data.masked_at,
		.alpha_at = data.alpha_at,
	};
	free(data.data);
	return scene->bvh ? EMISSIVE_GPU_DONE : EMISSIVE_GPU_NO_ROOM;
}

void emissive_gpu_scene_close(AeronEmissiveLightGpu* gpu, EmissiveGpuScene* scene) {
	compute_gpu_release(&gpu->compute, scene->bvh);
	memset(scene, 0, sizeof *scene);
}

void emissive_gpu_dispatch(AeronEmissiveLightGpu* gpu, SDL_GPUCommandBuffer* commands,
						   EmissivePipeline pipeline, SDL_GPUBuffer* const* reads, uint32_t read_count,
						   SDL_GPUBuffer* out, const void* params, uint32_t params_size, uint32_t groups_x,
						   uint32_t groups_y, uint32_t groups_z) {
	compute_gpu_dispatch(commands, gpu->pipelines[pipeline], reads, read_count, out, params, params_size,
						 groups_x, groups_y, groups_z);
}

AeronEmissiveLightGpu* aeron_emissive_light_gpu_open(const void* denoiser, size_t size) {
	AeronEmissiveLightGpu* gpu = calloc(1, sizeof *gpu);
	const char* problem = NULL;
	if (!gpu) {
		problem = "out of memory";
		goto fail;
	}
	gpu->lock = SDL_CreateMutex();
	if (!gpu->lock ||
		!compute_gpu_open(&gpu->compute, compute_shader_formats(&emissive_shaders, PIPELINES[0].name))) {
		problem = SDL_GetError();
		goto fail;
	}
	for (int p = 0; p < EMISSIVE_PIPELINE_COUNT; ++p) {
		gpu->pipelines[p] = compute_gpu_pipeline(&gpu->compute, &emissive_shaders, PIPELINES[p].name,
												 PIPELINES[p].reads, 64, 1);
		if (!gpu->pipelines[p]) {
			problem = SDL_GetError();
			goto fail;
		}
	}
	if (!envmap_gpu_open(&gpu->envmap, &gpu->compute)) {
		problem = SDL_GetError();
		goto fail;
	}
	const uint32_t kinds = 1u << CNN_CONV | 1u << CNN_CONV_POOL | 1u << CNN_CONV_UP_CAT;
	if (!cnn_open(&gpu->denoiser, &gpu->compute, kinds, CNN_HALF_VALUES)) {
		problem = SDL_GetError();
		goto fail;
	}
	/* Every layer has a ReLU, as in Open Image Denoise. */
	for (int l = 0; l < EMISSIVE_DENOISE_LAYERS; ++l) {
		if (!cnn_load_conv(&gpu->compute, denoiser, size, LAYERS[l].name, LAYERS[l].c0, LAYERS[l].c1,
						   LAYERS[l].oc, &gpu->layers[l])) {
			problem = SDL_GetError();
			goto fail;
		}
		gpu->layers[l].relu = true;
	}
	return gpu;
fail:
	ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "can't find a GPU that the bake can use (%s)",
				  problem && *problem ? problem : "unknown error");
	aeron_emissive_light_gpu_close(gpu);
	return NULL;
}

void aeron_emissive_light_gpu_close(AeronEmissiveLightGpu* gpu) {
	if (!gpu)
		return;
	if (gpu->compute.device) {
		for (int l = 0; l < EMISSIVE_DENOISE_LAYERS; ++l)
			cnn_free_conv(&gpu->compute, &gpu->layers[l]);
		cnn_close(&gpu->denoiser);
		envmap_gpu_close(&gpu->envmap);
		for (int p = 0; p < EMISSIVE_PIPELINE_COUNT; ++p)
			if (gpu->pipelines[p])
				SDL_ReleaseGPUComputePipeline(gpu->compute.device, gpu->pipelines[p]);
	}
	compute_gpu_close(&gpu->compute);
	if (gpu->lock)
		SDL_DestroyMutex(gpu->lock);
	free(gpu);
}
