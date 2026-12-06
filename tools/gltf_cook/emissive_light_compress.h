#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_COMPRESS_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_COMPRESS_H

/* Compresses the light of the emissive light bake's entries, so that the
 * GPU decodes it (aeron/asset/flight_emissive_light.h): BC4 for the
 * emitters with one channel, BC6H for the RGB ones. */

#include "aeron/asset/flight_emissive_light.h"

#include <stdbool.h>

/* Compresses the light of `light`'s entries on up to `jobs` threads. The
 * tiles, the entries' emitters, and the BC4 and BC6H tile counts must be
 * set. values[k] is the light of entry k: its 64 texels in row order, one
 * channel after the other, each at least 0. Sets the entries' scales, and
 * allocates and fills the BC4 and BC6H tiles. Returns false when out of
 * memory. */
bool emissive_compress(AeronFlightEmissiveLight* light, const float* const* values, int jobs);

#endif
