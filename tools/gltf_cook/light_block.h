#ifndef AERON_GLTF_COOK_LIGHT_BLOCK_H
#define AERON_GLTF_COOK_LIGHT_BLOCK_H

/* A model holds at most one emissive light block (`emissiveLightData`), and
 * more than one bake can write it. This is the code that the bakes share:
 * it puts a block into a model, removes one, and moves one through a light
 * pack. A bake that also writes other data, such as the interior light
 * bake's probes, keeps its own extract and attach, and uses the first
 * three functions for its block. The ship light bake can write more blocks,
 * for the other looks of the ship (LIGHT_BLOCK_SHIP_LOOKS), and has its own
 * code for them in ship_light_file.c. */

#include "cooked_glb.h"

#include "aeron/asset/flight_model.h"
#include "aeron/collision/face_bvh.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The interior light bake and the ship light bake each write their key
 * into their block's reference. A block whose reference has no marker comes
 * from the cockpit bake. */
#define LIGHT_BLOCK_INTERIOR_MARKER "interiorLight"
#define LIGHT_BLOCK_SHIP_MARKER "shipLight"

/* The cooked object has the model's block under the first key, and an array
 * with the ship light bake's other blocks under the second one. */
#define LIGHT_BLOCK_KEY "emissiveLightData"
#define LIGHT_BLOCK_SHIP_LOOKS "shipLightLooks"

/* What differs between the bakes when they write a block. */
typedef struct LightBlockKind {
	/* The bake writes this key into the block's reference, with
	 * `marker_version` as its value. NULL for the cockpit bake. */
	const char* marker;
	uint32_t marker_version;
	/* The id of the block's part in the bake's light packs
	 * (LightPackPartId). */
	uint32_t pack_part;
	/* Names the bake in messages, such as "emissive light". */
	const char* name;
	/* The block holds the light of the model's probes, so a model without
	 * probes can't take it. */
	bool needs_probes;
} LightBlockKind;

/* Tells whether the model has a block that the bake of `marker` wrote
 * (NULL for the cockpit bake). `cooked` may be NULL. */
bool light_block_is_from(const cJSON* cooked, const char* marker);

/* Tells whether the model has a block from a bake other than the one that
 * writes `marker` (NULL for the cockpit bake). The game reads one block per
 * model, so a bake must leave such a block where it is. `cooked` is the
 * model root's cooked object, and may be NULL. */
bool light_block_from_other_bake(const cJSON* cooked, const char* marker);

/* Removes the block that the bake of `marker` wrote, and returns whether
 * there was one. For the ship light bake, this also removes its blocks for other
 * looks. The bytes of the blocks are only removed when they are at the end of
 * the file, as they are after a bake. A block from another bake stays. */
bool light_block_drop(Glb* glb, cJSON* cooked, const char* marker);

/* Writes the cooked GLB `glb` without the block that the bake of `marker`
 * wrote to *out, which the caller frees. *removed says whether there was
 * one. A block from another bake stays. Returns false with the reason in
 * `error`. */
bool light_block_remove(const uint8_t* glb, size_t size, const char* marker, uint8_t** out, size_t* out_size,
						bool* removed, char* error, size_t error_size);

/* Adds `block` to the model that has `root` as its root node, writes the
 * model to *out, and loads it the way the game does to check that the block
 * fits. `mesh_hash` is the hash of the model's render triangles. Returns
 * NULL, or what went wrong. The bakes and light_block_attach both end with
 * this call, so a model that gets its light from a pack is identical to a
 * model that was baked. The caller frees *out. */
const char* light_block_add(Glb* glb, int root, const LightBlockKind* kind, const uint8_t* block,
							size_t block_size, uint64_t mesh_hash, uint8_t** out, size_t* out_size);

/* Returns the triangles of the model's render mesh. A block is baked for
 * them, and its reference records their hash (AeronFaceBvh_MeshHash). */
AeronFaceBvhGeometry light_block_render_geometry(const AeronFlightModel* model);

/* Makes the light pack of a model whose only baked light is a block of
 * `kind`. A model without a block gives a pack that says that the bake
 * found no light. A block from another bake is refused. The caller frees
 * *pack. Returns false with the reason in `error`. */
bool light_block_extract(const uint8_t* glb, size_t size, const LightBlockKind* kind, const uint64_t key[2],
						 uint8_t** pack, size_t* pack_size, char* error, size_t error_size);

/* Writes the block of a pack into the cooked GLB `glb`, in place of an
 * earlier block of `kind`. The pack is refused when it doesn't hold exactly
 * one block of `kind`, when the model has a block from another bake, or
 * when the block doesn't fit the model. With `key`, the pack must also have
 * that key. The caller frees *out. Returns false with the reason in
 * `error`. */
bool light_block_attach(const uint8_t* glb, size_t size, const LightBlockKind* kind,
						const uint8_t* pack_bytes, size_t pack_size, const uint64_t* key, uint8_t** out,
						size_t* out_size, char* error, size_t error_size);

#endif
