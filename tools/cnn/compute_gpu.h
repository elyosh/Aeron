#ifndef AERON_TOOLS_COMPUTE_GPU_H
#define AERON_TOOLS_COMPUTE_GPU_H

/* Helps tools run compute shaders on their own SDL GPU device: the
 * networks of cnn.h and the kernels of the emissive light bake
 * (gltf_cook/emissive_light_gpu.h). The shaders are embedded in the
 * programs, and CMake's aeron_embed_shaders makes a table of them
 * (ComputeShaders). Each pipeline has read-only storage buffers, one
 * read-write storage buffer and one uniform buffer. */

#include <SDL3/SDL_gpu.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Limits the size of the GPU buffers that the helpers make. Some Vulkan
 * drivers can't bind a larger storage buffer. */
#define COMPUTE_GPU_MAX_BUFFER (128u << 20)

/* Describes a compiled shader embedded in the program. */
typedef struct ComputeShaderCode {
	const char* name;   /* is the HLSL file's name without .comp.hlsl */
	const char* format; /* is msl, spv or dxil */
	const unsigned char* code;
	const unsigned long* size;
} ComputeShaderCode;

/* aeron_embed_shaders makes this table. */
typedef struct ComputeShaders {
	const ComputeShaderCode* codes;
	unsigned count;
} ComputeShaders;

typedef struct ComputeGpu {
	SDL_GPUDevice* device;
	SDL_GPUShaderFormat format; /* is the shader format of the pipelines */
	const char* format_name;    /* names the format as ComputeShaderCode does */
	const char* entrypoint;
	/* Tells whether the device has 16-bit shader types. A Direct3D 12 GPU
	 * can claim them without having them, so a pipeline that needs them can
	 * still fail. */
	bool half;
	/* Holds 256 bytes, bound to the read-only slots that a dispatch doesn't
	 * use. */
	SDL_GPUBuffer* empty;
	bool quit_video; /* is true when opening started SDL's video subsystem */
} ComputeGpu;

/* Returns the shader formats in which `shaders` has the shader `name`. */
SDL_GPUShaderFormat compute_shader_formats(const ComputeShaders* shaders, const char* name);

/* Opens a separate GPU device for shaders built in `formats`, and starts
 * SDL's video subsystem if it isn't running. On failure, returns false with
 * the reason in SDL_GetError, and leaves *gpu closed. */
bool compute_gpu_open(ComputeGpu* gpu, SDL_GPUShaderFormat formats);
/* Closes the device. A closed or zeroed ComputeGpu does nothing. */
void compute_gpu_close(ComputeGpu* gpu);

/* Makes a pipeline from the shader `name` of `shaders`, with `reads`
 * read-only storage buffers, in threadgroups of threads_x x threads_y.
 * Returns NULL, with the reason in SDL_GetError, when the shader isn't
 * built in the device's format or the GPU refuses it. */
SDL_GPUComputePipeline* compute_gpu_pipeline(ComputeGpu* gpu, const ComputeShaders* shaders, const char* name,
											 uint32_t reads, uint32_t threads_x, uint32_t threads_y);

/* Makes a storage buffer, writable when `write` is true. Returns NULL, with the
 * reason in SDL_GetError, when it is larger than COMPUTE_GPU_MAX_BUFFER or
 * when the GPU has no room for it. */
SDL_GPUBuffer* compute_gpu_buffer(ComputeGpu* gpu, uint64_t size, bool write);
/* Makes a transfer buffer, for uploads or for downloads. Returns NULL as
 * compute_gpu_buffer does. */
SDL_GPUTransferBuffer* compute_gpu_transfer(ComputeGpu* gpu, uint64_t size, bool upload);
/* Uploads `size` bytes to a new read-only buffer and waits. Returns NULL
 * when the GPU has no room for it or the upload fails. */
SDL_GPUBuffer* compute_gpu_upload(ComputeGpu* gpu, const void* data, uint64_t size);
/* Releases a buffer. A NULL buffer does nothing. */
void compute_gpu_release(ComputeGpu* gpu, SDL_GPUBuffer* buffer);
void compute_gpu_release_transfer(ComputeGpu* gpu, SDL_GPUTransferBuffer* buffer);

/* Records a dispatch of `pipeline` in its own compute pass, so that it
 * sees what earlier dispatches wrote. Binds `reads` to the read-only slots,
 * `out` to the read-write slot and `params` to the uniform slot. A dispatch
 * of zero groups records nothing. */
void compute_gpu_dispatch(SDL_GPUCommandBuffer* commands, SDL_GPUComputePipeline* pipeline,
						  SDL_GPUBuffer* const* reads, uint32_t read_count, SDL_GPUBuffer* out,
						  const void* params, uint32_t params_size, uint32_t groups_x, uint32_t groups_y,
						  uint32_t groups_z);
/* Splits `groups` threadgroups of 64 threads into a grid that a dispatch
 * accepts. *stride is the number of threads in a row of the grid. */
void compute_gpu_groups(uint32_t groups, uint32_t* groups_x, uint32_t* groups_y, uint32_t* stride);

/* Submits the commands. Returns their fence, or NULL on failure. */
SDL_GPUFence* compute_gpu_submit(SDL_GPUCommandBuffer* commands);
/* Waits for a fence and releases it. Returns false when it is NULL or the
 * wait fails. A NULL fence means that compute_gpu_submit failed. */
bool compute_gpu_wait(ComputeGpu* gpu, SDL_GPUFence* fence);

#ifdef __cplusplus
}
#endif

#endif
