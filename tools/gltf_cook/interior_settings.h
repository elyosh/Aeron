#ifndef AERON_GLTF_COOK_INTERIOR_SETTINGS_H
#define AERON_GLTF_COOK_INTERIOR_SETTINGS_H

/* The settings file of the interior light bake, which OpenXWA ships as
 * resources/remaster/interior_light.yaml (docs/interior_light_bake_plan.md,
 * 4.3). It sets the light strength of every model, and settings for single
 * models: a box that replaces the search, a light strength, the floor
 * reflection, or no bake at all.
 *
 * Two mods can ship different models with the same name, so each model name
 * holds a list of entries, and each entry is for the model whose geometry
 * hash it gives: the hash of its level-0 triangles (AeronFaceBvh_MeshHash).
 * Names are compared without case. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The highest light strength. The game takes it as the probe layout's
 * intensity, which can't be higher. */
#define INTERIOR_MAX_LIGHT_STRENGTH 16.0f

typedef enum InteriorFloorReflection {
	/* The bake decides from the floor's roughness. */
	INTERIOR_FLOOR_REFLECTION_AUTO,
	INTERIOR_FLOOR_REFLECTION_ON,
	INTERIOR_FLOOR_REFLECTION_OFF,
} InteriorFloorReflection;

/* The settings of one model. */
typedef struct InteriorEntry {
	/* An entry matched the model's name and geometry. */
	bool matched;
	/* The entries under the model's name, whether one matched or not. */
	uint32_t name_entries;
	/* False when the entry says not to bake the model. */
	bool bake;
	/* The entry gives the interior's box, which replaces the search. It is
	 * in the model frame (aeron axes, z up), in metres. */
	bool has_box;
	float box_min[3], box_max[3];
	InteriorFloorReflection floor_reflection;
	/* The factor on the light of the emissive surfaces: the entry's, else
	 * the file's, else 1. */
	float light_strength;
} InteriorEntry;

typedef struct InteriorSettings InteriorSettings;

/* Reads a settings file. Returns NULL, with the reason in `error`, when the
 * file can't be read or has a mistake. */
InteriorSettings* interior_settings_load(const char* path, char* error, size_t error_cap);

void interior_settings_free(InteriorSettings* settings);

/* The settings of the model called `name` (its file name without the
 * extension) whose level-0 triangles hash to `geometry`. With no settings
 * file (NULL), or no entry for the model, it gets the defaults. */
void interior_settings_entry(const InteriorSettings* settings, const char* name, uint64_t geometry,
							 InteriorEntry* entry);

#endif
