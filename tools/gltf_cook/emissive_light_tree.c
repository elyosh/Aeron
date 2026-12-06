#include "emissive_light_tree.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* A leaf holds at most this many points. The walk picks among them by the
 * light that each one gives the receiver. */
#define LEAF_POINTS 8u
/* When a node is split, its points' normals count as positions this many
 * metres apart per unit. So a node smaller than about twice this size is
 * split by the way its points face, such as a button's top from its
 * sides. */
#define NORMAL_SCALE 0.02f
/* The estimate of an emitter's light sums its nodes this many levels below
 * the root: at most 16 nodes. */
#define ESTIMATE_DEPTH 4

/* A cut holds the nodes at ESTIMATE_DEPTH and the points of the leaves at
 * that depth or above: at most LEAF_POINTS per node at that depth. */
_Static_assert(EMISSIVE_CUT_SIZE >= (1u << ESTIMATE_DEPTH) * LEAF_POINTS, "EMISSIVE_CUT_SIZE is too small");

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
		node->sin_spread = 0.0f;
		return;
	}
	for (int a = 0; a < 3; ++a)
		node->axis[a] = sum[a] / length;
	node->cos_spread = 1.0f;
	for (uint32_t i = 0; i < count; ++i)
		node->cos_spread = fminf(node->cos_spread, dot3(emitters->points[points[i]].normal, node->axis));
	node->sin_spread = sqrtf(fmaxf(0.0f, 1.0f - node->cos_spread * node->cos_spread));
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

/* ---- The walk ------------------------------------------------------------ */

static float sin_from_cos(float c) { return sqrtf(fmaxf(0.0f, 1.0f - c * c)); }

/* Returns how much light a node can give the receiver at `p` with normal
 * `n`: its weight, over the squared distance to its centre (at least its
 * radius, squared, and floor_squared), times bounds of the cosines at both
 * ends. The bounds are 0 only when every point of the node faces away from
 * the receiver, or is behind it.
 *
 * b is the half-angle of the cone of directions from the receiver to the
 * node's sphere. A cosine bound is cos(max(0, angle - b)): 1 when the angle
 * is at most b, which skips the sines. */
static float node_importance(const EmissiveTreeNode* node, const float p[3], const float n[3],
							 float floor_squared) {
	float w[3] = { p[0] - node->centre[0], p[1] - node->centre[1], p[2] - node->centre[2] };
	const float d2 = dot3(w, w);
	const float radius_squared = node->radius * node->radius;
	const float distance_squared = fmaxf(fmaxf(d2, radius_squared), floor_squared);
	if (!(d2 > radius_squared))
		/* The receiver is inside the node's sphere: any direction is possible. */
		return node->weight / distance_squared;
	const float inverse = 1.0f / sqrtf(d2);
	for (int a = 0; a < 3; ++a)
		w[a] *= inverse;
	const float sin_b = node->radius * inverse, cos_b = sin_from_cos(sin_b);
	float emitted = 1.0f;
	if (node->cos_spread > -1.0f) {
		/* x is the smallest angle between a normal of the node and the
		 * direction to the receiver: max(0, w - spread). */
		const float cos_w = dot3(node->axis, w);
		if (!(cos_w > node->cos_spread)) {
			const float sin_w = sin_from_cos(cos_w);
			const float cos_x = cos_w * node->cos_spread + sin_w * node->sin_spread;
			const float sin_x = sin_w * node->cos_spread - cos_w * node->sin_spread;
			emitted = cos_x > cos_b ? 1.0f : cos_x * cos_b + sin_x * sin_b;
			if (!(emitted > 0.0f))
				return 0.0f;
		}
	}
	/* The angle between the receiver's normal and the direction to the
	 * node's centre. */
	const float cos_i = -dot3(n, w);
	float received = 1.0f;
	if (!(cos_i > cos_b)) {
		received = cos_i * cos_b + sin_from_cos(cos_i) * sin_b;
		if (!(received > 0.0f))
			return 0.0f;
	}
	return node->weight * emitted * received / distance_squared;
}

/* Returns the light that point x gives the receiver, without what may be in
 * the way, up to a constant: the same terms as the direct light's
 * transfer. */
static float point_importance(const EmissivePoint* x, const float p[3], const float n[3],
							  float floor_squared) {
	float w[3] = { x->pos[0] - p[0], x->pos[1] - p[1], x->pos[2] - p[2] };
	const float d2 = dot3(w, w);
	if (!(d2 > 0.0f))
		return 0.0f;
	const float d = sqrtf(d2);
	for (int a = 0; a < 3; ++a)
		w[a] /= d;
	float cos_x = -dot3(w, x->normal);
	cos_x = x->two_sided ? fabsf(cos_x) : cos_x;
	const float cos_r = dot3(w, n);
	if (!(cos_x > 0.0f) || !(cos_r > 0.0f))
		return 0.0f;
	return x->weight * cos_x * cos_r / fmaxf(d2, floor_squared);
}

float emissive_tree_importance(const EmissiveEmitters* emitters, uint32_t e, const float p[3],
							   const float n[3], float floor_squared) {
	if (!(emitters->emitters[e].weight > 0.0f))
		return 0.0f;
	return node_importance(&emitters->tree_nodes[emitters->emitters[e].tree_root], p, n, floor_squared);
}

float emissive_tree_estimate(const EmissiveEmitters* emitters, uint32_t e, const float p[3], const float n[3],
							 float floor_squared, EmissiveCut* cut) {
	cut->count = 0;
	cut->total = 0.0f;
	if (!(emitters->emitters[e].weight > 0.0f))
		return 0.0f;
	const EmissiveTreeNode* nodes = emitters->tree_nodes;
	uint32_t stack[2 * ESTIMATE_DEPTH + 2];
	int depth_of[2 * ESTIMATE_DEPTH + 2];
	int top = 0;
	stack[top] = emitters->emitters[e].tree_root;
	depth_of[top++] = 0;
	while (top) {
		--top;
		const EmissiveTreeNode* node = &nodes[stack[top]];
		const int depth = depth_of[top];
		if (node->count) {
			for (uint32_t i = 0; i < node->count; ++i) {
				const uint32_t point = emitters->tree_points[node->first + i];
				const float importance = point_importance(&emitters->points[point], p, n, floor_squared);
				if (importance > 0.0f) {
					cut->index[cut->count] = point | EMISSIVE_CUT_POINT;
					cut->importance[cut->count++] = importance;
					cut->total += importance;
				}
			}
		} else if (depth == ESTIMATE_DEPTH) {
			const float importance = node_importance(node, p, n, floor_squared);
			if (importance > 0.0f) {
				cut->index[cut->count] = stack[top];
				cut->importance[cut->count++] = importance;
				cut->total += importance;
			}
		} else {
			stack[top] = node->first;
			depth_of[top++] = depth + 1;
			stack[top] = node->first + 1;
			depth_of[top++] = depth + 1;
		}
	}
	return cut->total;
}

/* Rounding can push a u to 1. */
static double below_one(double u) { return u < 1.0 ? u : nextafter(1.0, 0.0); }

/* Walks the `count` samples down from node `index` together. Sample i has
 * value u[i], in increasing order, and was given the node with chance
 * chance[i]. At each node, the samples take each child in proportion to the
 * light that it can give the receiver: those whose u is below the left
 * child's share go left. So the samples that reach a node share the
 * importance of its children, and each sample's u stays in [0, 1) and in
 * order. At a leaf, each sample picks a point in proportion to its light.
 * Fills points[i] (NULL when no point can light the receiver) and
 * factors[i], 1 / the chance of picking the point. */
static void walk(const EmissiveEmitters* emitters, uint32_t index, const float p[3], const float n[3],
				 float floor_squared, uint32_t count, double* u, double* chance, const EmissivePoint** points,
				 float* factors) {
	const EmissiveTreeNode* nodes = emitters->tree_nodes;
	while (count && nodes[index].count == 0) {
		const uint32_t child = nodes[index].first;
		const double a = node_importance(&nodes[child], p, n, floor_squared);
		const double b = node_importance(&nodes[child + 1], p, n, floor_squared);
		if (!(a + b > 0.0)) {
			for (uint32_t i = 0; i < count; ++i)
				points[i] = NULL;
			return;
		}
		const double left = a / (a + b);
		uint32_t split = 0;
		while (split < count && u[split] < left)
			++split;
		for (uint32_t i = 0; i < split; ++i) {
			u[i] = below_one(u[i] / left);
			chance[i] *= left;
		}
		for (uint32_t i = split; i < count; ++i) {
			u[i] = below_one((u[i] - left) / (1.0 - left));
			chance[i] *= 1.0 - left;
		}
		/* The left samples go down here; the right ones continue. */
		walk(emitters, child, p, n, floor_squared, split, u, chance, points, factors);
		index = child + 1;
		count -= split;
		u += split;
		chance += split;
		points += split;
		factors += split;
	}
	if (!count)
		return;
	const EmissiveTreeNode* leaf = &nodes[index];
	float importance[LEAF_POINTS];
	double total = 0.0;
	for (uint32_t i = 0; i < leaf->count; ++i) {
		importance[i] =
			point_importance(&emitters->points[emitters->tree_points[leaf->first + i]], p, n, floor_squared);
		total += importance[i];
	}
	for (uint32_t s = 0; s < count; ++s) {
		points[s] = NULL;
		if (!(total > 0.0))
			continue;
		double target = u[s] * total;
		uint32_t i = 0;
		while (i + 1 < leaf->count && (importance[i] <= 0.0f || target >= importance[i])) {
			target -= importance[i];
			++i;
		}
		if (!(importance[i] > 0.0f))
			continue;
		factors[s] = (float)(total / (chance[s] * importance[i]));
		points[s] = &emitters->points[emitters->tree_points[leaf->first + i]];
	}
}

void emissive_tree_pick_cut(const EmissiveEmitters* emitters, const EmissiveCut* cut, const float p[3],
							const float n[3], float floor_squared, uint32_t count, double* u, double* chance,
							const EmissivePoint** points, float* factors) {
	uint32_t s = 0;
	while (s < count) {
		points[s] = NULL;
		if (!cut->count) {
			++s;
			continue;
		}
		double target = u[s] * cut->total;
		uint32_t i = 0;
		while (i + 1 < cut->count && target >= cut->importance[i]) {
			target -= cut->importance[i];
			++i;
		}
		chance[s] = (double)cut->importance[i] / cut->total;
		if (cut->index[i] & EMISSIVE_CUT_POINT) {
			factors[s] = (float)(1.0 / chance[s]);
			points[s] = &emitters->points[cut->index[i] & ~EMISSIVE_CUT_POINT];
			++s;
			continue;
		}
		/* The next samples that pick the same node walk down with this one. */
		const uint32_t first = s;
		u[s] = target / cut->importance[i];
		u[s] = u[s] < 0.0 ? 0.0 : below_one(u[s]);
		for (++s; s < count; ++s) {
			double next = u[s] * cut->total;
			uint32_t j = 0;
			while (j + 1 < cut->count && next >= cut->importance[j]) {
				next -= cut->importance[j];
				++j;
			}
			if (j != i)
				break;
			chance[s] = (double)cut->importance[i] / cut->total;
			u[s] = next / cut->importance[i];
			u[s] = u[s] < 0.0 ? 0.0 : below_one(u[s]);
		}
		walk(emitters, cut->index[i], p, n, floor_squared, s - first, u + first, chance + first,
			 points + first, factors + first);
	}
}
