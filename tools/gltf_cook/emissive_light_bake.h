#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_BAKE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_BAKE_H

/* The emissive light bake of a loaded model (emissive_light.h). */

#include "emissive_light.h"
#include "emissive_light_charts.h"

#include "aeron/asset/flight_model.h"

#include <stdbool.h>

typedef struct EmissiveBakeSettings {
	AeronEmissiveLightHints hints;
	bool has_box;
	float box_min[3], box_max[3]; /* in the model's frame (Aeron axes) */
	float texel;                  /* the base texel size, in metres */
	/* Per material, its emissiveLightScale. NULL when every material has
	 * the default, 1. */
	const float* material_scales;
	const char* effects_dir; /* the folder of the effect libraries, or NULL */
	AeronEmissiveLightSamples samples;
	int jobs;
	AeronEmissiveLightGpu* gpu;
} EmissiveBakeSettings;

/* Bakes the model's level-0 triangles, with `bvh` over them. out->width is 0
 * when no surface gets light. Returns false on failure, with a message in the
 * tool log. Free *out with Aeron_FlightEmissiveLightFree. */
bool emissive_light_bake(const AeronFlightModel* model, const AeronFaceBvh* bvh,
						 const EmissiveBakeSettings* settings, AeronFlightEmissiveLight* out,
						 AeronEmissiveLightReport* report);

/* Returns the component of a level-0 triangle: the component of its
 * mesh-table row, or of the control that the row belongs to. UINT32_MAX
 * when it has none. */
uint32_t emissive_triangle_component(const AeronFlightModel* model, uint32_t triangle);

/* Sets the lightmap's size and its corner UVs from a packing. out->corner_uvs
 * must hold 3 * triangle_count UVs. */
void emissive_bake_corner_uvs(const EmissivePacking* packing, uint32_t triangle_count,
							  AeronFlightEmissiveLight* out);

/* Hashes the files in `effects_dir` of the effect libraries that the GLB
 * `glb` names, with the libraries' names, for the input hash of a bake that
 * reads them. A file that doesn't exist is hashed as missing. Returns false
 * when the GLB can't be parsed or a file can't be read. */
bool emissive_hash_libraries(const uint8_t* glb, size_t size, const char* effects_dir, uint64_t hash[2]);

#endif
