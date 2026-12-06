#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_LIGHTMAP_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_LIGHTMAP_H

/* The lightmap of the emissive light bake: the triangles that an emitter
 * can reach, the lightmap's texels and tiles, the emitters that reach each
 * tile, and the light that each of them gives each texel. */

#include "emissive_light.h"
#include "emissive_light_emitters.h"
#include "emissive_light_trace.h"

#include "aeron/asset/flight_emissive_light.h"

#include <stdbool.h>
#include <stdint.h>

/* An emitter whose light can't reach this, in irradiance / pi, doesn't
 * reach the triangle or the tile. The light of the X-wing's cockpit is about
 * 0.1 on the surfaces away from its lamps. */
#define EMISSIVE_LIGHT_THRESHOLD 0.00005f
/* An emitter's light in a tile is left out when, at every texel of the
 * tile, it gives less than this share of the texel's light, with every
 * emitter at its brightest. */
#define EMISSIVE_LIGHT_SHARE 0.001f

typedef struct EmissiveLightmapInput {
	const AeronGltfModel* render;
	const EmissiveTracer* tracer;
	const EmissiveEmitters* emitters;
	/* Per level-0 triangle: its optional part slot, its texel scale k (its
	 * texels are 2^k times the base size) and its chart, or -1. */
	const uint8_t* parts;
	const uint8_t* scales;
	const int32_t* charts;
	float texel; /* the size of the texels of scale 0, in metres */
	int jobs;
	AeronEmissiveLightGpu* gpu; /* or NULL */
} EmissiveLightmapInput;

/* The reach test: clears wanted[t] for each triangle that no emitter can
 * reach, by the bound of its light at the triangle's box
 * (emissive_emitter_bound), with nothing in the way. Only `render`,
 * `emitters`, `texel` and `jobs` of the input are used. */
void emissive_reach_test(const EmissiveLightmapInput* input, uint8_t* wanted);

typedef struct EmissiveLightmap EmissiveLightmap;

/* Lays out the texels of `light`, whose size and corner UVs must be set,
 * and lists its tiles. Every texel that bilinear filtering on a triangle
 * reads gets light: at its centre when a triangle holds the centre (the
 * first one when two overlap), else at the nearest point of the first
 * triangle that reads it. A tile is listed when one of its texels is read. Then finds
 * the emitters that reach each tile. The input must stay alive until the
 * lightmap is freed. Returns NULL when out of memory. */
EmissiveLightmap* emissive_lightmap_layout(const EmissiveLightmapInput* input,
										   AeronFlightEmissiveLight* light);
void emissive_lightmap_free(EmissiveLightmap* lightmap);

/* Returns the number of texels that get light. */
uint32_t emissive_lightmap_texel_count(const EmissiveLightmap* lightmap);
/* An upper bound of the compressed light's size, in bytes: the size if
 * every emitter that reaches a tile gives it light. */
uint64_t emissive_lightmap_data_estimate(const EmissiveLightmap* lightmap);

typedef struct EmissiveLightmapReport {
	uint64_t rays;
	uint32_t entries;
	double denoise_seconds;
	bool gpu; /* the light was baked on the GPU */
} EmissiveLightmapReport;

/* Bakes the light of each emitter that reaches each tile, and removes its
 * noise: on the GPU with the denoiser when the input has a GPU that has room
 * for the bake, else on the CPU with a blur. Then writes the entries of
 * `light` and their compressed light. Returns false when out of memory. */
bool emissive_lightmap_bake(EmissiveLightmap* lightmap, AeronFlightEmissiveLight* light,
							EmissiveLightmapReport* report);

#endif
