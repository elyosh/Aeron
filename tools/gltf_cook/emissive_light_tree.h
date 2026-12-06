#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_TREE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_TREE_H

/* The light trees of the emissive light bake. Each emitter gets a binary tree
 * over its points. Each node holds the box of its points, the cone of their
 * normals and their total weight. To pick a point for a texel, the direct
 * light walks down the tree and takes each child in proportion to the light
 * that it can give the texel. So most samples go to the points close to the
 * texel and facing it, and none to the points that face away from it. This
 * follows Conty and Kulla, "Importance Sampling of Many Lights with Adaptive
 * Tree Splitting" (2018). */

#include "emissive_light_emitters.h"

#include <stdbool.h>
#include <stdint.h>

/* Builds the tree of every emitter. Returns false when out of memory. */
bool emissive_tree_build(EmissiveEmitters* emitters);

/* Returns how much light emitter e can give a receiver at `p` with normal
 * `n`, up to a constant. It is 0 only when none of the emitter's points can
 * light the receiver. */
float emissive_tree_importance(const EmissiveEmitters* emitters, uint32_t e, const float p[3],
							   const float n[3], float floor_squared);

/* The nodes of an emitter's tree a few levels below its root, and the
 * points of the leaves above them, that can light one receiver, with their
 * importance there. A walk can start from them instead of from the root. */
#define EMISSIVE_CUT_SIZE 128u
/* Set in an index of a cut that is a point. */
#define EMISSIVE_CUT_POINT 0x80000000u

typedef struct EmissiveCut {
	uint32_t count;
	float total;                       /* the sum of `importance` */
	uint32_t index[EMISSIVE_CUT_SIZE]; /* a node, or a point with EMISSIVE_CUT_POINT */
	float importance[EMISSIVE_CUT_SIZE];
} EmissiveCut;

/* Returns an estimate of the light that emitter e gives a receiver at `p`
 * with normal `n`, up to the same constant as emissive_tree_importance: the
 * sum of the importance of the nodes and points in `cut`, which it fills. It
 * is closer to the light than the importance, and also 0 only when no point
 * can light the receiver. */
float emissive_tree_estimate(const EmissiveEmitters* emitters, uint32_t e, const float p[3], const float n[3],
							 float floor_squared, EmissiveCut* cut);

/* Picks `count` points of an emitter for a receiver at `p` with normal `n`,
 * starting from a cut that emissive_tree_estimate filled for the same
 * receiver. The receiver's squared distances count as at least
 * `floor_squared`. Each value of `u`, in [0, 1) and in increasing order,
 * drives one pick: it takes the cut's nodes and points, then each node's
 * children, in proportion to the light that they can give the receiver.
 * The picks that reach the same node share its children's importance.
 * points[i] receives the point of u[i], or NULL when no point can light the
 * receiver, and factors[i] 1 / the chance of picking it. `u` and `chance`
 * are work space: u is overwritten. */
void emissive_tree_pick_cut(const EmissiveEmitters* emitters, const EmissiveCut* cut, const float p[3],
							const float n[3], float floor_squared, uint32_t count, double* u, double* chance,
							const EmissivePoint** points, float* factors);

#endif
