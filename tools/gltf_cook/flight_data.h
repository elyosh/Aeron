#ifndef AERON_GLTF_COOK_FLIGHT_DATA_H
#define AERON_GLTF_COOK_FLIGHT_DATA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aeron/asset/flight_model.h"

/* Adds cooked `simulationData` (per component) and `renderData` (model root)
 * in AERON_flight_model_cooked to a cooked GLB that uses AERON_flight_model,
 * replacing any existing ones, and verifies that the result loads without
 * warnings. If `probes_dir` is set, the probes bake in that directory
 * (bake.json, probes.ktx2, grid.ktx2) is added as the model root's
 * `probeData`, and the call fails if the bake files do not match. GLBs
 * without the extension are left unchanged (*applied = false, returns true);
 * with `probes_dir` set, they fail instead. When `source_hash` isn't NULL,
 * its two values are written as the model's `sourceHash` (cooked_glb.h). On
 * success with *applied, the caller frees *out. */
bool aeron_gltf_cook_flight_data(const uint8_t* in, size_t in_size, const char* probes_dir,
								 const uint64_t* source_hash, uint8_t** out, size_t* out_size, bool* applied,
								 char* error, size_t error_size);

/* What made the probes of a cooked GLB. */
typedef enum AeronCookedProbes {
	AERON_COOKED_PROBES_NONE,
	/* A bake from elsewhere, such as the Blender add-on's. */
	AERON_COOKED_PROBES_OTHER,
	/* The interior light bake, whose probeData has an `interiorLight` key. */
	AERON_COOKED_PROBES_INTERIOR_LIGHT,
} AeronCookedProbes;

/* Returns what made the probes of a cooked GLB. */
AeronCookedProbes aeron_gltf_cook_probe_source(const uint8_t* glb, size_t size);

/* Replaces the `probeData` of a cooked GLB with a probes bake in memory:
 * probe_bytes holds the text of bake.json, then probes.ktx2 and grid.ktx2.
 * With `interior_light` above 0, probeData gets an `interiorLight` key with
 * that version. The old probes' images are removed when they end the file.
 * The model root's `reflectionPlane` becomes `plane`, in the model frame, or
 * goes when `plane` is NULL. The rest of the GLB stays the same. Checks that
 * the result loads with its probes and its plane. On success, the caller
 * frees *out. */
bool aeron_gltf_cook_replace_probes(const uint8_t* in, size_t in_size, const uint8_t* const probe_bytes[3],
									const size_t probe_sizes[3], int interior_light,
									const AeronFlightReflectionPlane* plane, uint8_t** out, size_t* out_size,
									char* error, size_t error_size);

/* Reads the model root's `reflectionPlane` of a cooked GLB into `plane`, in
 * the model frame. Giving it back to aeron_gltf_cook_replace_probes writes
 * the same values in the file. *has_plane tells whether the model has a
 * plane. Returns false if the GLB can't be parsed or the plane lacks a
 * value. */
bool aeron_gltf_cook_reflection_plane(const uint8_t* in, size_t in_size, AeronFlightReflectionPlane* plane,
									  bool* has_plane, char* error, size_t error_size);

/* Removes what the interior light bake added to a cooked GLB: its probes,
 * its lightmap (an `emissiveLightData` with an `interiorLight` key) and the
 * reflection plane. *removed tells whether the GLB had any of them. *out is
 * always written, even when nothing was removed, and buffer 0 gets the size
 * of the binary chunk as its length. *out is then the same whether the GLB
 * was already baked or not, so a bake's key can be computed from it. On
 * success, the caller frees *out. */
bool aeron_gltf_cook_remove_interior_light(const uint8_t* in, size_t in_size, uint8_t** out, size_t* out_size,
										   bool* removed, char* error, size_t error_size);

/* Sets the intensity of the probes of a cooked GLB. Leaves *out NULL when
 * the GLB has no probes or already has this intensity. Otherwise, on
 * success, *out holds the new GLB and the caller frees it. */
bool aeron_gltf_cook_set_probe_intensity(const uint8_t* in, size_t in_size, float intensity, uint8_t** out,
										 size_t* out_size, char* error, size_t error_size);

#endif
