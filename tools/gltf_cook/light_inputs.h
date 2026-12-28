#ifndef AERON_GLTF_COOK_LIGHT_INPUTS_H
#define AERON_GLTF_COOK_LIGHT_INPUTS_H

/* Computes the keys of the light bakes. A key is a hash of everything that a
 * bake reads, so the same model in two mods has the same key. The mod importer
 * uses it to find the model's light in the previous import or in a light pack.
 *
 * When a bake starts to read a new value, add it in light_inputs.c. Otherwise
 * a model can get the light of a model with another value.
 *
 * Computing a key doesn't need a GPU. aeron_gltf_cook --light-inputs prints a
 * key and the hash of each of its parts. */

#include "emissive_light.h"
#include "interior_settings.h"
#include "ship_light.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Raise this when you change which values are hashed, or how. */
#define LIGHT_KEY_VERSION 1

/* The key functions call this with the hash of each part of a key, such as
 * "geometry". Compare the parts of two keys to find why the keys differ. */
typedef void (*LightInputsPart)(void* user, const char* name, const uint64_t hash[2]);

typedef struct LightInputs LightInputs;

/* Loads the cooked GLB `glb`. `effects_dir` is the folder of the effect
 * libraries, or NULL. `part` can be NULL, and `user` is passed to it. Returns
 * NULL and logs an error when the model can't be loaded. */
LightInputs* light_inputs_open(const uint8_t* glb, size_t size, const char* effects_dir, LightInputsPart part,
							   void* user);
void light_inputs_close(LightInputs* inputs);

/* Each function computes the key of one bake, and takes the same settings as
 * that bake. `denoiser_hash` comes from aeron_emissive_light_denoiser_hash.
 * When `samples` is NULL, the defaults are used. A key doesn't change when the
 * model already contains baked light. The functions return false when out of
 * memory, or when the model has a setting that the bake rejects. */
bool light_inputs_emissive_key(LightInputs* inputs, const uint64_t denoiser_hash[2],
							   const AeronEmissiveLightHints* hints, const AeronEmissiveLightSamples* samples,
							   bool force, uint64_t key[2]);
bool light_inputs_interior_key(LightInputs* inputs, const uint64_t denoiser_hash[2],
							   const InteriorEntry* entry, const AeronEmissiveLightSamples* samples,
							   uint64_t key[2]);
bool light_inputs_ship_key(LightInputs* inputs, const uint64_t denoiser_hash[2], const AeronFlightLook* look,
						   const ShipLightSkippedTags* skipped, const AeronEmissiveLightSamples* samples,
						   uint64_t key[2]);

#endif
