#ifndef AERON_ASSET_FLIGHT_LIGHT_LOOK_H
#define AERON_ASSET_FLIGHT_LIGHT_LOOK_H

/*
 * A ship can have several lightmaps, each baked with different parts of
 * the model hidden, or with the materials of another skin (a variant of
 * KHR_materials_variants). These parts and skins are called a look. The
 * renderer draws a ship with the look that is closest to what it shows.
 *
 * A set of components or variants is a uint32_t[8]: bit n % 32 of word
 * n / 32 is number n, as in AeronFlightComponentSet.
 */

#include <stdint.h>

#include "aeron/scene/gltf_mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AeronFlightLook {
	uint32_t hidden[8];
	/* The look is for these skins. When it is empty, the look is for every
	 * skin that no other look has, and for the model's own materials. */
	uint32_t variants[8];
} AeronFlightLook;

/* Computes the surface of each component's triangles at full detail, in
 * square metres. `areas` has `count` values. */
void Aeron_FlightComponentAreas(const AeronGltfModel* render, float* areas, uint32_t count);

/* Returns the number of the look in `looks` that is closest to a ship that
 * hides the components `hidden` and shows `variant` (AERON_GLTF_NO_VARIANT
 * for its own materials).
 *
 * The hidden components come first, because a wrong one is a larger error
 * than the light of another skin. The difference between two sets is the
 * surface of the components that only one of them has. When several looks are
 * equally close, it prefers one that has the variant, then one for every
 * skin, then the first one.
 *
 * `areas` has the surfaces of `area_count` components, and the components past
 * them don't count. `look_count` is at least 1. */
uint32_t Aeron_FlightNearestLook(const AeronFlightLook* looks, uint32_t look_count, const float* areas,
								 uint32_t area_count, const uint32_t hidden[8], uint32_t variant);

#ifdef __cplusplus
}
#endif

#endif
