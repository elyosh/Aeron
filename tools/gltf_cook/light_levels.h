#ifndef AERON_GLTF_COOK_LIGHT_LEVELS_H
#define AERON_GLTF_COOK_LIGHT_LEVELS_H

/* This file makes the levels of detail of a baked lightmap: simpler sets of
 * triangles that read the lightmap of level 0 (the LEVELS flag of
 * aeron/asset/flight_emissive_light.h).
 *
 * The cooker's own levels (`lodData`) can't read the lightmap. Their
 * simplifier doesn't know the lightmap's charts, so some of their triangles
 * have corners in two charts, and the lightmap between two charts holds
 * other surfaces or nothing. The levels made here keep the charts' borders,
 * which costs about 12% more triangles. */

#include "aeron/asset/flight_emissive_light.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct LightLevels {
	uint32_t count;
	AeronFlightEmissiveLightLevel levels[AERON_GLTF_MAX_LODS];
	/* These are the levels' corners, in the form of
	 * AeronFlightEmissiveLight.level_corners. */
	uint32_t corner_count;
	uint32_t* corners;
} LightLevels;

/* Makes the levels of `render` for the lightmap with the corner UVs
 * `corner_uvs` (one per corner of level 0, as
 * AeronFlightEmissiveLight.corner_uvs). They are made like the cooker's
 * levels that add no vertices, with the same target errors, except that no
 * triangle joins two charts.
 * triangle_chart[t] is the chart of level-0 triangle t, or -1.
 *
 * out->count is 0 when the model gets no levels: it is too small, or the
 * simplifier removes too little. It is also 0, with a warning that starts
 * with `bake`, if a triangle joins two charts anyway. Returns false when
 * out of memory. Free `out` with light_levels_free. */
bool light_levels_generate(const AeronGltfModel* render, const uint32_t* corner_uvs,
						   const int32_t* triangle_chart, const char* bake, LightLevels* out);

void light_levels_free(LightLevels* levels);

typedef struct LightLevelsFill {
	/* `texels` counts the texels that got a value, and `tiles` the tiles
	 * that were added for them. */
	uint32_t texels, tiles;
	/* `shared` counts the texels that a level reads but that another chart
	 * owns, or that the levels of two charts read. They keep their value,
	 * so the level reads another surface's light there. */
	uint32_t shared;
} LightLevelsFill;

/* Gives a value to the texels that the levels read and level 0 doesn't.
 *
 * A level's triangle covers the same chart as the level-0 triangles that
 * it replaces, but not the same texels: where the simplifier removed a
 * vertex from the chart's border, the triangle cuts the corner, and it can
 * cover texels outside the chart. The bake gave those no light, so they
 * would be black. Each one takes the light and the sky visibility of the
 * nearest texel of the triangle's chart.
 *
 * `light` has the lightmap's size, corner UVs and tiles. `rgb` and `sky`
 * are the baked values per texel (emissive_lightmap_bake_rgb), and `sky`
 * may be NULL. *used has one mask per tile (emissive_lightmap_used). The
 * filled texels are marked there, and a texel outside every tile adds a
 * tile to `light` and a mask to *used. Returns false when out of memory. */
bool light_levels_fill(const LightLevels* levels, const int32_t* triangle_chart,
					   AeronFlightEmissiveLight* light, float* rgb, float* sky, uint64_t** used,
					   LightLevelsFill* report);

#endif
