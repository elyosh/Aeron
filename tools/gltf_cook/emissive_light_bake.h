#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_BAKE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_BAKE_H

/* The emissive light bake of a loaded model (emissive_light.h). */

#include "emissive_light.h"
#include "emissive_light_charts.h"

#include "aeron/asset/flight_model.h"
#include "cJSON.h"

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

/* Reads the box and the texel size from the model root's `emissiveLight` key.
 * When `key` is NULL, the defaults are used. Returns false and logs an error
 * when a value is wrong. */
bool emissive_light_read_settings(const cJSON* key, EmissiveBakeSettings* settings);

/* Reads the `emissiveLightScale` of each material into a new array. *scales is
 * NULL when no material has one. Returns false when a value is wrong, and logs
 * an error, or when out of memory. */
bool emissive_light_read_scales(const cJSON* json, float** scales);

/* Bakes the model's level-0 triangles, with `bvh` over them. out->width is 0
 * when no surface gets light. Returns false on failure, with a message in the
 * tool log. Free *out with Aeron_FlightEmissiveLightFree. */
bool emissive_light_bake(const AeronFlightModel* model, const AeronFaceBvh* bvh,
						 const EmissiveBakeSettings* settings, AeronFlightEmissiveLight* out,
						 AeronEmissiveLightReport* report);

#endif
