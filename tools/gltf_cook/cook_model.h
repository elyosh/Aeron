/*
 * The cook of one model into the GLB that the game loads: the cook itself,
 * then the cooked AERON_flight_model data.
 */

#ifndef AERON_GLTF_COOK_COOK_MODEL_H
#define AERON_GLTF_COOK_COOK_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gltf_cook.h"

/* Raise this version number when a change, including to the texture
 * encoders (imgbake), the LODs or the flight data, changes the GLB cooked
 * from the same glTF. The mod importer then converts the models again
 * instead of reusing the ones from the previous import.
 *
 * Also raise it when you change what the importer hashes to make a model's
 * source hash (source_hash in AeronGltfCookInput). The cook writes that
 * hash in the model, so a reused model keeps the old one. */
#define GLTF_COOK_VERSION 3

/* Cooks `input` into the GLB `glb`, then adds the cooked flight data, with
 * the probes bake in `probes_dir` when it is set. Both are done in memory,
 * and the GLB is written once, as <glb>.tmp, then renamed, so `glb` is never
 * a partly written file. On failure, <glb>.tmp is removed and `glb` is left
 * as it was. Messages go to the tool log. */
bool aeron_gltf_cook_model_input(const AeronGltfCookInput* input, const char* glb,
								 const AeronGltfCookOptions* opts, const char* probes_dir);

/* Writes `bytes` to `path` as <path>.tmp, then renames it, so `path` is never
 * a partly written file. On failure, <path>.tmp is removed and `path` is left
 * as it was. Messages go to the tool log. */
bool aeron_gltf_cook_replace_file(const char* path, const uint8_t* bytes, size_t size);

/* aeron_gltf_cook_model_input for the .gltf file `gltf`, whose .bin and
 * images are the files next to it. */
bool aeron_gltf_cook_model(const char* gltf, const char* glb, const AeronGltfCookOptions* opts,
						   const char* probes_dir);

#endif /* AERON_GLTF_COOK_COOK_MODEL_H */
