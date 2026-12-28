#ifndef AERON_GLTF_COOK_STATIC_LIGHTMAP_H
#define AERON_GLTF_COOK_STATIC_LIGHTMAP_H

/* This is the bake of a static lightmap: the light that a model's lit
 * surfaces cast on the model, which never changes, with each texel's sky
 * visibility. Two bakes run it:
 * - the interior light bake (interior_light.h), for the surfaces in and
 *   around a hangar's bay or another interior;
 * - the ship light bake (ship_light.h), for a whole ship.
 *
 * The lightmap covers the triangles of the full-detail level, so the
 * model's lower levels can't read it. The bake can also make lower levels
 * that can (StaticLightmapInput.levels). */

#include "effect_library_texels.h"
#include "emissive_light.h"
#include "emissive_light_emitters.h"
#include "emissive_light_trace.h"
#include "interior.h"

#include "aeron/asset/flight_model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A baked static lightmap. It covers the triangles whose bounds touch the
 * interior's box, grown by 4 m, or the whole model when the bake has no
 * interior. */
typedef struct StaticLightmap {
	uint32_t width, height;
	float texel; /* the texel size, in metres */
	/* Per corner of the level-0 index list: its lightmap UV, as in
	 * AeronFlightEmissiveLight.corner_uvs. The triangles without texels have
	 * AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV. */
	uint32_t* corner_uvs;
	uint32_t corner_count;
	/* Per texel: the light that reaches it, irradiance / pi in RGB. */
	float* light;
	/* This holds each texel's sky visibility: how much of the sky it sees,
	 * 0 to 1, or -1 for a texel that no triangle reads. Only the model
	 * itself counts as hiding the sky. It is NULL for a bake without sky
	 * visibility. */
	float* sky;
	/* All the emitters of the model, merged into one at their average
	 * light. The grid's light step uses them too. */
	EmissiveEmitters emitters;
	/* The game reads the light, and the sky visibility when the bake has
	 * it, from this emissive light block. It is a static lightmap at
	 * strength 1, in BC6H. */
	AeronFlightEmissiveLight* block;
} StaticLightmap;

typedef struct StaticLightmapReport {
	uint32_t emitter_points;
	uint32_t triangles; /* with texels */
	uint32_t charts;
	uint32_t texels, tiles;
	uint64_t light_rays, bounce_rays, sky_rays;
	double emitter_seconds, xatlas_seconds, layout_seconds, light_seconds, bounce_seconds, sky_seconds,
		denoise_seconds;
	double seconds;
	/* These describe the levels of detail that read the lightmap
	 * (StaticLightmapInput.levels): their triangles, the texels that only
	 * they read, the tiles added for those texels, and the texels that they
	 * read but that another chart owns. */
	uint32_t level_count;
	uint32_t level_triangles[AERON_GLTF_MAX_LODS];
	uint32_t level_texels, level_tiles, level_shared_texels;
	double level_seconds;
	/* The bake failed because the texels don't fit in the largest lightmap,
	 * even at the largest texel size that it tries. */
	bool too_large;
} StaticLightmapReport;

typedef struct StaticLightmapInput {
	const AeronFlightModel* model;
	/* Over the model's level-0 triangles, made with `left_out`. */
	const EmissiveTracer* tracer;
	/* Only the triangles around the interior get texels. NULL gives texels
	 * to the whole model, and then the bake can't find the texels that
	 * other geometry hides, because that needs the voxels of the interior
	 * search. */
	const Interior* interior;
	/* Per level-0 triangle, EMISSIVE_TRACE_NO_PART, or a part slot for a
	 * triangle that the bake leaves out, as if the model didn't have it:
	 * it gets no texels, gives no light, and no texel's rays meet it. NULL
	 * leaves out none. */
	const uint8_t* left_out;
	/* Per material, what its light is multiplied by, where 0 leaves the
	 * material's light out. NULL for 1 everywhere. */
	const float* material_scales;
	/* The lightmap holds the same light as the probes that the caller
	 * bakes from it. The game then draws it in place of their grid's
	 * light (AERON_FLIGHT_EMISSIVE_LIGHT_WITH_PROBES). */
	bool with_probes;
	/* The bake's name, which starts the messages: "interior light" or
	 * "ship light". */
	const char* bake;
	ModelTexels* texels; /* the model's atlases */
	const char* effects_dir;
	/* The light step's samples per texel, its samples for the hot sources
	 * and the passes of the bounce, 0 for the defaults
	 * (EMISSIVE_LIGHT_SAMPLES, EMISSIVE_LIGHT_HOT_SAMPLES and 2). */
	uint32_t samples, hot_samples, bounces;
	/* The smallest texel size, in metres. 0 gives the default of 50 cm. */
	float texel_floor;
	/* The most texels that triangles read. 0 gives the default of 1.5
	 * million. Above about 3 million, only the size of the largest lightmap
	 * limits the texels. */
	uint32_t max_texels;
	/* Bake the sky visibility too. Turn it off for a model whose openings
	 * don't lead to the sky, such as a tunnel segment that is joined to others. */
	bool sky_visibility;
	/* When true, the bake makes levels of detail that read the lightmap
	 * (light_levels.h) and stores them in the block. */
	bool levels;
	/* The caller goes on without a lightmap when the model is too large for
	 * one (StaticLightmapReport.too_large). The bake then logs that as a
	 * warning, and not as an error. */
	bool optional;
	int jobs;
	AeronEmissiveLightGpu* gpu;
} StaticLightmapInput;

/* Bakes the lightmap. out->width is 0 when no surface gets texels. It is
 * also 0 when the model has no emissive surface, unless the bake has sky
 * visibility and no probes: the lightmap then holds the sky visibility, and
 * its light is black. Returns false on failure, with a message in the tool
 * log. */
bool static_lightmap_bake(const StaticLightmapInput* in, StaticLightmap* out, StaticLightmapReport* report);
void static_lightmap_free(StaticLightmap* surface);

/* Writes the bake's numbers and times to the tool log, as a detail. `bake`
 * is StaticLightmapInput.bake, and `name` is the model's name. */
void static_lightmap_log(const char* bake, const char* name, const StaticLightmap* surface,
						 const StaticLightmapReport* report);

/* Writes the lightmap's pictures into the folder `dir`, to look at a bake:
 * - <name>_surface.png: the light, tone mapped so that its median is a mid
 *   grey; texels without light are black;
 * - <name>_sky.png: the sky visibility as grey, where white is 1; the
 *   texels that no triangle reads are dark blue; a bake without sky
 *   visibility has none.
 * Returns false with a message in the tool log when a file can't be
 * written. */
bool static_lightmap_write_images(const StaticLightmap* surface, const char* bake, const char* dir,
								  const char* name);

/* Reads the light that reaches a hit triangle, irradiance / pi in RGB, with
 * bilinear filtering. Returns false when the triangle has no texels. */
bool static_lightmap_light(const StaticLightmap* surface, const EmissiveHit* hit, float rgb[3]);

#endif
