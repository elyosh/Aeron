#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_LIGHTMAP_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_LIGHTMAP_H

/* The lightmap of the emissive light bake: the triangles that a lamp
 * reaches, the lightmap's texels and tiles, the emitters that reach each
 * tile, and the light that each of them gives each texel. */

#include "emissive_light_emitters.h"
#include "emissive_light_trace.h"

#include "aeron/asset/flight_emissive_light.h"

#include <stdbool.h>
#include <stdint.h>

/* An emitter's light below this, in irradiance / pi, is left out: the
 * emitter doesn't reach the triangle or the tile. It is about 0.3% of the
 * default ambient light of 3. */
#define EMISSIVE_LIGHT_THRESHOLD 0.01f

typedef struct EmissiveLightmapInput {
	const AeronGltfModel* render;
	const EmissiveTracer* tracer;
	const EmissiveEmitters* emitters;
	/* Per level-0 triangle: its optional part slot, its texel scale k (its
	 * texels are 2^k times the base size) and its chart, or -1. */
	const uint8_t* parts;
	const uint8_t* scales;
	const int32_t* charts;
	float texel; /* the base texel size, in metres */
	int jobs;
} EmissiveLightmapInput;

/* The lamp test: clears wanted[t] for each triangle that no emitter
 * reaches. An emitter reaches a triangle when its bound there is at least
 * EMISSIVE_LIGHT_THRESHOLD, and when one of 64 shadow rays from 4 points of
 * the triangle to the emitters in reach arrives. `scales` and `charts` of
 * the input aren't used. Adds the rays cast to *rays. Returns false when
 * out of memory. */
bool emissive_lamp_test(const EmissiveLightmapInput* input, uint8_t* wanted, uint64_t* rays);

typedef struct EmissiveLightmap EmissiveLightmap;

/* Lays out the texels of `light`, whose size and corner UVs must be set,
 * and lists its tiles. A texel belongs to the triangle that holds its
 * centre, or to the first one when two overlap. A tile is listed when
 * bilinear filtering on some triangle reads one of its texels. Then finds
 * the emitters that reach each tile. The input must stay alive until the
 * lightmap is freed. Returns NULL when out of memory. */
EmissiveLightmap* emissive_lightmap_layout(const EmissiveLightmapInput* input,
										   AeronFlightEmissiveLight* light);
void emissive_lightmap_free(EmissiveLightmap* lightmap);

/* Returns the number of texels whose centre is inside a triangle. */
uint32_t emissive_lightmap_texel_count(const EmissiveLightmap* lightmap);
/* An upper bound of the data size, in bytes: the size if every emitter
 * that reaches a tile gives it light. */
uint64_t emissive_lightmap_data_estimate(const EmissiveLightmap* lightmap);

typedef struct EmissiveLightmapReport {
	uint64_t rays;
	uint32_t entries;
} EmissiveLightmapReport;

/* Bakes the light of each emitter that reaches each tile, filters it, and
 * writes the entries and the data of `light`. Returns false when out of
 * memory. */
bool emissive_lightmap_bake(EmissiveLightmap* lightmap, AeronFlightEmissiveLight* light,
							EmissiveLightmapReport* report);

#endif
