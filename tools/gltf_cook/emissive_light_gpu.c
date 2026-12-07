#include "emissive_light_gpu.h"

#include "emissive_light_shaders.h"
#include "tool_log.h"

#include "aeron/gpu_device.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] emissive light: "
/* Output channels are padded to a multiple of this, the number that a
 * thread of the convolution shader computes. */
#define CONV_OC_BLOCK 8u

typedef struct ShaderFormat {
	SDL_GPUShaderFormat format;
	const char* name;
	const char* entrypoint;
} ShaderFormat;

static const ShaderFormat FORMATS[] = {
	{ SDL_GPU_SHADERFORMAT_MSL, "msl", "main0" },
	{ SDL_GPU_SHADERFORMAT_SPIRV, "spv", "main" },
	{ SDL_GPU_SHADERFORMAT_DXIL, "dxil", "main" },
};

typedef struct PipelineInfo {
	const char* name;
	/* The build with 16-bit values, which the bake takes when the GPU has
	 * 16-bit shader types and the pipeline can be made. */
	const char* half_name;
	uint32_t reads;
	uint32_t threads_x, threads_y;
} PipelineInfo;

static const PipelineInfo PIPELINES[EMISSIVE_PIPELINE_COUNT] = {
	[EMISSIVE_PIPELINE_ESTIMATE] = { "emissive_light_estimate", NULL, 7, 64, 1 },
	[EMISSIVE_PIPELINE_TOTAL] = { "emissive_light_total", NULL, 7, 64, 1 },
	[EMISSIVE_PIPELINE_SAMPLE] = { "emissive_light_sample", NULL, 7, 64, 1 },
	[EMISSIVE_PIPELINE_BOUNCE] = { "emissive_light_bounce", NULL, 3, 64, 1 },
	[EMISSIVE_PIPELINE_DENOISE_INPUT] = { "emissive_light_denoise_input", NULL, 1, 64, 1 },
	[EMISSIVE_PIPELINE_DENOISE_CONV] = { "emissive_light_denoise_conv", "emissive_light_denoise_conv_half", 4,
										 8, 8 },
	[EMISSIVE_PIPELINE_DENOISE_CONV_POOL] = { "emissive_light_denoise_conv_pool",
											  "emissive_light_denoise_conv_pool_half", 4, 8, 8 },
	[EMISSIVE_PIPELINE_DENOISE_CONV_CONCAT] = { "emissive_light_denoise_conv_concat",
												"emissive_light_denoise_conv_concat_half", 4, 8, 8 },
	[EMISSIVE_PIPELINE_DENOISE_OUTPUT] = { "emissive_light_denoise_output", NULL, 1, 64, 1 },
};

/* The names of the layers' tensors in the weights file. */
static const char* const LAYER_NAMES[EMISSIVE_DENOISE_LAYERS] = {
	"enc_conv0",  "enc_conv1",  "enc_conv2",  "enc_conv3",  "enc_conv4",  "enc_conv5a",
	"enc_conv5b", "dec_conv4a", "dec_conv4b", "dec_conv3a", "dec_conv3b", "dec_conv2a",
	"dec_conv2b", "dec_conv1a", "dec_conv1b", "dec_conv0",
};

void emissive_gpu_lock(AeronEmissiveLightGpu* gpu) { SDL_LockMutex(gpu->lock); }

void emissive_gpu_unlock(AeronEmissiveLightGpu* gpu) { SDL_UnlockMutex(gpu->lock); }

SDL_GPUBuffer* emissive_gpu_buffer(AeronEmissiveLightGpu* gpu, uint64_t size, bool write) {
	if (size > EMISSIVE_GPU_MAX_BUFFER)
		return NULL;
	const SDL_GPUBufferCreateInfo info = {
		.usage = write ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE
					   : SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ,
		.size = size ? (uint32_t)size : 16u,
	};
	return SDL_CreateGPUBuffer(gpu->device, &info);
}

SDL_GPUTransferBuffer* emissive_gpu_transfer(AeronEmissiveLightGpu* gpu, uint64_t size, bool upload) {
	if (size > EMISSIVE_GPU_MAX_BUFFER)
		return NULL;
	const SDL_GPUTransferBufferCreateInfo info = {
		.usage = upload ? SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD : SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
		.size = size ? (uint32_t)size : 16u,
	};
	return SDL_CreateGPUTransferBuffer(gpu->device, &info);
}

void emissive_gpu_release(AeronEmissiveLightGpu* gpu, SDL_GPUBuffer* buffer) {
	if (buffer)
		SDL_ReleaseGPUBuffer(gpu->device, buffer);
}

void emissive_gpu_release_transfer(AeronEmissiveLightGpu* gpu, SDL_GPUTransferBuffer* buffer) {
	if (buffer)
		SDL_ReleaseGPUTransferBuffer(gpu->device, buffer);
}

SDL_GPUBuffer* emissive_gpu_upload(AeronEmissiveLightGpu* gpu, const void* data, uint64_t size) {
	SDL_GPUBuffer* buffer = emissive_gpu_buffer(gpu, size, false);
	SDL_GPUTransferBuffer* transfer = buffer ? emissive_gpu_transfer(gpu, size, true) : NULL;
	void* mapped = transfer ? SDL_MapGPUTransferBuffer(gpu->device, transfer, false) : NULL;
	bool ok = mapped != NULL;
	if (ok) {
		memcpy(mapped, data, size);
		SDL_UnmapGPUTransferBuffer(gpu->device, transfer);
		SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(gpu->device);
		ok = commands != NULL;
		if (ok) {
			SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
			SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { transfer, 0 },
								  &(SDL_GPUBufferRegion) { buffer, 0, (uint32_t)size }, false);
			SDL_EndGPUCopyPass(copy);
			ok = emissive_gpu_wait(gpu, emissive_gpu_submit(gpu, commands));
		}
	}
	emissive_gpu_release_transfer(gpu, transfer);
	if (!ok) {
		emissive_gpu_release(gpu, buffer);
		return NULL;
	}
	return buffer;
}

void emissive_gpu_dispatch(AeronEmissiveLightGpu* gpu, SDL_GPUCommandBuffer* commands,
						   EmissivePipeline pipeline, SDL_GPUBuffer* const* reads, uint32_t read_count,
						   SDL_GPUBuffer* out, const void* params, uint32_t params_size, uint32_t groups_x,
						   uint32_t groups_y, uint32_t groups_z) {
	if (!groups_x || !groups_y || !groups_z)
		return;
	const SDL_GPUStorageBufferReadWriteBinding binding = { .buffer = out, .cycle = false };
	SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, NULL, 0, &binding, 1);
	SDL_BindGPUComputePipeline(pass, gpu->pipelines[pipeline]);
	SDL_BindGPUComputeStorageBuffers(pass, 0, reads, read_count);
	SDL_PushGPUComputeUniformData(commands, 0, params, params_size);
	SDL_DispatchGPUCompute(pass, groups_x, groups_y, groups_z);
	SDL_EndGPUComputePass(pass);
}

void emissive_gpu_groups(uint32_t groups, uint32_t* groups_x, uint32_t* groups_y, uint32_t* stride) {
	/* Dispatches allow 65535 groups along each axis. */
	*groups_x = groups < 4096u ? groups : 4096u;
	*groups_y = *groups_x ? (groups + *groups_x - 1) / *groups_x : 0;
	*stride = *groups_x * 64u;
}

SDL_GPUFence* emissive_gpu_submit(AeronEmissiveLightGpu* gpu, SDL_GPUCommandBuffer* commands) {
	(void)gpu;
	return SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
}

bool emissive_gpu_wait(AeronEmissiveLightGpu* gpu, SDL_GPUFence* fence) {
	if (!fence)
		return false;
	const bool ok = SDL_WaitForGPUFences(gpu->device, true, &fence, 1);
	SDL_ReleaseGPUFence(gpu->device, fence);
	return ok;
}

/* ---- The denoiser's weights ---------------------------------------------- */

static float half_to_float(uint16_t h) {
	const uint32_t sign = (uint32_t)(h & 0x8000u) << 16, exponent = (h >> 10) & 0x1Fu, mantissa = h & 0x3FFu;
	uint32_t bits;
	if (exponent == 0) {
		if (mantissa == 0) {
			bits = sign;
		} else {
			/* A subnormal: shift the mantissa up until its leading 1 is
			 * the implicit bit. */
			int shift = 0;
			uint32_t m = mantissa;
			while (!(m & 0x400u)) {
				m <<= 1;
				++shift;
			}
			bits = sign | (uint32_t)(127 - 15 + 1 - shift) << 23 | (m & 0x3FFu) << 13;
		}
	} else if (exponent == 31) {
		bits = sign | 0x7F800000u | mantissa << 13;
	} else {
		bits = sign | (exponent + 127 - 15) << 23 | mantissa << 13;
	}
	float f;
	memcpy(&f, &bits, sizeof f);
	return f;
}

typedef struct TzaTensor {
	uint32_t dims[4];
	uint32_t rank;
	char type; /* 'h' for half floats, 'f' for floats */
	const uint8_t* data;
	uint64_t count;
} TzaTensor;

/* Finds tensor `name` in a TZA file (version 2): a header with the magic
 * 0x41D7, the version and the offset of the table at byte 4, then per
 * tensor its name, rank, dims, layout, type and the offset of its data. All
 * numbers are little endian. */
static bool tza_find(const uint8_t* file, size_t size, const char* name, TzaTensor* out) {
	uint64_t table;
	uint32_t count;
	if (size < 12 || file[0] != 0xD7 || file[1] != 0x41 || file[2] != 2)
		return false;
	memcpy(&table, file + 4, 8);
	if (table > size - 4)
		return false;
	memcpy(&count, file + table, 4);
	const uint8_t* at = file + table + 4;
	const uint8_t* end = file + size;
	const size_t name_length = strlen(name);
	for (uint32_t i = 0; i < count; ++i) {
		uint16_t length;
		if (end - at < 2)
			return false;
		memcpy(&length, at, 2);
		at += 2;
		if (end - at < (ptrdiff_t)length + 1)
			return false;
		const bool match = length == name_length && memcmp(at, name, length) == 0;
		at += length;
		const uint32_t rank = *at++;
		if (rank > 4 || end - at < (ptrdiff_t)(4 * rank + rank + 1 + 8))
			return false;
		TzaTensor t = { .rank = rank, .count = 1 };
		for (uint32_t d = 0; d < rank; ++d) {
			memcpy(&t.dims[d], at, 4);
			at += 4;
			t.count *= t.dims[d];
		}
		at += rank; /* the layout */
		t.type = (char)*at++;
		uint64_t offset;
		memcpy(&offset, at, 8);
		at += 8;
		if (!match)
			continue;
		const uint64_t bytes = t.count * (t.type == 'h' ? 2u : 4u);
		if ((t.type != 'h' && t.type != 'f') || offset > size || bytes > size - offset)
			return false;
		t.data = file + offset;
		*out = t;
		return true;
	}
	return false;
}

static float tza_value(const TzaTensor* t, uint64_t i) {
	if (t->type == 'h') {
		uint16_t h;
		memcpy(&h, t->data + 2 * i, 2);
		return half_to_float(h);
	}
	float f;
	memcpy(&f, t->data + 4 * i, 4);
	return f;
}

/* The input and output channels of each layer. A layer that follows an
 * upsampling takes the upsampled channels, then the skip connection's. */
static const uint32_t LAYER_CHANNELS[EMISSIVE_DENOISE_LAYERS][2] = {
	{ 3, 32 },    { 32, 32 },  { 32, 48 }, { 48, 64 },  { 64, 80 }, { 80, 96 }, { 96, 96 }, { 160, 112 },
	{ 112, 112 }, { 160, 96 }, { 96, 96 }, { 128, 64 }, { 64, 64 }, { 67, 64 }, { 64, 32 }, { 32, 3 },
};

/* Loads the weights and biases of the layers, in the layout of the
 * convolution shader. */
static bool load_weights(AeronEmissiveLightGpu* gpu) {
	const uint8_t* file = emissive_denoise_weights;
	const size_t size = emissive_denoise_weights_size;
	for (int l = 0; l < EMISSIVE_DENOISE_LAYERS; ++l) {
		char name[32];
		TzaTensor w, b;
		snprintf(name, sizeof name, "%s.weight", LAYER_NAMES[l]);
		if (!tza_find(file, size, name, &w) || w.rank != 4 || w.dims[2] != 3 || w.dims[3] != 3)
			return false;
		snprintf(name, sizeof name, "%s.bias", LAYER_NAMES[l]);
		if (!tza_find(file, size, name, &b) || b.rank != 1 || b.dims[0] != w.dims[0])
			return false;
		const uint32_t oc = w.dims[0], ic = w.dims[1];
		if (ic != LAYER_CHANNELS[l][0] || oc != LAYER_CHANNELS[l][1])
			return false;
		const uint32_t padded = (oc + CONV_OC_BLOCK - 1) / CONV_OC_BLOCK * CONV_OC_BLOCK;
		float* weights = calloc((size_t)ic * 9 * padded, sizeof *weights);
		float* biases = calloc(padded, sizeof *biases);
		bool ok = weights && biases;
		for (uint32_t o = 0; ok && o < oc; ++o) {
			biases[o] = tza_value(&b, o);
			for (uint32_t i = 0; i < ic; ++i)
				for (uint32_t k = 0; k < 9; ++k)
					weights[((size_t)i * 9 + k) * padded + o] = tza_value(&w, ((uint64_t)o * ic + i) * 9 + k);
		}
		EmissiveConvWeights* layer = &gpu->layers[l];
		layer->ic = ic;
		layer->oc = oc;
		if (ok) {
			layer->weight =
				emissive_gpu_upload(gpu, weights, (uint64_t)ic * 9 * padded * sizeof *weights);
			layer->bias = emissive_gpu_upload(gpu, biases, (uint64_t)padded * sizeof *biases);
			ok = layer->weight && layer->bias;
		}
		free(weights);
		free(biases);
		if (!ok)
			return false;
	}
	return true;
}

/* ---- Opening and closing ------------------------------------------------- */

static const EmissiveShaderCode* find_code(const char* name, const char* format) {
	for (unsigned i = 0; i < emissive_shader_code_count; ++i)
		if (strcmp(emissive_shader_codes[i].name, name) == 0 &&
			strcmp(emissive_shader_codes[i].format, format) == 0)
			return &emissive_shader_codes[i];
	return NULL;
}

/* Makes the pipeline of `info` from the shader `name`. Returns NULL when the
 * shader isn't built or the GPU refuses it. */
static SDL_GPUComputePipeline* make_pipeline(AeronEmissiveLightGpu* gpu, const ShaderFormat* format,
											 const PipelineInfo* info, const char* name) {
	const EmissiveShaderCode* code = find_code(name, format->name);
	if (!code) {
		SDL_SetError("the shader %s is missing", name);
		return NULL;
	}
	const SDL_GPUComputePipelineCreateInfo create = {
		.code_size = *code->size,
		.code = code->code,
		.entrypoint = format->entrypoint,
		.format = format->format,
		.num_readonly_storage_buffers = info->reads,
		.num_readwrite_storage_buffers = 1,
		.num_uniform_buffers = 1,
		.threadcount_x = info->threads_x,
		.threadcount_y = info->threads_y,
		.threadcount_z = 1,
	};
	return SDL_CreateGPUComputePipeline(gpu->device, &create);
}

AeronEmissiveLightGpu* aeron_emissive_light_gpu_open(void) {
	SDL_GPUShaderFormat built = 0;
	for (size_t f = 0; f < sizeof FORMATS / sizeof *FORMATS; ++f)
		if (find_code(PIPELINES[0].name, FORMATS[f].name))
			built |= FORMATS[f].format;
	AeronEmissiveLightGpu* gpu = calloc(1, sizeof *gpu);
	const char* problem = NULL;
	if (!gpu) {
		problem = "out of memory";
		goto fail;
	}
	if (!SDL_WasInit(SDL_INIT_VIDEO)) {
		if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
			problem = SDL_GetError();
			goto fail;
		}
		gpu->quit_video = true;
	}
	int half = 0;
	gpu->device = Aeron_CreateSeparateGPUDevice(built, &half);
	gpu->lock = SDL_CreateMutex();
	if (!gpu->device || !gpu->lock) {
		problem = SDL_GetError();
		goto fail;
	}
	const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(gpu->device);
	const ShaderFormat* format = NULL;
	for (size_t f = 0; f < sizeof FORMATS / sizeof *FORMATS && !format; ++f)
		if (built & supported & FORMATS[f].format)
			format = &FORMATS[f];
	if (!format) {
		problem = "the GPU takes none of the built shader formats";
		goto fail;
	}
	/* A Direct3D 12 GPU without 16-bit shader types refuses the 16-bit builds,
	 * though Aeron_CreateSeparateGPUDevice can't tell. Both builds read and
	 * write the same tensors, so pipelines of the two can work together. */
	for (int p = 0; p < EMISSIVE_PIPELINE_COUNT; ++p) {
		const PipelineInfo* info = &PIPELINES[p];
		if (half && info->half_name)
			gpu->pipelines[p] = make_pipeline(gpu, format, info, info->half_name);
		if (!gpu->pipelines[p])
			gpu->pipelines[p] = make_pipeline(gpu, format, info, info->name);
		if (!gpu->pipelines[p]) {
			problem = SDL_GetError();
			goto fail;
		}
	}
	gpu->empty = emissive_gpu_buffer(gpu, 256, true);
	if (!gpu->empty) {
		problem = SDL_GetError();
		goto fail;
	}
	if (!load_weights(gpu)) {
		problem = "the denoiser's weights don't load";
		goto fail;
	}
	return gpu;
fail:
	ToolLog_Write(TOOL_LOG_WARNING,
				  LOG_PREFIX "no GPU that the bake can use (%s), so models get no emissive light",
				  problem && *problem ? problem : "unknown error");
	aeron_emissive_light_gpu_close(gpu);
	return NULL;
}

void aeron_emissive_light_gpu_close(AeronEmissiveLightGpu* gpu) {
	if (!gpu)
		return;
	if (gpu->device) {
		for (int l = 0; l < EMISSIVE_DENOISE_LAYERS; ++l) {
			emissive_gpu_release(gpu, gpu->layers[l].weight);
			emissive_gpu_release(gpu, gpu->layers[l].bias);
		}
		emissive_gpu_release(gpu, gpu->empty);
		for (int p = 0; p < EMISSIVE_PIPELINE_COUNT; ++p)
			if (gpu->pipelines[p])
				SDL_ReleaseGPUComputePipeline(gpu->device, gpu->pipelines[p]);
		SDL_DestroyGPUDevice(gpu->device);
	}
	if (gpu->lock)
		SDL_DestroyMutex(gpu->lock);
	if (gpu->quit_video)
		SDL_QuitSubSystem(SDL_INIT_VIDEO);
	free(gpu);
}
