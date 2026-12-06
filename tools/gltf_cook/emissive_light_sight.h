#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_SIGHT_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_SIGHT_H

/* The sight test of the emissive light bake: which triangles the pilot can
 * see. Only these get lightmap texels.
 *
 * Rays leave the pilot's head in directions spread evenly over the sphere.
 * The head positions are the eye, the eye moved 15 cm along each axis, and
 * the 8 corners of the eye moved 10 cm along all three axes. A position is
 * dropped when a surface is between it and the eye.
 *
 * More rays go from each head position to the centre of each triangle and
 * to a point near each of its corners, so that small triangles are found
 * too. A triangle is seen when it is a ray's first hit and the ray meets
 * its front face: the side its vertex normals point to. Each optional part is
 * tested as if it were the only one shown, so a ray can see a triangle of
 * each optional part before the first surface that is always shown. */

#include "emissive_light_trace.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct EmissiveSight {
	uint8_t* seen;           /* per triangle: 1 when seen */
	uint32_t head_positions; /* the positions kept, the eye included */
	/* The share of the eye's directions whose first hit, with every part
	 * shown, is a front face. */
	double surface_share;
} EmissiveSight;

/* Runs the test from `eye`, in the model's frame, on up to `jobs` threads.
 * The result is the same with any number of threads. Returns false when out
 * of memory, with a message in the tool log. */
bool emissive_sight_test(const AeronGltfModel* model, const EmissiveTracer* tracer, const float eye[3],
						 int jobs, EmissiveSight* out);
void emissive_sight_free(EmissiveSight* sight);

#endif
