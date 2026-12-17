#ifndef AERON_GLTF_COOK_INTERIOR_H
#define AERON_GLTF_COOK_INTERIOR_H

/* Finds the interior of a model: the enclosed space around a point on its
 * floor. In a hangar, this is the bay around the inside_hangar hardpoint.
 * The interior light bake puts its probes in that space
 * (docs/interior_light_bake_plan.md, 4.2). Hangar models often include part
 * of the ship's outer hull too, and the search leaves it out.
 *
 * The search fills 2 m voxels, starting 3 m above the floor point. A voxel
 * can be part of the interior when:
 * - its centre is at most 2 m below the floor point;
 * - at most 35% of its rays leave the model, and at most 30% hit the back of
 *   a face;
 * - a ray straight up hits the model.
 * All faces stop the rays, including glass, so glass acts as a wall. The fill
 * moves from a voxel to its 6 neighbours when no face lies between them.
 * Once it has gone through an opening to the outside, such as a hangar door,
 * it doesn't go into another enclosed space. The interior is the bounding
 * box of the filled voxels. */

#include "emissive_light.h"
#include "emissive_light_trace.h"
#include "interior_settings.h"

#include "aeron/asset/flight_model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The fill stops after this many voxels, which is 32 million m³. The limit
 * only bounds the search's time and memory when the fill leaks into a very
 * large model. It isn't a guess of how large an interior can be. Searches
 * of 3 to 4 million voxels took 6 to 21 s and under 250 MiB. The largest
 * interior known is the Predator Star Destroyer's hangar decks and docking
 * well in TFTC, with 1,675,000 voxels. */
#define INTERIOR_MAX_VOXELS 4000000u

typedef enum InteriorResult {
	INTERIOR_FOUND,
	/* The model has no floor point to start from. */
	INTERIOR_NO_START,
	/* The model doesn't enclose the point above the floor point, or that
	 * point is inside a wall. */
	INTERIOR_OUTSIDE,
	/* The model doesn't load, or memory ran out. The tool log says why. */
	INTERIOR_FAILED,
	/* The settings file turns off the bake for this model. */
	INTERIOR_NOT_BAKED,
} InteriorResult;

/* interior_problems returns these bits. Each one is a sign that the search
 * went wrong. */
enum {
	/* The fill reached INTERIOR_MAX_VOXELS. */
	INTERIOR_FILL_LIMIT = 1u << 0,
	/* The voxels fill less than 25% of the box. */
	INTERIOR_SPARSE = 1u << 1,
};

typedef struct Interior {
	/* The floor point where the search starts. All positions here are in
	 * metres, in the model frame (aeron axes). */
	float floor[3];
	/* This is false for a tunnel, which has no floor point. `floor` is then
	 * 0. */
	bool has_floor;
	/* The box around the interior. */
	float min[3], max[3];
	/* True when the box comes from the settings file. There is no search
	 * then, and the fields below are 0. */
	bool from_settings;
	/* This is true when the box is the bounds of the model's level-0
	 * triangles, as for a tunnel that has no box in the settings file. The
	 * search doesn't run then either. */
	bool from_bounds;
	/* voxels is the number of filled voxels. filled is the part of the box
	 * that they fill, from 0 to 1. */
	uint32_t voxels;
	float filled;
	/* start_escape and start_back are the parts of the start point's rays
	 * that leave the model and that hit the back of a face. start_covered is
	 * true when a ray straight up from the start point hits the model. They
	 * show why a start point isn't in an interior. */
	float start_escape, start_back;
	bool start_covered;
	bool fill_limit;
	uint64_t rays;
	double seconds;
	/* The filled voxels, one byte each, 1 when filled:
	 * open[(z * open_size[1] + y) * open_size[0] + x]. Voxel (0, 0, 0) is the
	 * one at min, and voxels are INTERIOR_VOXEL apart. The surface light bake
	 * uses them to find the texels that the interior can't see. NULL when the
	 * box comes from the settings file. interior_free frees it. */
	uint8_t* open;
	int32_t open_size[3];
} Interior;

/* The side of the search's voxels, in metres. */
#define INTERIOR_VOXEL 2.0f

/* Frees what interior_find allocated. */
void interior_free(Interior* interior);

/* Finds the interior around `floor`. `tracer` must cover the model's
 * level-0 triangles (emissive_trace_create_solid). The search traces its
 * rays on `gpu`, which it takes while it works, or on up to `jobs` threads
 * when `gpu` is NULL. It gives the same result with any number of threads.
 * On the GPU, rounding can make a voxel next to a limit come out the other
 * way. Returns INTERIOR_FAILED when the GPU fails or memory runs out. */
InteriorResult interior_find(const AeronFlightModel* model, const EmissiveTracer* tracer,
							 const float floor[3], int jobs, AeronEmissiveLightGpu* gpu, Interior* interior);

/* Gets the floor point of a hangar model, which is its inside_hangar
 * hardpoint. Returns false when the model has no such hardpoint. */
bool interior_hangar_floor(const AeronFlightModel* model, float floor[3]);

/* Loads a cooked GLB and finds its interior. `name` is the model's name,
 * which is looked up in `settings`. `settings` can be NULL. When the model's
 * entry gives a box, the function uses that box. Otherwise, it searches
 * around the inside_hangar hardpoint, which is the only floor point that the
 * bake knows so far. A model that the settings list as a tunnel needs no
 * floor point and gets no search: its interior is the entry's box, or else
 * the bounds of its level-0 triangles. The model's settings go to *entry.
 * `geometry_hash` is the hash of the geometry of the OPT file that the model
 * was converted from (interior_settings.h): the settings use it to tell
 * models with the same name apart. Pass 0 for a model that has no OPT file.
 * It then gets the default settings. The search runs on `gpu` or on `jobs`
 * threads, as in interior_find. */
InteriorResult interior_find_glb(const uint8_t* bytes, size_t size, const InteriorSettings* settings,
								 const char* name, uint64_t geometry_hash, int jobs, AeronEmissiveLightGpu* gpu,
								 Interior* interior, InteriorEntry* entry);

/* Loads a cooked GLB and looks up its settings like interior_find_glb, but
 * doesn't search. Returns false when the model doesn't load. */
bool interior_entry_glb(const uint8_t* bytes, size_t size, const InteriorSettings* settings, const char* name,
						uint64_t geometry_hash, InteriorEntry* entry);

/* Returns INTERIOR_* bits for the problems of a found interior. A box from
 * the settings file or from the model's bounds has no problems. */
uint32_t interior_problems(const Interior* interior);

#endif
