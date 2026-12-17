#ifndef AERON_ASSET_FLIGHT_LIGHT_LOOK_H
#define AERON_ASSET_FLIGHT_LIGHT_LOOK_H

/*
 * A ship can have several lightmaps, each baked with different parts of
 * the model hidden. The set of hidden parts is called a look. The renderer
 * draws a ship with the look that is closest to the parts that it hides.
 *
 * A set of components is a uint32_t[8]: bit n % 32 of word n / 32 is
 * component n, as in AeronFlightComponentSet.
 */

#include <stdint.h>

#include "aeron/scene/gltf_mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Computes the surface of each component's triangles at full detail, in
 * square metres. `areas` has `count` values. */
void Aeron_FlightComponentAreas(const AeronGltfModel* render, float* areas, uint32_t count);

/* Returns the number of the look in `looks` that is closest to `hidden`.
 * The difference between two sets is the surface of the components that
 * only one of them has. When several looks are equally close, it returns the
 * first one. `areas` has the surfaces of `area_count` components, and the
 * components past them don't count. `look_count` is at least 1. */
uint32_t Aeron_FlightNearestLook(const uint32_t (*looks)[8], uint32_t look_count, const float* areas,
								 uint32_t area_count, const uint32_t hidden[8]);

#ifdef __cplusplus
}
#endif

#endif
