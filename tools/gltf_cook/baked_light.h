#ifndef AERON_GLTF_COOK_BAKED_LIGHT_H
#define AERON_GLTF_COOK_BAKED_LIGHT_H

/* Moves the baked light of a cooked model in and out of a light pack
 * (light_pack.h), so that another machine gives the same model the same
 * light without baking it.
 *
 * A model's baked light is what a light bake wrote into it:
 * - the emissive light bake (emissive_light.h) writes a light block;
 * - the interior light bake (interior_light.h) writes probes, a lightmap
 *   as the light block, and a reflection plane;
 * - the ship light bake (ship_light.h) writes a lightmap as the light
 *   block, and can write one more for each other look of the ship.
 *
 * The callers don't say which bake it is. The extract takes what the model
 * has, and the attach writes what the pack has. A model that gets a pack is
 * the same bytes as the model that the pack was made from.
 *
 * A pack holds the light of one bake, under that bake's key. So a ship
 * with several looks has a pack for each one, and the key tells the extract
 * which one to return. The attach removes the ship's other lights, so use
 * ship_light_write to write several packs.
 *
 * For the same reason, a model with the probes of the interior light bake
 * and the light block of another bake can't be extracted. No model gets
 * both today. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Makes the light pack of the cooked GLB `glb`. `key` is the key of the
 * bake that wrote the model's light, which the pack records. A model
 * without baked light gives a pack that says "no light": only call this for
 * a model whose bake ran. Returns false with the reason in `error` when the
 * model can't be read or has the light of both bakes. The caller frees
 * *pack. */
bool aeron_gltf_cook_baked_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2],
										 uint8_t** pack, size_t* pack_size, char* error, size_t error_size);

/* Writes the light of a pack into the cooked GLB `glb`, without a GPU. When
 * `key` isn't NULL, the pack must have that key. On success with
 * *has_light, *out holds the new model, which the caller frees. For a pack
 * that says "no light", *has_light is false and *out stays NULL: the model
 * gets nothing, as after a bake that found no light. Returns false with the
 * reason in `error` when the pack is damaged, has another key, or doesn't
 * fit the model. */
bool aeron_gltf_cook_baked_light_attach(const uint8_t* glb, size_t size, const uint8_t* pack,
										size_t pack_size, const uint64_t* key, uint8_t** out,
										size_t* out_size, bool* has_light, char* error, size_t error_size);

#endif
