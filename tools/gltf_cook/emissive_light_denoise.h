#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_DENOISE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_DENOISE_H

/* Denoises the emissive light bake on the GPU with the U-Net of Open Image
 * Denoise's RTLightmap filter for HDR lightmaps and its weights
 * (third_party/oidn-weights). It runs aeron_cnn's convolutions (cnn.h)
 * between its own input and output shaders
 * (shaders/emissive_light_denoise_*.hlsl).
 *
 * It denoises the light of one emitter at a time, as an image the size of
 * the lightmap. The texels of the charts that the emitter reaches hold its
 * light. The other texels are filled from the nearest of them, then
 * smoothed, so that the network sees no edges there. The CPU prepares the
 * image of an emitter and copies back the result of the one before while
 * the GPU runs the network. */

#include "emissive_light_emitters.h"
#include "emissive_light_gpu.h"
#include "emissive_light_gpu_bake.h"

#include "aeron/asset/flight_emissive_light.h"

#include <stddef.h>
#include <stdint.h>

typedef struct EmissiveDenoiseInput {
	const EmissiveEmitters* emitters;
	uint32_t width, height; /* the lightmap's */
	const AeronFlightEmissiveTile* tiles;
	uint32_t tile_count;
	/* The emitters that reach tile i are entries [reach_first[i],
	 * reach_first[i + 1]) of reach. */
	const uint32_t* reach_first;
	const uint32_t* reach;
	/* Per entry: where its light starts in `values`, 64 per channel. */
	const size_t* offset;
	const uint32_t* owner; /* per texel: its triangle, or UINT32_MAX when no triangle reads it */
	const int32_t* charts; /* per triangle: its chart, or -1 */
	int jobs;
} EmissiveDenoiseInput;

/* Denoises the light of every entry in `values`, in place. The caller holds
 * the GPU. */
EmissiveGpuResult emissive_denoise(AeronEmissiveLightGpu* gpu, const EmissiveDenoiseInput* in, float* values);

#endif
