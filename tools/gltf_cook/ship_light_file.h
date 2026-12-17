#ifndef AERON_GLTF_COOK_SHIP_LIGHT_FILE_H
#define AERON_GLTF_COOK_SHIP_LIGHT_FILE_H

/* The ship_light*.c files share these functions. The other files use
 * ship_light.h. */

#include "ship_light.h"

#include "cJSON.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Finds the components that the model's own `Default` profile hides. */
void ship_light_own_hidden(cJSON* json, int root, int component_count, uint32_t hidden[8]);

/* Removes the components that the model doesn't have from a set. */
void ship_light_clip_hidden(uint32_t hidden[8], int component_count);

bool ship_light_has_variants(const AeronFlightLook* look);

/* Makes the light pack of a ship light. `own_profile` says that the look
 * hides the parts of the model's own `Default` profile. The caller frees
 * *pack. Returns false when out of memory. */
bool ship_light_pack(const uint64_t key[2], const uint8_t* block, size_t block_size,
					 const AeronFlightLook* look, bool own_profile, uint8_t** pack, size_t* pack_size);

/* Makes the light scale of each material: 0 for the materials with a
 * skipped tag, and 1 for the others. *scales stays NULL when no material is
 * skipped. *count gets the number of materials with a skipped tag.
 * Returns false when out of memory. */
bool ship_light_material_scales(const AeronGltfModel* render, const ShipLightSkippedTags* skipped,
								float** scales, uint32_t* count);

#endif
