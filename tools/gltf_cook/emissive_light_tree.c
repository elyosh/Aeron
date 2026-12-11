#include "emissive_light_tree.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* A leaf holds at most this many points. The light step picks among them
 * by the light that each one gives the receiver
 * (shaders/emissive_light_sample.comp.hlsl). */
#define LEAF_POINTS 8u
/* When a node is split, its points' normals count as positions this many
 * metres apart per unit. So a node smaller than about twice this size is
 * split by the way its points face, such as a button's top from its
 * sides. */
#define NORMAL_SCALE 0.02f
static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* The value that the nodes are split on: the position on axes 0 to 2, the
 * scaled normal on axes 3 to 5. */
static float split_key(const EmissivePoint* point, int axis) {
	return axis < 3 ? point->pos[axis] : NORMAL_SCALE * point->normal[axis - 3];
}

/* Sets the box, the normal cone and the weight of `node` from its points. */
static void bound_node(const EmissiveEmitters* emitters, EmissiveTreeNode* node, const uint32_t* points,
					   uint32_t count) {
	float sum[3] = { 0.0f, 0.0f, 0.0f };
	bool two_sided = false;
	node->weight = 0.0f;
	for (int a = 0; a < 3; ++a) {
		node->min[a] = INFINITY;
		node->max[a] = -INFINITY;
	}
	for (uint32_t i = 0; i < count; ++i) {
		const EmissivePoint* point = &emitters->points[points[i]];
		node->weight += point->weight;
		two_sided |= point->two_sided != 0;
		for (int a = 0; a < 3; ++a) {
			node->min[a] = fminf(node->min[a], point->pos[a]);
			node->max[a] = fmaxf(node->max[a], point->pos[a]);
			sum[a] += point->normal[a];
		}
	}
	float radius_squared = 0.0f;
	for (int a = 0; a < 3; ++a) {
		const float half = 0.5f * (node->max[a] - node->min[a]);
		node->centre[a] = node->min[a] + half;
		radius_squared += half * half;
	}
	node->radius = sqrtf(radius_squared);
	const float length = sqrtf(dot3(sum, sum));
	if (two_sided || !(length > 1e-6f)) {
		/* Light can leave in any direction. */
		node->axis[0] = 0.0f;
		node->axis[1] = 0.0f;
		node->axis[2] = 1.0f;
		node->cos_spread = -1.0f;
		node->axis_min = 0.0f;
		return;
	}
	for (int a = 0; a < 3; ++a)
		node->axis[a] = sum[a] / length;
	node->cos_spread = 1.0f;
	node->axis_min = INFINITY;
	for (uint32_t i = 0; i < count; ++i) {
		const EmissivePoint* point = &emitters->points[points[i]];
		const float offset[3] = { point->pos[0] - node->centre[0], point->pos[1] - node->centre[1],
								  point->pos[2] - node->centre[2] };
		node->cos_spread = fminf(node->cos_spread, dot3(point->normal, node->axis));
		node->axis_min = fminf(node->axis_min, dot3(offset, node->axis));
	}
}

typedef struct Builder {
	EmissiveEmitters* emitters;
	uint32_t capacity;
} Builder;

static bool add_nodes(Builder* b, uint32_t count, uint32_t* first) {
	EmissiveEmitters* emitters = b->emitters;
	if (emitters->tree_node_count + count > b->capacity) {
		uint32_t capacity = b->capacity ? b->capacity : 1024;
		while (emitters->tree_node_count + count > capacity)
			capacity *= 2;
		EmissiveTreeNode* grown = realloc(emitters->tree_nodes, capacity * sizeof *grown);
		if (!grown)
			return false;
		emitters->tree_nodes = grown;
		b->capacity = capacity;
	}
	*first = emitters->tree_node_count;
	emitters->tree_node_count += count;
	return true;
}

/* Builds node `index` over tree_points[first, first + count): a leaf, or two
 * children split at the middle of the largest extent of the points'
 * positions and scaled normals. */
static bool build_node(Builder* b, uint32_t index, uint32_t first, uint32_t count) {
	EmissiveEmitters* emitters = b->emitters;
	uint32_t* points = &emitters->tree_points[first];
	bound_node(emitters, &emitters->tree_nodes[index], points, count);
	if (count <= LEAF_POINTS) {
		emitters->tree_nodes[index].first = first;
		emitters->tree_nodes[index].count = count;
		return true;
	}
	float lo[6], hi[6];
	for (int a = 0; a < 6; ++a) {
		lo[a] = INFINITY;
		hi[a] = -INFINITY;
	}
	for (uint32_t i = 0; i < count; ++i)
		for (int a = 0; a < 6; ++a) {
			const float key = split_key(&emitters->points[points[i]], a);
			lo[a] = fminf(lo[a], key);
			hi[a] = fmaxf(hi[a], key);
		}
	int axis = 0;
	for (int a = 1; a < 6; ++a)
		if (hi[a] - lo[a] > hi[axis] - lo[axis])
			axis = a;
	const float middle = 0.5f * (lo[axis] + hi[axis]);
	uint32_t left = 0;
	for (uint32_t i = 0; i < count; ++i)
		if (split_key(&emitters->points[points[i]], axis) < middle) {
			const uint32_t swap = points[i];
			points[i] = points[left];
			points[left++] = swap;
		}
	/* Points that are all at one place, or a split that rounding left
	 * empty, are split in half. */
	if (left == 0 || left == count)
		left = count / 2;
	uint32_t children;
	if (!add_nodes(b, 2, &children))
		return false;
	emitters->tree_nodes[index].first = children;
	emitters->tree_nodes[index].count = 0;
	return build_node(b, children, first, left) && build_node(b, children + 1, first + left, count - left);
}

bool emissive_tree_build(EmissiveEmitters* emitters) {
	Builder b = { .emitters = emitters };
	emitters->tree_points = malloc(((size_t)emitters->point_count + 1) * sizeof *emitters->tree_points);
	if (!emitters->tree_points)
		return false;
	for (uint32_t k = 0; k < emitters->point_count; ++k)
		emitters->tree_points[k] = k;
	for (uint32_t e = 0; e < emitters->count; ++e) {
		EmissiveEmitter* emitter = &emitters->emitters[e];
		const EmissiveCell* first_cell = &emitters->cells[emitter->cell_first];
		const EmissiveCell* last_cell = &emitters->cells[emitter->cell_first + emitter->cell_count - 1];
		const uint32_t first = emitter->cell_count ? first_cell->point_first : 0;
		const uint32_t count =
			emitter->cell_count ? last_cell->point_first + last_cell->point_count - first : 0;
		if (!add_nodes(&b, 1, &emitter->tree_root) || !build_node(&b, emitter->tree_root, first, count))
			return false;
	}
	return true;
}
