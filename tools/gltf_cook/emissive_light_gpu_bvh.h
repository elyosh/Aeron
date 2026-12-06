#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BVH_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_GPU_BVH_H

/* The BVH of the shadow rays of the emissive light bake on the GPU. It is
 * binary, with the splits of the surface area heuristic (SAH) and leaves of
 * at most EMISSIVE_GPU_BVH_LEAF triangles. The two children of a node are
 * next to each other. The shadow rays on the GPU are about twice as fast as
 * with the render BVH, which splits at the median and has larger leaves. */

#include <stdbool.h>
#include <stdint.h>

#define EMISSIVE_GPU_BVH_LEAF 4u
/* The tree is at most this deep, so that the walk's stack of 64 nodes
 * can't overflow. Leaves at this depth can have more triangles. */
#define EMISSIVE_GPU_BVH_DEPTH 60u

/* 2 float4: the box's min and the first child or triangle, then its max and
 * its triangle count, 0 for an inner node. */
typedef struct EmissiveGpuBvhNode {
	float min[3];
	uint32_t first;
	float max[3];
	uint32_t count;
} EmissiveGpuBvhNode;

typedef struct EmissiveGpuBvh {
	EmissiveGpuBvhNode* nodes; /* the root first */
	uint32_t node_count;
	uint32_t* order; /* the primitives in the order of the leaves */
	uint32_t count;
} EmissiveGpuBvh;

/* Builds a BVH over `count` primitives with boxes `boxes` (min, then max).
 * Returns false when out of memory. */
bool emissive_gpu_bvh_build(const float* boxes, uint32_t count, EmissiveGpuBvh* out);
void emissive_gpu_bvh_free(EmissiveGpuBvh* bvh);

#endif
