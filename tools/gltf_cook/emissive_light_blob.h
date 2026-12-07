#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_BLOB_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_BLOB_H

/* Writes the emissive light block, `emissiveLightData`
 * (aeron/asset/flight_emissive_light.h). */

#include "aeron/asset/flight_emissive_light.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Writes `light` as a block, packed with zstd. It doesn't check the counts
 * and arrays: load the result to check it. Returns false when out of memory
 * or when the unpacked block would be 4 GiB or more. The caller frees *out. */
bool aeron_emissive_light_write(const AeronFlightEmissiveLight* light, uint8_t** out, size_t* out_size);

#endif
