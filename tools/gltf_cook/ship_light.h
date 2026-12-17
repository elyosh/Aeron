#ifndef AERON_GLTF_COOK_SHIP_LIGHT_H
#define AERON_GLTF_COOK_SHIP_LIGHT_H

/* This is the ship light bake (docs/ship_light_bake_plan.md). It bakes the
 * light that a ship's own lit surfaces cast on the ship, such as its windows
 * and the lights of its hangar bay, into a static lightmap of the whole
 * model, with each texel's sky visibility. The lightmap goes into the model
 * as its emissive light block, which the game adds to the ship's light.
 * A ship without lit surfaces gets the lightmap too, for its sky
 * visibility, and its light is black.
 *
 * It is the surface light step of the interior light bake
 * (interior_surface_bake) without an interior: no probes and no light grid.
 *
 * Each bake uses one profile of the ship. The parts that the profile hides
 * get no texels, give no light and cast no shadow. The other parts are all
 * in place and at rest. The set of hidden parts is called the look of the
 * bake (ShipLightLook). The default look is the one of the `Default` profile.
 * A model always has its light, and can also have the lights of other looks,
 * each with its own lightmap.
 *
 * A craft's exterior model has no profiles of its own. The game hides the
 * same parts in it as in the craft model, so its looks come from the craft
 * model.
 *
 * Each bake gives a light pack (light_pack.h). ship_light_write then writes
 * the packs of all the looks into the model.
 *
 * The lightmap covers the triangles of the full-detail level. A model with
 * levels of detail also gets lower levels that read the same lightmap
 * (light_levels.h), which the game draws in place of the model's own.
 *
 * The texels are 1/600 of the ship's length, between 1 cm and 50 cm. A ship
 * that doesn't fit in the largest lightmap at that size gets the smallest
 * texels that fit. */

#include "emissive_light.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The version of the ship light bake, which its block records. Raise it
 * when a change gives another lightmap for the same inputs. */
#define SHIP_LIGHT_BAKE_VERSION 7

/* This fits every profile name that a component set can have. */
#define SHIP_LIGHT_PROFILE_NAME 64

/* The materials with one of these tags give no light. The game can hide
 * such a material in flight, as it hides an engine glow at low throttle,
 * and the baked light would then stay on the hull without its source. A
 * tag that the model doesn't have changes nothing. */
typedef struct ShipLightSkippedTags {
	const char* const* names;
	uint32_t count;
} ShipLightSkippedTags;

/* This lists the parts of a ship that are hidden for a bake. Bit c % 32 of
 * hidden[c / 32] is component c. The functions below take NULL for the parts
 * that the model's own `Default` profile hides. They ignore the components
 * that the model doesn't have. */
typedef struct ShipLightLook {
	uint32_t hidden[8];
} ShipLightLook;

/* Sets *look to the parts that a profile hides, such as "Default" or
 * "Medical". The name can be written in any case. `json` is the model's JSON
 * (GltfJson_Read). For a craft's exterior model, give the craft model's JSON.
 * As in the game, a profile that hides nothing gives the parts of `Default`.
 * Returns false when it isn't a flight model, or when it has no such profile.
 * `Default` is never missing: it hides nothing in a model that doesn't have
 * it. */
bool ship_light_profile_look(const char* json, size_t size, const char* profile, ShipLightLook* look);

typedef struct ShipLightProfile {
	char name[SHIP_LIGHT_PROFILE_NAME]; /* as in component sets, such as "default_2" */
	ShipLightLook look;
} ShipLightProfile;

/* Lists all the profiles of a ship, with the parts that they hide in the
 * model whose JSON is `json`. `craft_json` is the JSON of the craft model for
 * an exterior model, and NULL otherwise. `default` comes first, and the
 * others are sorted by name. The looks follow the same rules as
 * ship_light_profile_look, and leave out the components that the model
 * doesn't have, so profiles that look the same have equal looks. The caller
 * frees *profiles. Returns false when one isn't a flight model, or when out
 * of memory. */
bool ship_light_list_profiles(const char* json, size_t size, const char* craft_json, size_t craft_size,
							  ShipLightProfile** profiles, size_t* count);

typedef enum ShipLightResult {
	/* *pack holds the light pack of the bake. */
	SHIP_LIGHT_BAKED,
	/* No surface of the model gets texels, so this look gets no lightmap:
	 * the model has no triangle, or the profile hides them all, or they
	 * are all blended. */
	SHIP_LIGHT_NO_SURFACE,
	/* The model has the emissive light block of another bake, such as a
	 * cockpit's, and the game reads one block per model. */
	SHIP_LIGHT_KEPT,
	/* The model is too large for a lightmap, so it gets none. The tool log
	 * has a warning with the limits. */
	SHIP_LIGHT_TOO_LARGE,
	/* The tool log says why. */
	SHIP_LIGHT_FAILED,
} ShipLightResult;

typedef struct ShipLightReport {
	double seconds;
	/* The result in a few words, for the caller's log line: the lightmap,
	 * and what the bake left out. */
	char summary[384];
} ShipLightReport;

/* Computes the key of a bake of the cooked GLB `glb`, without a GPU. It
 * hashes the model's `sourceHash` (cooked_glb.h), the skipped tags, the
 * samples, `denoiser_hash` (aeron_emissive_light_denoiser_hash) and
 * SHIP_LIGHT_BAKE_VERSION, so every machine computes the same key for the
 * same model of the same mod. A model without a `sourceHash` gets a hash of
 * the effect library files that it names and of its own bytes instead,
 * which differs between machines. Those bytes leave out an earlier ship
 * light, so a baked model keeps the key it had before its bake. The order
 * of the tags doesn't change the key. `samples` may be NULL for the
 * defaults.
 *
 * A `look` that hides other parts than the model's own `Default` profile is
 * hashed too. A `look` that hides the same parts gives the same key as
 * NULL, so it gets the same light pack.
 *
 * Returns false if the GLB can't be parsed or a file can't be read. */
bool ship_light_input_hash(const uint64_t denoiser_hash[2], const uint8_t* glb, size_t size,
						   const char* effects_dir, const ShipLightLook* look,
						   const ShipLightSkippedTags* skipped, const AeronEmissiveLightSamples* samples,
						   uint64_t hash[2]);

typedef struct ShipLightModel ShipLightModel;

/* Opens the cooked GLB `glb` (named `name` in messages). An earlier ship
 * light in it has no effect on the bakes. `effects_dir` must stay valid
 * until ship_light_close, and `glb` can be freed. Returns NULL when nothing
 * can be baked, with the reason in *result: SHIP_LIGHT_KEPT,
 * SHIP_LIGHT_NO_SURFACE or SHIP_LIGHT_FAILED. */
ShipLightModel* ship_light_open(const uint8_t* glb, size_t size, const char* name,
								const ShipLightSkippedTags* skipped, const char* effects_dir,
								ShipLightResult* result);
void ship_light_close(ShipLightModel* model);

/* Bakes one look of the model, with the light step's `samples` (NULL for
 * the defaults). `name` names the model and the look in messages, and `key`
 * is the key of the bake (ship_light_input_hash). On SHIP_LIGHT_BAKED, *pack
 * is the light pack, which the caller frees, and *report gives the result
 * for the caller to log. Otherwise *pack stays NULL. The details go to the
 * tool log.
 *
 * With `debug_dir`, it writes the lightmap's pictures there, named after
 * `name` (interior_surface_write_images). */
ShipLightResult ship_light_bake(ShipLightModel* model, const char* name, const ShipLightLook* look,
								const uint64_t key[2], const AeronEmissiveLightSamples* samples, int jobs,
								AeronEmissiveLightGpu* gpu, const char* debug_dir, uint8_t** pack,
								size_t* pack_size, ShipLightReport* report);

typedef struct ShipLightPack {
	const uint8_t* bytes;
	size_t size;
} ShipLightPack;

/* Writes the cooked GLB `glb` with the lights of `packs` to *out, which the
 * caller frees. The first pack is the light of the default look. The order
 * of the others doesn't change the result. All the ship lights that the
 * model already has are removed.
 *
 * It refuses a pack that isn't from this bake or that doesn't fit the model,
 * two packs for the same look, and a model with the light block of another
 * bake. Returns false with the reason in `error`.
 *
 * The default look's light is the model's `emissiveLightData`, and the
 * other ones are in the array `shipLightLooks` beside it. Each light has the
 * `key` of its bake, and lists the components that its look hides in
 * `hidden`. */
bool ship_light_write(const uint8_t* glb, size_t size, const ShipLightPack* packs, uint32_t count,
					  uint8_t** out, size_t* out_size, char* error, size_t error_size);

/* Makes the light pack of the model's ship light whose bake had the key
 * `key`. The pack is identical to the one that the bake gave. A model from
 * an older version has one light without a key, and gives that one for any
 * key. The caller frees *pack. Returns false with the reason in `error` when
 * the model has no such light. */
bool ship_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2], uint8_t** pack,
						size_t* pack_size, char* error, size_t error_size);

/* Returns whether the ship lights of the model are exactly the ones of these
 * bakes. `keys` has the default look's key first. With a `count` of 0,
 * returns whether the model has no ship light. A model from an older version
 * has one light without a key, which any single key matches. */
bool ship_light_matches(const uint8_t* glb, size_t size, const uint64_t (*keys)[2], size_t count);

/* Returns whether the model whose JSON chunk is `json` has a ship light.
 * A caller that reads only that chunk (GltfJson_Read) can tell this way
 * which models aeron_gltf_cook_remove_ship_light would change. */
bool ship_light_json_has_light(const char* json, size_t size);

/* Writes the cooked GLB `in` without its ship lights to *out, which the
 * caller frees. *removed says whether it had one. The block of another bake
 * stays. Returns false with the reason in `error`. */
bool aeron_gltf_cook_remove_ship_light(const uint8_t* in, size_t in_size, uint8_t** out, size_t* out_size,
									   bool* removed, char* error, size_t error_size);

#endif
