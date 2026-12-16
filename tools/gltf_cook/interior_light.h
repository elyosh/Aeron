#ifndef AERON_GLTF_COOK_INTERIOR_LIGHT_H
#define AERON_GLTF_COOK_INTERIOR_LIGHT_H

/* This is the interior light bake of a hangar
 * (docs/interior_light_bake_plan.md) or of a tunnel
 * (docs/death_star_tunnel_light_plan.md).
 * It bakes the light of the surfaces in and around the bay into a lightmap.
 * The rays of the probes and the grid (interior_probes.h) read that light
 * where they hit (interior_surface_radiance). The lightmap also goes into
 * the model as its emissive light block (`emissiveLightData`), for the
 * game to light those surfaces with. It covers the triangles of the
 * full-detail level, so the model's lower levels can't read it. The ship
 * light bake also makes lower levels that can
 * (InteriorSurfaceInput.levels).
 *
 * The ship light bake (ship_light.h) uses the surface light step,
 * interior_surface_bake, for a whole model without an interior. */

#include "effect_library_texels.h"
#include "emissive_light.h"
#include "emissive_light_emitters.h"
#include "emissive_light_trace.h"
#include "interior.h"
#include "interior_settings.h"

#include "aeron/asset/flight_model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The light of the surfaces: a lightmap of the triangles whose bounds touch
 * the interior's box, grown by 4 m, or of the whole model when the bake has
 * no interior. */
typedef struct InteriorSurface {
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
} InteriorSurface;

typedef struct InteriorSurfaceReport {
	uint32_t emitter_points;
	uint32_t triangles; /* with texels */
	uint32_t charts;
	uint32_t texels, tiles;
	uint64_t light_rays, bounce_rays, sky_rays;
	double emitter_seconds, xatlas_seconds, layout_seconds, light_seconds, bounce_seconds, sky_seconds,
		denoise_seconds;
	double seconds;
	/* These describe the levels of detail that read the lightmap
	 * (InteriorSurfaceInput.levels): their triangles, the texels that only
	 * they read, the tiles added for those texels, and the texels that they
	 * read but that another chart owns. */
	uint32_t level_count;
	uint32_t level_triangles[AERON_GLTF_MAX_LODS];
	uint32_t level_texels, level_tiles, level_shared_texels;
	double level_seconds;
	/* The bake failed because the texels don't fit in the largest lightmap,
	 * even at the largest texel size that it tries. */
	bool too_large;
} InteriorSurfaceReport;

typedef struct InteriorSurfaceInput {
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
	/* Bake the sky visibility too. A tunnel has none: the rays that leave
	 * it through its ends go into the next tunnel segment, not to the sky. */
	bool sky_visibility;
	/* When true, the bake makes levels of detail that read the lightmap
	 * (light_levels.h) and stores them in the block. */
	bool levels;
	/* The caller goes on without a lightmap when the model is too large for
	 * one (InteriorSurfaceReport.too_large). The bake then logs that as a
	 * warning, and not as an error. */
	bool optional;
	int jobs;
	AeronEmissiveLightGpu* gpu;
} InteriorSurfaceInput;

/* Bakes the light of the surfaces. out->width is 0 when no surface gets
 * texels. It is also 0 when the model has no emissive surface, unless the
 * bake has sky visibility and no probes: the lightmap then holds the sky
 * visibility, and its light is black. Returns false on failure, with a message in the tool
 * log. */
bool interior_surface_bake(const InteriorSurfaceInput* in, InteriorSurface* out,
						   InteriorSurfaceReport* report);
void interior_surface_free(InteriorSurface* surface);

/* Writes the bake's numbers and times to the tool log, as a detail. `bake`
 * is InteriorSurfaceInput.bake, and `name` is the model's name. */
void interior_surface_log(const char* bake, const char* name, const InteriorSurface* surface,
						  const InteriorSurfaceReport* report);

/* Writes the lightmap's pictures into the folder `dir`, to look at a bake:
 * - <name>_surface.png: the light, tone mapped so that its median is a mid
 *   grey; texels without light are black;
 * - <name>_sky.png: the sky visibility as grey, where white is 1; the
 *   texels that no triangle reads are dark blue; a bake without sky
 *   visibility has none.
 * Returns false with a message in the tool log when a file can't be
 * written. */
bool interior_surface_write_images(const InteriorSurface* surface, const char* bake, const char* dir,
								   const char* name);

/* Decodes every page of the model's atlases that its materials use, so that
 * several threads can then call interior_surface_radiance. Returns false
 * when out of memory. */
bool interior_decode_pages(ModelTexels* texels, const AeronGltfModel* render);

/* Reads the light that reaches a hit triangle, irradiance / pi in RGB, with
 * bilinear filtering. Returns false when the triangle has no texels. */
bool interior_surface_light(const InteriorSurface* surface, const EmissiveHit* hit, float rgb[3]);

/* The light that leaves the front of a hit triangle toward the ray, as
 * radiance in RGB: its emission plus its diffuse colour times the light of
 * the surface there. A triangle without texels gives only its emission.
 * Without `emission`, only the light that the triangle reflects. */
void interior_surface_radiance(const InteriorSurface* surface, const AeronGltfModel* render,
							   ModelTexels* texels, const EmissiveHit* hit, bool emission, float rgb[3]);

/* The version of the interior light bake, which its probes and its
 * lightmap record. Raise it when a change gives other probes or another
 * lightmap for the same inputs. */
#define INTERIOR_LIGHT_BAKE_VERSION 12

/* This version covers what the bake does for tunnels only, and only a
 * tunnel's key includes it. Raise it instead of INTERIOR_LIGHT_BAKE_VERSION
 * when a change alters the bake of tunnels but not of other models. */
#define INTERIOR_LIGHT_TUNNEL_VERSION 1

/* Computes the key of a bake of the cooked GLB `glb`, without a GPU. It
 * hashes the model's `sourceHash` (cooked_glb.h), the settings of `entry`
 * that change the bake (not the light strength), the samples, `denoiser_hash`
 * (aeron_emissive_light_denoiser_hash) and INTERIOR_LIGHT_BAKE_VERSION, so
 * every machine computes the same key for the same model of the same mod. A
 * tunnel's key also includes INTERIOR_LIGHT_TUNNEL_VERSION, and leaves out
 * the floor reflection, which a tunnel doesn't have. A model without a
 * `sourceHash` gets a hash of the effect library files that it names and of
 * its own bytes instead, which differs between machines. Those bytes leave
 * out the probes, the lightmap and the reflection plane that an earlier bake
 * wrote (aeron_gltf_cook_remove_interior_light), so a baked model keeps the
 * key it had before its bake. `samples` may be NULL for the defaults. Two
 * bakes with the same key give the same probes and lightmap, except for the
 * probes' intensity. Returns false if the GLB can't be parsed or a file can't
 * be read. */
bool interior_light_input_hash(const uint64_t denoiser_hash[2], const uint8_t* glb, size_t size,
							   const char* effects_dir, const InteriorEntry* entry,
							   const AeronEmissiveLightSamples* samples, uint64_t hash[2]);

typedef enum InteriorLightResult {
	/* *out holds the GLB with its new probes and lightmap. */
	INTERIOR_LIGHT_BAKED,
	/* The model already has probes from another bake, such as Blender's,
	 * and `force` isn't set. */
	INTERIOR_LIGHT_KEPT,
	/* No emissive surface lights the interior. */
	INTERIOR_LIGHT_DARK,
	/* The tool log says why. */
	INTERIOR_LIGHT_FAILED,
} InteriorLightResult;

typedef struct InteriorLightReport {
	double seconds;
	/* The result in a few words, for the caller's log line: the interior's
	 * size, the grid, the probes, the lightmap, the floor light and the
	 * reflection plane. */
	char summary[384];
} InteriorLightReport;

/* Bakes the probes and the lightmap of the cooked GLB `glb` (named `name`)
 * for its interior `interior`, with the light step's `samples` (NULL for the
 * defaults). An earlier bake in the GLB is replaced. The light strength of
 * `entry` becomes the intensity of the probes. The lightmap holds the light
 * at strength 1. A model that already has an emissive light block from the
 * cockpit bake keeps it and gets no lightmap, as the game reads one block per
 * model. The model also gets a reflection plane on the floor when enough of
 * the floor is smooth, or when `entry` turns it on, and loses any plane it
 * had otherwise. A tunnel (`entry->tunnel`) gets a lightmap without sky
 * visibility, and no reflection plane. On INTERIOR_LIGHT_BAKED, *out holds
 * the new GLB, which the caller frees, and *report gives the result for the
 * caller to log. The details go to the tool log. A model with probes from another bake
 * keeps them, unless `force` is set.
 *
 * With `debug_dir`, it writes these images there:
 * - <name>_surface.png: the lightmap;
 * - <name>_sky.png: the lightmap's sky visibility as grey, where white is 1;
 *   the texels that no triangle reads are dark blue; a tunnel has none;
 * - <name>_view.png: what the probes see, as a panorama from 3 m above the
 *   floor point, or from the middle of a tunnel's box;
 * - <name>_light.png: the same panorama, with only the light that reaches
 *   the surfaces;
 * - <name>_probes.png: the six faces of each probe, one probe per row;
 * - <name>_grid.png: the mean light of the grid, one block per layer. */
InteriorLightResult interior_light_bake_glb(const uint8_t* glb, size_t size, const char* name,
											const Interior* interior, const InteriorEntry* entry,
											const AeronEmissiveLightSamples* samples, const char* effects_dir,
											int jobs, AeronEmissiveLightGpu* gpu, const char* debug_dir,
											bool force, uint8_t** out, size_t* out_size,
											InteriorLightReport* report);

/* These two functions do this bake's part of baked_light.h, which is what
 * callers use.
 *
 * interior_light_extract makes the light pack of the cooked GLB `glb`,
 * which must have this bake's probes and lightmap. The pack holds them and
 * the reflection plane. The probes' layout in the pack has the model's
 * intensity. The caller frees *pack.
 *
 * interior_light_attach writes a pack's light into the cooked GLB `glb`, in
 * place of an earlier bake's, with the steps that the bake ends with. The
 * pack is refused when a part is missing or unknown, when the model has the
 * light block of another bake, or when the model doesn't load with its
 * light. The caller frees *out.
 *
 * Both return false with the reason in `error`. */
bool interior_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2], uint8_t** pack,
							size_t* pack_size, char* error, size_t error_size);
bool interior_light_attach(const uint8_t* glb, size_t size, const uint8_t* pack, size_t pack_size,
						   const uint64_t* key, uint8_t** out, size_t* out_size, char* error,
						   size_t error_size);

#endif
