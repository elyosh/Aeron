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
 * The bake is of the ship as its `Default` profile shows it, with every
 * other part in place and at rest. The parts that this profile hides get no
 * texels, give no light and cast no shadow.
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
#define SHIP_LIGHT_BAKE_VERSION 6

/* The materials with one of these tags give no light. The game can hide
 * such a material in flight, as it hides an engine glow at low throttle,
 * and the baked light would then stay on the hull without its source. A
 * tag that the model doesn't have changes nothing. */
typedef struct ShipLightSkippedTags {
	const char* const* names;
	uint32_t count;
} ShipLightSkippedTags;

typedef enum ShipLightResult {
	/* *out holds the GLB with its new lightmap. */
	SHIP_LIGHT_BAKED,
	/* No surface of the model gets texels, so the model gets no lightmap:
	 * it has no triangle, or the default profile hides them all, or they
	 * are all blended. When the model had a ship light from an earlier
	 * bake, *out holds the GLB without it. Otherwise *out stays NULL. */
	SHIP_LIGHT_NO_SURFACE,
	/* The model has the emissive light block of another bake, such as a
	 * cockpit's, and the game reads one block per model. */
	SHIP_LIGHT_KEPT,
	/* The model is too large for a lightmap, so it gets none. The tool log
	 * has a warning with the limits. *out is as for SHIP_LIGHT_NO_SURFACE. */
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
 * defaults. Returns false if the GLB can't be parsed or a file can't be
 * read. */
bool ship_light_input_hash(const uint64_t denoiser_hash[2], const uint8_t* glb, size_t size,
						   const char* effects_dir, const ShipLightSkippedTags* skipped,
						   const AeronEmissiveLightSamples* samples, uint64_t hash[2]);

/* Bakes the ship light of the cooked GLB `glb` (named `name` in messages),
 * with the light step's `samples` (NULL for the defaults). An earlier ship
 * light in the GLB is replaced. When *out isn't NULL, it holds the new GLB,
 * which the caller frees. On SHIP_LIGHT_BAKED, *report gives the result
 * for the caller to log. The details go to the tool log.
 *
 * With `debug_dir`, it writes the lightmap's pictures there
 * (interior_surface_write_images). */
ShipLightResult ship_light_bake_glb(const uint8_t* glb, size_t size, const char* name,
									const ShipLightSkippedTags* skipped,
									const AeronEmissiveLightSamples* samples, const char* effects_dir,
									int jobs, AeronEmissiveLightGpu* gpu, const char* debug_dir,
									uint8_t** out, size_t* out_size, ShipLightReport* report);

/* These two functions do this bake's part of baked_light.h, which is what
 * callers use.
 *
 * ship_light_extract makes the light pack of the cooked GLB `glb`. The pack
 * holds the model's ship light, or says "no light" when the model has no
 * light block. The caller frees *pack.
 *
 * ship_light_attach writes a pack's light into the cooked GLB `glb`, in
 * place of an earlier ship light, with the step that the bake ends with.
 * The pack is refused when it comes from another bake, when the model has
 * the light block of another bake, or when the model doesn't load with its
 * light. The caller frees *out.
 *
 * Both return false with the reason in `error`. */
bool ship_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2], uint8_t** pack,
						size_t* pack_size, char* error, size_t error_size);
bool ship_light_attach(const uint8_t* glb, size_t size, const uint8_t* pack, size_t pack_size,
					   const uint64_t* key, uint8_t** out, size_t* out_size, char* error, size_t error_size);

/* Returns whether the model whose JSON chunk is `json` has a ship light.
 * A caller that reads only that chunk (GltfJson_Read) can tell this way
 * which models aeron_gltf_cook_remove_ship_light would change. */
bool ship_light_json_has_light(const char* json, size_t size);

/* Writes the cooked GLB `in` without its ship light to *out, which the
 * caller frees. *removed says whether it had one. The block of another bake
 * stays. Returns false with the reason in `error`. */
bool aeron_gltf_cook_remove_ship_light(const uint8_t* in, size_t in_size, uint8_t** out, size_t* out_size,
									   bool* removed, char* error, size_t error_size);

#endif
