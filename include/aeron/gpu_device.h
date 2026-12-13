#ifndef AERON_GPU_DEVICE_H
#define AERON_GPU_DEVICE_H

/* GPU devices apart from Aeron's own, for tools and for work that runs
 * beside the game, such as the emissive light bake. */

#include <SDL3/SDL_gpu.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Creates a GPU device that takes `shader_formats`, as Aeron creates its
 * own: on Vulkan, with 16-bit float and integer shader types when the driver
 * has them. *fp16 is set to nonzero when shaders can use 16-bit types on the
 * device, as Aeron_ShaderFp16Supported tells for Aeron's. The device is for
 * work without a window: don't claim a window for it. Returns NULL on
 * failure, with the reason in SDL_GetError. */
SDL_GPUDevice* Aeron_CreateSeparateGPUDevice(SDL_GPUShaderFormat shader_formats, int* fp16);

#ifdef __cplusplus
}
#endif

#endif
