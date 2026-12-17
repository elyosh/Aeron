#include "compute_gpu.h"

#include "aeron/gpu_device.h"

#include <SDL3/SDL.h>

#include <string.h>

typedef struct ShaderFormat {
	SDL_GPUShaderFormat format;
	const char* name;
	const char* entrypoint;
} ShaderFormat;

/* Lists the shader formats in order of preference. */
static const ShaderFormat FORMATS[] = {
	{ SDL_GPU_SHADERFORMAT_MSL, "msl", "main0" },
	{ SDL_GPU_SHADERFORMAT_SPIRV, "spv", "main" },
	{ SDL_GPU_SHADERFORMAT_DXIL, "dxil", "main" },
};

static const ComputeShaderCode* find_code(const ComputeShaders* shaders, const char* name,
										  const char* format) {
	for (unsigned i = 0; i < shaders->count; ++i)
		if (strcmp(shaders->codes[i].name, name) == 0 && strcmp(shaders->codes[i].format, format) == 0)
			return &shaders->codes[i];
	return NULL;
}

SDL_GPUShaderFormat compute_shader_formats(const ComputeShaders* shaders, const char* name) {
	SDL_GPUShaderFormat formats = 0;
	for (size_t f = 0; f < SDL_arraysize(FORMATS); ++f)
		if (find_code(shaders, name, FORMATS[f].name))
			formats |= FORMATS[f].format;
	return formats;
}

bool compute_gpu_open(ComputeGpu* gpu, SDL_GPUShaderFormat formats) {
	memset(gpu, 0, sizeof *gpu);
	if (!SDL_WasInit(SDL_INIT_VIDEO)) {
		if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
			return false;
		gpu->quit_video = true;
	}
	int half = 0;
	gpu->device = Aeron_CreateSeparateGPUDevice(formats, &half);
	if (!gpu->device)
		goto fail;
	gpu->half = half != 0;
	const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(gpu->device);
	for (size_t f = 0; f < SDL_arraysize(FORMATS) && !gpu->format; ++f)
		if (formats & supported & FORMATS[f].format) {
			gpu->format = FORMATS[f].format;
			gpu->format_name = FORMATS[f].name;
			gpu->entrypoint = FORMATS[f].entrypoint;
		}
	if (!gpu->format) {
		SDL_SetError("the GPU supports none of the built shader formats");
		goto fail;
	}
	gpu->empty = compute_gpu_buffer(gpu, 256, false);
	if (!gpu->empty)
		goto fail;
	return true;
fail:;
	/* Closing can set another error, so keep the reason. */
	char reason[256];
	SDL_strlcpy(reason, SDL_GetError(), sizeof reason);
	compute_gpu_close(gpu);
	SDL_SetError("%s", reason);
	return false;
}

void compute_gpu_close(ComputeGpu* gpu) {
	if (gpu->device) {
		compute_gpu_release(gpu, gpu->empty);
		SDL_DestroyGPUDevice(gpu->device);
	}
	if (gpu->quit_video)
		SDL_QuitSubSystem(SDL_INIT_VIDEO);
	memset(gpu, 0, sizeof *gpu);
}

SDL_GPUComputePipeline* compute_gpu_pipeline(ComputeGpu* gpu, const ComputeShaders* shaders, const char* name,
											 uint32_t reads, uint32_t threads_x, uint32_t threads_y) {
	const ComputeShaderCode* code = find_code(shaders, name, gpu->format_name);
	if (!code) {
		SDL_SetError("the shader %s is missing", name);
		return NULL;
	}
	const SDL_GPUComputePipelineCreateInfo create = {
		.code_size = *code->size,
		.code = code->code,
		.entrypoint = gpu->entrypoint,
		.format = gpu->format,
		.num_readonly_storage_buffers = reads,
		.num_readwrite_storage_buffers = 1,
		.num_uniform_buffers = 1,
		.threadcount_x = threads_x,
		.threadcount_y = threads_y,
		.threadcount_z = 1,
	};
	return SDL_CreateGPUComputePipeline(gpu->device, &create);
}

SDL_GPUBuffer* compute_gpu_buffer(ComputeGpu* gpu, uint64_t size, bool write) {
	if (size > COMPUTE_GPU_MAX_BUFFER) {
		SDL_SetError("a GPU buffer would be larger than %u MiB", COMPUTE_GPU_MAX_BUFFER >> 20);
		return NULL;
	}
	const SDL_GPUBufferCreateInfo info = {
		.usage = write ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE
					   : SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ,
		.size = size ? (uint32_t)size : 16u,
	};
	return SDL_CreateGPUBuffer(gpu->device, &info);
}

SDL_GPUTransferBuffer* compute_gpu_transfer(ComputeGpu* gpu, uint64_t size, bool upload) {
	if (size > COMPUTE_GPU_MAX_BUFFER) {
		SDL_SetError("a GPU buffer would be larger than %u MiB", COMPUTE_GPU_MAX_BUFFER >> 20);
		return NULL;
	}
	const SDL_GPUTransferBufferCreateInfo info = {
		.usage = upload ? SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD : SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
		.size = size ? (uint32_t)size : 16u,
	};
	return SDL_CreateGPUTransferBuffer(gpu->device, &info);
}

void compute_gpu_release(ComputeGpu* gpu, SDL_GPUBuffer* buffer) {
	if (buffer)
		SDL_ReleaseGPUBuffer(gpu->device, buffer);
}

void compute_gpu_release_transfer(ComputeGpu* gpu, SDL_GPUTransferBuffer* buffer) {
	if (buffer)
		SDL_ReleaseGPUTransferBuffer(gpu->device, buffer);
}

SDL_GPUBuffer* compute_gpu_upload(ComputeGpu* gpu, const void* data, uint64_t size) {
	SDL_GPUBuffer* buffer = compute_gpu_buffer(gpu, size, false);
	SDL_GPUTransferBuffer* transfer = buffer ? compute_gpu_transfer(gpu, size, true) : NULL;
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
			ok = compute_gpu_wait(gpu, compute_gpu_submit(commands));
		}
	}
	compute_gpu_release_transfer(gpu, transfer);
	if (!ok) {
		compute_gpu_release(gpu, buffer);
		return NULL;
	}
	return buffer;
}

void compute_gpu_dispatch(SDL_GPUCommandBuffer* commands, SDL_GPUComputePipeline* pipeline,
						  SDL_GPUBuffer* const* reads, uint32_t read_count, SDL_GPUBuffer* out,
						  const void* params, uint32_t params_size, uint32_t groups_x, uint32_t groups_y,
						  uint32_t groups_z) {
	if (!groups_x || !groups_y || !groups_z)
		return;
	const SDL_GPUStorageBufferReadWriteBinding binding = { .buffer = out, .cycle = false };
	SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, NULL, 0, &binding, 1);
	SDL_BindGPUComputePipeline(pass, pipeline);
	if (read_count)
		SDL_BindGPUComputeStorageBuffers(pass, 0, reads, read_count);
	SDL_PushGPUComputeUniformData(commands, 0, params, params_size);
	SDL_DispatchGPUCompute(pass, groups_x, groups_y, groups_z);
	SDL_EndGPUComputePass(pass);
}

void compute_gpu_groups(uint32_t groups, uint32_t* groups_x, uint32_t* groups_y, uint32_t* stride) {
	/* Dispatches allow 65535 groups along each axis. */
	*groups_x = groups < 4096u ? groups : 4096u;
	*groups_y = *groups_x ? (groups + *groups_x - 1) / *groups_x : 0;
	*stride = *groups_x * 64u;
}

SDL_GPUFence* compute_gpu_submit(SDL_GPUCommandBuffer* commands) {
	return SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
}

bool compute_gpu_wait(ComputeGpu* gpu, SDL_GPUFence* fence) {
	if (!fence)
		return false;
	const bool ok = SDL_WaitForGPUFences(gpu->device, true, &fence, 1);
	SDL_ReleaseGPUFence(gpu->device, fence);
	return ok;
}
