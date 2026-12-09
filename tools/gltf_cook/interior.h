#ifndef AERON_GLTF_COOK_INTERIOR_H
#define AERON_GLTF_COOK_INTERIOR_H

/* Finds the interior of a model: the space around a floor point that the
 * model encloses, such as a hangar's bay around its inside_hangar
 * hardpoint. The interior light bake puts its probes there
 * (docs/interior_light_bake_plan.md, 4.2). Hangar models often hold part of
 * the ship's outside too, which the interior leaves out.
 *
 * The search fills voxels of 2 m, starting 3 m above the floor point. A voxel
 * can be part of the interior when it isn't more than 2 m below the floor
 * point, when at most 35% of its rays leave the model and at most 30% hit the
 * back of a face, and when a ray straight up hits the model. Every face
 * stops the rays, glass included: it bounds the interior. The fill moves to
 * a voxel's 6 neighbours when no face lies between their centres. Past an
 * opening to the outside, such as a hangar's door, it doesn't enter another
 * enclosed space. The interior is the bounding box of the filled voxels. */

#include "emissive_light_trace.h"

#include "aeron/asset/flight_model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The fill stops after this many voxels. */
#define INTERIOR_MAX_VOXELS 400000u

typedef enum InteriorResult {
	INTERIOR_FOUND,
	/* The model has no floor point to start from. */
	INTERIOR_NO_START,
	/* The model doesn't enclose the space above the floor point. */
	INTERIOR_OUTSIDE,
	/* The model doesn't load, or memory ran out. The tool log says why. */
	INTERIOR_FAILED,
} InteriorResult;

/* Bits of interior_problems: signs that the search went wrong. */
enum {
	/* The fill reached INTERIOR_MAX_VOXELS. */
	INTERIOR_FILL_LIMIT = 1u << 0,
	/* The voxels fill less than 25% of the box. */
	INTERIOR_SPARSE = 1u << 1,
	/* The box is wider than 600 m on one axis. */
	INTERIOR_WIDE = 1u << 2,
};

typedef struct Interior {
	/* The floor point that the search started from, in the model frame
	 * (aeron axes), in metres. */
	float floor[3];
	/* The interior's box, in the model frame, in metres. */
	float min[3], max[3];
	/* The filled voxels, and the share of the box that they fill. */
	uint32_t voxels;
	float filled;
	/* The share of the rays from the start point that leave the model. */
	float start_escape;
	bool fill_limit;
	uint64_t rays;
	double seconds;
} Interior;

/* Finds the interior of a model around `floor`, with `tracer` over its
 * level-0 triangles (emissive_trace_create_solid), on up to `jobs` threads.
 * The result doesn't depend on the thread count. */
InteriorResult interior_find(const AeronFlightModel* model, const EmissiveTracer* tracer,
							 const float floor[3], int jobs, Interior* interior);

/* The floor point of a hangar model: its inside_hangar hardpoint. False when
 * it has none. */
bool interior_hangar_floor(const AeronFlightModel* model, float floor[3]);

/* Loads a cooked GLB and finds its interior around its inside_hangar
 * hardpoint, the only floor point that the bake knows so far.
 * *geometry_hash receives the hash of its level-0 triangles
 * (AeronFaceBvh_MeshHash), which the interior light settings use to tell
 * models apart. */
InteriorResult interior_find_glb(const uint8_t* bytes, size_t size, int jobs, Interior* interior,
								 uint64_t* geometry_hash);

/* The INTERIOR_* bits of a found interior's problems. */
uint32_t interior_problems(const Interior* interior);

#endif
