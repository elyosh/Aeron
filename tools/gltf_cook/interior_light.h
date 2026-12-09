#ifndef AERON_GLTF_COOK_INTERIOR_LIGHT_H
#define AERON_GLTF_COOK_INTERIOR_LIGHT_H

/* The interior light bake of a hangar (docs/interior_light_bake_plan.md).
 * So far, the light of the surfaces in and around the bay: a lightmap that
 * only the bake uses. The rays of the probes and the grid read it where they
 * hit (interior_surface_radiance). */

#include "effect_library_texels.h"
#include "emissive_light.h"
#include "emissive_light_trace.h"
#include "interior.h"

#include "aeron/asset/flight_model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The light of the surfaces: a lightmap of the triangles whose bounds touch
 * the interior's box, grown by 4 m. */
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
} InteriorSurface;

typedef struct InteriorSurfaceReport {
	uint32_t emitter_points;
	uint32_t triangles; /* with texels */
	uint32_t charts;
	uint32_t texels, tiles;
	uint64_t light_rays, bounce_rays;
	double emitter_seconds, xatlas_seconds, layout_seconds, light_seconds, bounce_seconds, denoise_seconds;
	double seconds;
} InteriorSurfaceReport;

typedef struct InteriorSurfaceInput {
	const AeronFlightModel* model;
	/* Over the model's level-0 triangles, with no optional part. */
	const EmissiveTracer* tracer;
	const Interior* interior;
	ModelTexels* texels; /* the model's atlases */
	const char* effects_dir;
	/* The light step's samples per texel and the passes of the bounce, 0
	 * for the defaults (256 and 2). */
	uint32_t samples, bounces;
	int jobs;
	AeronEmissiveLightGpu* gpu;
} InteriorSurfaceInput;

/* Bakes the light of the surfaces. out->width is 0 when the model has no
 * emissive surface. Returns false on failure, with a message in the tool
 * log. */
bool interior_surface_bake(const InteriorSurfaceInput* in, InteriorSurface* out,
						   InteriorSurfaceReport* report);
void interior_surface_free(InteriorSurface* surface);

/* Decodes every page of the model's atlases that its materials use, so that
 * several threads can then call interior_surface_radiance. Returns false
 * when out of memory. */
bool interior_decode_pages(ModelTexels* texels, const AeronGltfModel* render);

/* Reads the light that reaches a hit triangle, irradiance / pi in RGB, with
 * bilinear filtering. Returns false when the triangle has no texels. */
bool interior_surface_light(const InteriorSurface* surface, const EmissiveHit* hit, float rgb[3]);

/* The light that leaves the front of a hit triangle toward the ray, as
 * radiance in RGB: its emission plus its diffuse colour times the light of
 * the surface there. A triangle without texels gives only its emission. */
void interior_surface_radiance(const InteriorSurface* surface, const AeronGltfModel* render,
							   ModelTexels* texels, const EmissiveHit* hit, float rgb[3]);

/* Bakes the surface light of the cooked GLB `glb` (named `name`), whose
 * interior is `interior`, and logs a report. With `debug_dir`, writes
 * images there: <name>_surface.png, the lightmap, and two panoramas from
 * 3 m above the floor point: <name>_view.png, what the probes will see, and
 * <name>_light.png, only the light that reaches the surfaces. */
bool interior_light_surface_glb(const uint8_t* glb, size_t size, const char* name, const Interior* interior,
								const char* effects_dir, int jobs, AeronEmissiveLightGpu* gpu,
								const char* debug_dir);

#endif
