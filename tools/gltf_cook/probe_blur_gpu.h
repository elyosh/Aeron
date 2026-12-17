#ifndef AERON_GLTF_COOK_PROBE_BLUR_GPU_H
#define AERON_GLTF_COOK_PROBE_BLUR_GPU_H

/* The blur of the interior light's probes on the GPU
 * (shaders/probe_ggx.comp.hlsl): the GGX prefilter of envmap_ggx_prefilter,
 * apart from rounding. It is the prefilter of EnvBakeProbesInput. */

#include "envmap.h"

#include <stdbool.h>

/* Fills every level of the `count` cubes of `out` from the radiance cubes of
 * `src`, which have their box mips, as envmap_ggx_prefilter does with
 * `samples` samples. `context` is the AeronEmissiveLightGpu. Takes the GPU
 * while it works. Level 0, which is a copy of the source, is made on the CPU.
 * Returns false when the GPU has no room for it or fails. */
bool probe_blur_gpu(void* context, EnvCube* out, const EnvCube* src, unsigned count, int samples);

#endif
