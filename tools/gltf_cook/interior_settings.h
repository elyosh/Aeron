#ifndef AERON_GLTF_COOK_INTERIOR_SETTINGS_H
#define AERON_GLTF_COOK_INTERIOR_SETTINGS_H

/* Reads the settings file of the interior light bake. OpenXWA ships it as
 * resources/remaster/interior_light.yaml, which describes the settings.
 *
 * A model gets the settings of the file, then those of the group that lists its
 * name, then those of its own entry. Each step only replaces the settings that
 * it gives.
 *
 * Two mods can ship different models with the same name. So each model name
 * has a list of entries, and each entry has a geometry hash. An entry only
 * applies to the model with that hash. Names are not case sensitive.
 *
 * The geometry hash is the hash of the geometry of the OPT file that the
 * model was converted from (opt_geometry_hash in opt2gltf). The caller
 * computes it from the OPT file: the model doesn't hold it. It is the same
 * on every machine, and it doesn't change when the converter does. A hash
 * of the converted model has neither property: the converted model isn't
 * the same on arm64 and x86-64. A model that has no OPT file can't have an
 * entry. */

#include "aeron/asset/flight_model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The maximum light strength. The game uses the light strength as the
 * intensity of the probe layout, which can't be higher than this. */
#define INTERIOR_MAX_LIGHT_STRENGTH AERON_FLIGHT_PROBE_MAX_INTENSITY

typedef enum InteriorFloorReflection {
	/* The bake decides, based on how rough the floor is. */
	INTERIOR_FLOOR_REFLECTION_AUTO,
	INTERIOR_FLOOR_REFLECTION_ON,
	INTERIOR_FLOOR_REFLECTION_OFF,
} InteriorFloorReflection;

/* Holds the settings for one model. */
typedef struct InteriorEntry {
	/* True when an entry matches both the model's name and its geometry. */
	bool matched;
	/* How many entries the file has for the model's name, whether one of
	 * them matches or not. */
	uint32_t name_entries;
	/* True when a group of the file lists the model. */
	bool in_group;
	/* False when the settings say not to bake the model. */
	bool bake;
	/* True when the entry gives a box for the interior. The box replaces the
	 * search. It is in metres, in the model frame (aeron axes, z up). */
	bool has_box;
	float box_min[3], box_max[3];
	/* True when the interior is the whole model instead of the space that the
	 * search finds. A box replaces both. */
	bool whole_model;
	/* False when the model's openings don't lead to the sky. */
	bool sky_visibility;
	InteriorFloorReflection floor_reflection;
	/* Multiplies the light from the emissive surfaces. */
	float light_strength;
} InteriorEntry;

typedef struct InteriorSettings InteriorSettings;

/* Reads a settings file. Returns NULL, with the reason in `error`, when the
 * file can't be read or has a mistake. */
InteriorSettings* interior_settings_load(const char* path, char* error, size_t error_cap);

void interior_settings_free(InteriorSettings* settings);

/* Looks up the settings for a model. `name` is its file name without the
 * extension, and `geometry` is its geometry hash, or 0 for a model without
 * an OPT file, which no entry matches. When `settings` is NULL, *entry gets
 * the default settings. */
void interior_settings_entry(const InteriorSettings* settings, const char* name, uint64_t geometry,
							 InteriorEntry* entry);

/* These return the number of models that the file's groups list, and the name
 * of the model at `index` as the file spells it. `settings` can be NULL, and
 * the count is then 0. */
uint32_t interior_settings_group_model_count(const InteriorSettings* settings);
const char* interior_settings_group_model(const InteriorSettings* settings, uint32_t index);

#endif
