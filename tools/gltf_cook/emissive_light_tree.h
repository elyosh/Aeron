#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_TREE_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_TREE_H

/* The light trees of the emissive light bake. Each emitter gets a binary tree
 * over its points. Each node holds the box of its points, the cone of their
 * normals and their total weight. To pick a point for a texel, the light
 * step on the GPU walks down the tree and takes each child in proportion to
 * the light that it can give the texel. So most samples go to the points
 * close to the texel and facing it, and none to the points that face away
 * from it. This
 * follows Conty and Kulla, "Importance Sampling of Many Lights with Adaptive
 * Tree Splitting" (2018). */

#include "emissive_light_emitters.h"

#include <stdbool.h>
#include <stdint.h>

/* Builds the tree of every emitter. Returns false when out of memory. */
bool emissive_tree_build(EmissiveEmitters* emitters);

#endif
