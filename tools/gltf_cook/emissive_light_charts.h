#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_CHARTS_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_CHARTS_H

/* The charts of the emissive light's lightmap, and their packing, made with
 * xatlas through its C API. */

#include "aeron/asset/flight_emissive_light.h"
#include "aeron/scene/gltf_mesh.h"

#include <stdbool.h>
#include <stdint.h>

/* The texel scale of a triangle that gets no texels. */
#define EMISSIVE_CHARTS_NO_TEXELS 0xFFu
/* Texel scales are 0 to 5. */
#define EMISSIVE_CHARTS_SCALES 6u

typedef struct EmissiveCharts EmissiveCharts;

/* A packing of the charts. */
typedef struct EmissivePacking {
	/* The lightmap's size in texels: xatlas's size rounded up to multiples
	 * of 8. */
	uint32_t width, height;
	uint32_t chart_count;
	/* Per triangle, the chart, or -1 when it has none: it gets no texels, or
	 * it is degenerate, with its three points on one line. */
	int32_t* triangle_chart;
	/* Per corner of the level-0 index list, its u and v in texels. Zero on
	 * the triangles without a chart. */
	float* corner_uv;
} EmissivePacking;

/* Splits the model's level-0 triangles into charts. scales[t] is triangle
 * t's texel scale k: its texel size is the base size times 2^k. Triangles
 * of different scales never share a chart. A degenerate triangle gets no
 * chart. Returns NULL when out of memory
 * or when xatlas refuses the mesh, with a message in the tool log. `seconds`
 * receives xatlas's time. */
EmissiveCharts* emissive_charts_compute(const AeronGltfModel* model, const uint8_t* scales, double* seconds);
void emissive_charts_free(EmissiveCharts* charts);

/* Packs the charts into one lightmap, with `texel` metres per texel at
 * scale 0. It can run again with another texel size. Returns false when out
 * of memory or when xatlas makes more than one lightmap, with a message in
 * the tool log. `seconds` receives xatlas's time. */
bool emissive_charts_pack(EmissiveCharts* charts, float texel, EmissivePacking* out, double* seconds);
void emissive_packing_free(EmissivePacking* packing);

/* Sets the lightmap's size and its corner UVs from a packing. out->corner_uvs
 * must hold 3 * triangle_count UVs. */
void emissive_packing_corner_uvs(const EmissivePacking* packing, uint32_t triangle_count,
								 AeronFlightEmissiveLight* out);

#endif
