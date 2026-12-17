#ifndef AERON_GLTF_COOK_SHIP_LIGHT_FILE_H
#define AERON_GLTF_COOK_SHIP_LIGHT_FILE_H

/* ship_light.c and ship_light_file.c share these functions. The other files
 * use ship_light.h. */

#include "cJSON.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Finds the components that the model's own `Default` profile hides. */
void ship_light_own_hidden(cJSON* json, int root, int component_count, uint32_t hidden[8]);

/* Removes the components that the model doesn't have from a set. */
void ship_light_clip_hidden(uint32_t hidden[8], int component_count);

/* Makes the light pack of a ship light. `hidden` is NULL when the bake hid
 * the parts of the model's own `Default` profile. The caller frees *pack.
 * Returns false when out of memory. */
bool ship_light_pack(const uint64_t key[2], const uint8_t* block, size_t block_size, const uint32_t* hidden,
					 uint8_t** pack, size_t* pack_size);

#endif
