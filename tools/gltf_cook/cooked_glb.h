#ifndef AERON_GLTF_COOK_COOKED_GLB_H
#define AERON_GLTF_COOK_COOKED_GLB_H

/* A cooked GLB opened for changes: its JSON and its binary chunk. The steps
 * that add cooked data to a model (flight_data.c, emissive_light.c) append
 * their data as buffer views and reference them from the nodes'
 * AERON_flight_model_cooked objects. */

#include "aeron/asset/flight_model.h"
#include "cJSON.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Glb {
	cJSON*   json;
	uint8_t* bin;
	size_t   bin_size;
	size_t   bin_capacity;
} Glb;

/* Reads a GLB. The binary chunk is copied. On failure, free it with
 * glb_free. */
bool glb_parse(const uint8_t* bytes, size_t size, Glb* glb);
void glb_free(Glb* glb);
/* Appends `bytes` 4-byte aligned as a new buffer view of buffer 0. */
bool glb_append_view(Glb* glb, const uint8_t* bytes, size_t size, uint32_t* view_index);
/* Writes the GLB. The caller frees *out. */
bool glb_serialize(const Glb* glb, uint8_t** out, size_t* out_size);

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

/* Loads the flight model and its merged render arrays from GLB bytes, without
 * the render BVH that the full build would make (and log about) when
 * `renderData` is missing. Free it with Aeron_FlightModelFree. */
bool glb_load_uncooked(const uint8_t* bytes, size_t size, AeronFlightModel* model);

#endif
