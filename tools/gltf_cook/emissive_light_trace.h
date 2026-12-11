#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_TRACE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_TRACE_H

/* Rays against a model's render triangles, for the emissive light bake.
 *
 * Rays go through blended materials, which include glass and transparent
 * screens, and through masked materials where the base colour's alpha is
 * under alphaCutoff. A triangle can be on an optional part: a part that a
 * profile can hide. Each query says which optional parts are shown.
 *
 * A tracer is read-only once made, so any number of threads can query it. */

#include "aeron/collision/face_bvh.h"
#include "aeron/scene/gltf_mesh.h"

#include <stdbool.h>
#include <stdint.h>

/* The part slot of a triangle that isn't on an optional part. */
#define EMISSIVE_TRACE_NO_PART 0xFFu
#define EMISSIVE_TRACE_MAX_PARTS 32u
/* The `triangle` of a ray that hits nothing. */
#define EMISSIVE_TRACE_NO_HIT 0xFFFFFFFFu

/* A hit: the triangle (its index in the model's level-0 index list, divided
 * by 3), the distance in multiples of the ray's direction, and the weights
 * of the triangle's second and third corners at the hit. */
typedef struct EmissiveHit {
	uint32_t triangle;
	float distance;
	float u, v;
} EmissiveHit;

typedef struct EmissiveTracer EmissiveTracer;

/* Makes a tracer over the model's level-0 triangles. `bvh` is a render BVH
 * over them; the tracer keeps its own copy. `parts` gives each triangle's
 * optional part slot, below EMISSIVE_TRACE_MAX_PARTS, or
 * EMISSIVE_TRACE_NO_PART. It may be NULL when no part is optional. Returns
 * NULL when out of memory or when the tree is deeper than the tracer
 * supports, with a message in the tool log. */
EmissiveTracer* emissive_trace_create(const AeronGltfModel* model, const AeronFaceBvh* bvh,
									  const uint8_t* parts);
/* Like emissive_trace_create, but every triangle stops rays, including
 * blended and masked ones, and no part is optional. The interior search uses
 * it (interior.h), because glass and grates are walls of an interior, even
 * though light goes through them. */
EmissiveTracer* emissive_trace_create_solid(const AeronGltfModel* model, const AeronFaceBvh* bvh);
void emissive_trace_free(EmissiveTracer* tracer);
/* The highest part slot of a triangle plus one, or 0 when no triangle is on an
 * optional part. */
uint32_t emissive_trace_part_count(const EmissiveTracer* tracer);

/* The closest hit at a distance in (0, max_distance). The triangles of the
 * optional parts that aren't in `shown_parts` (bit p for slot p) are
 * skipped. Of two hits at the same distance, the one with the lower triangle
 * index wins. Returns false when the ray hits nothing. */
bool emissive_trace_closest(const EmissiveTracer* tracer, const float origin[3], const float direction[3],
							float max_distance, uint32_t shown_parts, EmissiveHit* hit);

/* The leaves of the BVH that meet a box, for many short rays inside it. */
#define EMISSIVE_NEARBY_LEAVES 48u

typedef struct EmissiveNearby {
	uint32_t leaves[EMISSIVE_NEARBY_LEAVES];
	uint32_t count;
	bool all; /* the box meets too many leaves: rays go through the whole BVH */
} EmissiveNearby;

/* Finds the leaves that meet the box. */
void emissive_trace_nearby(const EmissiveTracer* tracer, const float min[3], const float max[3],
						   EmissiveNearby* nearby);

/* emissive_trace_closest for a ray that stays inside the box of `nearby`,
 * found from the box's leaves alone. When two triangles are hit at the same
 * distance, within rounding, it can give the other one. */
bool emissive_trace_closest_nearby(const EmissiveTracer* tracer, const EmissiveNearby* nearby,
								   const float origin[3], const float direction[3], float max_distance,
								   uint32_t shown_parts, EmissiveHit* hit);

/* The triangles that the bake's rays meet on the GPU, in the layout of
 * shaders/emissive_light_trace.hlsli, as float4s: the nodes of a BVH over
 * them (emissive_light_gpu_bvh.h), 2 each; the triangles, 3 each; the
 * masked triangles' materials, 4 each; then the alpha of the masked
 * materials' pages, 16 bytes per float4. The triangles that rays go through
 * are left out. */
/* Set in a triangle's flags when its front face is on the side that ac x ab
 * points to. */
#define EMISSIVE_TRACE_GPU_FLIPPED 0x10000u

typedef struct EmissiveTraceGpuScene {
	float* data;
	uint64_t size; /* float4s */
	uint32_t tris_at, masked_at, alpha_at;
} EmissiveTraceGpuScene;

/* Fills the scene. Returns false when out of memory. Free its data with
 * free(). */
bool emissive_trace_gpu_scene(const EmissiveTracer* tracer, EmissiveTraceGpuScene* out);

/* The query of the sight test. `hit` is the closest hit on a triangle that
 * isn't on an optional part. part_hits[p], for each slot p, is the closest
 * hit on part p before `hit`: the part's first hit if it were the only
 * optional part shown. A missing hit has EMISSIVE_TRACE_NO_HIT. */
void emissive_trace_sight(const EmissiveTracer* tracer, const float origin[3], const float direction[3],
						  EmissiveHit* hit, EmissiveHit part_hits[EMISSIVE_TRACE_MAX_PARTS]);

#endif
