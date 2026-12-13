#ifndef AERON_GLTF_COOK_INTERIOR_SETTINGS_H
#define AERON_GLTF_COOK_INTERIOR_SETTINGS_H

/* Reads the settings file of the interior light bake. OpenXWA ships it as
 * resources/remaster/interior_light.yaml (docs/interior_light_bake_plan.md,
 * 4.3). The file sets the light strength for all models. It can also have
 * settings for single models: a box that replaces the search, a light
 * strength, the floor reflection, or turning off the bake.
 *
 * The file can also list the models that are tunnels, with a light strength
 * for them (docs/death_star_tunnel_light_plan.md). A tunnel is a closed
 * tube or room that is open at its ends, such as a segment of the Death
 * Star tunnel. A model with a listed name is a tunnel whatever its geometry,
 * so the list has no geometry hashes.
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
	/* False when the entry says not to bake the model. */
	bool bake;
	/* True when the entry gives a box for the interior. The box replaces the
	 * search. It is in metres, in the model frame (aeron axes, z up). */
	bool has_box;
	float box_min[3], box_max[3];
	InteriorFloorReflection floor_reflection;
	/* This is true when the file lists the model's name as a tunnel,
	 * whatever the model's geometry. */
	bool tunnel;
	/* Multiplies the light from the emissive surfaces. It comes from the
	 * entry. Without one, a tunnel takes the tunnels' strength. Otherwise it
	 * is the file's strength, or 1 when the file gives none. */
	float light_strength;
} InteriorEntry;

typedef struct InteriorSettings InteriorSettings;

/* Reads a settings file. Returns NULL, with the reason in `error`, when the
 * file can't be read or has a mistake. */
InteriorSettings* interior_settings_load(const char* path, char* error, size_t error_cap);

void interior_settings_free(InteriorSettings* settings);

/* Looks up the settings for a model. `name` is its file name without the
 * extension, and `geometry` is its geometry hash, or 0 for a model without
 * an OPT file, which no entry matches. When `settings` is NULL or has no
 * entry for the model, *entry gets the default settings. For a model that
 * the file lists as a tunnel, the default settings also have `tunnel` set
 * and the tunnels' light strength. */
void interior_settings_entry(const InteriorSettings* settings, const char* name, uint64_t geometry,
							 InteriorEntry* entry);

/* These return the number of tunnel models that the file lists, and the
 * name of the model at `index` as the file spells it. `settings` can be
 * NULL, and the count is then 0. */
uint32_t interior_settings_tunnel_count(const InteriorSettings* settings);
const char* interior_settings_tunnel_name(const InteriorSettings* settings, uint32_t index);

#endif
