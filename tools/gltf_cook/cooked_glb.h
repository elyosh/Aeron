#ifndef AERON_GLTF_COOK_COOKED_GLB_H
#define AERON_GLTF_COOK_COOKED_GLB_H

/* A cooked GLB opened for changes: its JSON and its binary chunk. The steps
 * that add cooked data to a model (flight_data.c, light_block.c) append
 * their data as buffer views and reference them from the nodes'
 * AERON_flight_model_cooked objects. */

#include "aeron/asset/flight_model.h"
#include "cJSON.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Glb {
	cJSON* json;
	uint8_t* bin;
	size_t bin_size;
	size_t bin_capacity;
} Glb;

/* Reads a GLB. The binary chunk is copied. On failure, free it with
 * glb_free. */
bool glb_parse(const uint8_t* bytes, size_t size, Glb* glb);
void glb_free(Glb* glb);
/* Appends `bytes` 4-byte aligned as a new buffer view of buffer 0. */
bool glb_append_view(Glb* glb, const uint8_t* bytes, size_t size, uint32_t* view_index);
/* Removes buffer view `view` and its bytes when it is the last view and
 * ends the binary chunk, which it does after a bake appended it. The chunk
 * can end with up to 3 bytes of padding after it. Returns false, and
 * changes nothing, when it isn't the last. */
bool glb_drop_last_view(Glb* glb, int view);
/* Finds the bytes of the buffer view whose index is the number `index`, in
 * the binary chunk. Returns false when `index` isn't the index of a view
 * inside the chunk. */
bool glb_view_bytes(const Glb* glb, const cJSON* index, const uint8_t** bytes, size_t* size);
/* Writes the GLB. The caller frees *out. */
bool glb_serialize(const Glb* glb, uint8_t** out, size_t* out_size);

/* The extension `name` of node `root`, or NULL when the node doesn't have
 * it. Unlike glb_cooked_extension, this adds nothing to the model. */
cJSON* glb_root_extension(cJSON* json, int root, const char* name);
/* The node's AERON_flight_model_cooked object, made when it is missing.
 * NULL when the node doesn't exist or memory runs out. */
cJSON* glb_cooked_extension(cJSON* json, int node_index);
/* The model root and its component nodes, in order. The caller frees
 * *components. */
bool glb_flight_hierarchy(cJSON* json, int* root, int** components, int* component_count);
/* True when the asset lists AERON_flight_model in extensionsUsed. */
bool glb_uses_flight_extension(const cJSON* json);
/* Adds `field`: {version 1, bufferView `view`, `hash_field`: the hash in
 * 16 hex digits} to a cooked object. */
bool glb_add_reference(cJSON* extension, const char* field, const char* hash_field, uint32_t view,
					   uint64_t hash);

/* Writes `sourceHash` in the cooked object of the model root `root`, as 32
 * hex digits. The mod importer computes it from the files that the model
 * was made from. The light bakes' keys hash it instead of the cooked model,
 * because the cooked textures' bytes differ from one machine to another
 * (emissive_light.h). Cooking a model again removes it. */
bool glb_set_source_hash(cJSON* json, int root, const uint64_t hash[2]);
/* Reads the model's `sourceHash`. Returns false when it has none. */
bool glb_source_hash(cJSON* json, uint64_t hash[2]);
/* Reads the `sourceHash` of the GLB in `bytes`. Returns false when it has
 * none. */
bool glb_bytes_source_hash(const uint8_t* bytes, size_t size, uint64_t hash[2]);

/* Loads the flight model and its merged render arrays from GLB bytes, without
 * the render BVH that the full build would make (and log about) when
 * `renderData` is missing. Free it with Aeron_FlightModelFree. */
bool glb_load_uncooked(const uint8_t* bytes, size_t size, AeronFlightModel* model);

#endif
