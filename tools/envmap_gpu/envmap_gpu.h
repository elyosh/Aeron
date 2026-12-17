#ifndef AERON_ENVMAP_GPU_H
#define AERON_ENVMAP_GPU_H

/* Runs envmap_ggx_prefilter (envmap.h) on the GPU. The results only differ by
 * rounding. The interior light bake uses it for the probes, and the mod
 * importer for the skies. */

#include "compute_gpu.h"
#include "envmap.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EnvmapGpu {
	ComputeGpu* compute;
	SDL_GPUComputePipeline* ggx;
} EnvmapGpu;

/* Returns the shader formats to open the device with (compute_gpu_open). */
SDL_GPUShaderFormat envmap_gpu_formats(void);

/* `compute` must stay open until envmap_gpu_close. Returns false on failure,
 * with the reason in SDL_GetError. */
bool envmap_gpu_open(EnvmapGpu* gpu, ComputeGpu* compute);
/* Does nothing when `gpu` is zeroed or already closed. */
void envmap_gpu_close(EnvmapGpu* gpu);

/* Fills the `count` cubes of `out` from the cubes of `src`, like
 * envmap_ggx_prefilter. All the cubes of `src` must have the same size, and so
 * must the cubes of `out`. The CPU makes level 0, on up to `jobs` threads,
 * because it isn't blurred. Returns false on failure, with the reason in
 * SDL_GetError. */
bool envmap_gpu_ggx_prefilter(EnvmapGpu* gpu, EnvCube* out, const EnvCube* src, unsigned count, int samples,
							  int jobs);

#ifdef __cplusplus
}
#endif

#endif
