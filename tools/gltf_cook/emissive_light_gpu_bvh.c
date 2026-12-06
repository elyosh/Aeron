#include "emissive_light_gpu_bvh.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* The centroids of a node's primitives are put in this many bins along
 * each axis, and the SAH tries a split between each two bins. */
#define BINS 32
/* The SAH's costs of a step down the tree and of a triangle test, the
 * same as in the prototype on Embree's builder. */
#define TRAVERSAL_COST 1.0f
#define TRIANGLE_COST 1.0f

typedef struct Box {
	float min[3], max[3];
} Box;

static Box empty_box(void) {
	return (Box) { { INFINITY, INFINITY, INFINITY }, { -INFINITY, -INFINITY, -INFINITY } };
}

static void grow_box(Box* box, const float min[3], const float max[3]) {
	for (int i = 0; i < 3; ++i) {
		box->min[i] = fminf(box->min[i], min[i]);
		box->max[i] = fmaxf(box->max[i], max[i]);
	}
}

/* Half the box's surface area. */
static float half_area(const Box* box) {
	const float x = box->max[0] - box->min[0], y = box->max[1] - box->min[1], z = box->max[2] - box->min[2];
	return x < 0.0f ? 0.0f : x * y + y * z + z * x;
}

typedef struct Task {
	uint32_t node, begin, end, depth;
} Task;

typedef struct Builder {
	const float* boxes;
	float* centroids;
	uint32_t* order;
	EmissiveGpuBvhNode* nodes;
	uint32_t node_count;
} Builder;

static void set_leaf(Builder* b, const Task* task) {
	b->nodes[task->node].first = task->begin;
	b->nodes[task->node].count = task->end - task->begin;
}

/* Splits the task's primitives, or makes it a leaf. Returns the split
 * point, or the task's end for a leaf. */
static uint32_t split_task(Builder* b, const Task* task) {
	const uint32_t n = task->end - task->begin;
	Box bounds = empty_box(), centres = empty_box();
	for (uint32_t i = task->begin; i < task->end; ++i) {
		const uint32_t p = b->order[i];
		grow_box(&bounds, &b->boxes[6 * (size_t)p], &b->boxes[6 * (size_t)p + 3]);
		grow_box(&centres, &b->centroids[3 * (size_t)p], &b->centroids[3 * (size_t)p]);
	}
	EmissiveGpuBvhNode* node = &b->nodes[task->node];
	memcpy(node->min, bounds.min, sizeof node->min);
	memcpy(node->max, bounds.max, sizeof node->max);
	if (n <= 1 || task->depth + 1 >= EMISSIVE_GPU_BVH_DEPTH)
		return task->end;

	/* The best split of the bins along each axis. */
	float best_cost = INFINITY;
	int best_axis = -1, best_bin = 0;
	for (int axis = 0; axis < 3; ++axis) {
		const float extent = centres.max[axis] - centres.min[axis];
		if (!(extent > 0.0f))
			continue;
		const float scale = (float)BINS * 0.9999f / extent;
		Box bins[BINS];
		uint32_t counts[BINS] = { 0 };
		for (int k = 0; k < BINS; ++k)
			bins[k] = empty_box();
		for (uint32_t i = task->begin; i < task->end; ++i) {
			const uint32_t p = b->order[i];
			int k = (int)((b->centroids[3 * (size_t)p + axis] - centres.min[axis]) * scale);
			k = k < 0 ? 0 : k >= BINS ? BINS - 1 : k;
			grow_box(&bins[k], &b->boxes[6 * (size_t)p], &b->boxes[6 * (size_t)p + 3]);
			++counts[k];
		}
		/* right_area[k] and right_count[k]: bins k and up. */
		float right_area[BINS];
		uint32_t right_count[BINS];
		Box right = empty_box();
		uint32_t right_n = 0;
		for (int k = BINS - 1; k > 0; --k) {
			grow_box(&right, bins[k].min, bins[k].max);
			right_n += counts[k];
			right_area[k] = half_area(&right);
			right_count[k] = right_n;
		}
		Box left = empty_box();
		uint32_t left_n = 0;
		for (int k = 1; k < BINS; ++k) {
			grow_box(&left, bins[k - 1].min, bins[k - 1].max);
			left_n += counts[k - 1];
			if (!left_n || !right_count[k])
				continue;
			const float cost = half_area(&left) * (float)left_n + right_area[k] * (float)right_count[k];
			if (cost < best_cost) {
				best_cost = cost;
				best_axis = axis;
				best_bin = k;
			}
		}
	}
	const float area = half_area(&bounds);
	const float split_cost = TRAVERSAL_COST + (area > 0.0f ? TRIANGLE_COST * best_cost / area : 0.0f);
	if (n <= EMISSIVE_GPU_BVH_LEAF && (best_axis < 0 || (float)n * TRIANGLE_COST <= split_cost))
		return task->end;
	if (best_axis < 0) {
		/* Every centroid is at the same point: split in the middle. */
		return task->begin + n / 2;
	}
	const float extent = centres.max[best_axis] - centres.min[best_axis];
	const float scale = (float)BINS * 0.9999f / extent;
	uint32_t i = task->begin, j = task->end;
	while (i < j) {
		const uint32_t p = b->order[i];
		int k = (int)((b->centroids[3 * (size_t)p + best_axis] - centres.min[best_axis]) * scale);
		k = k < 0 ? 0 : k >= BINS ? BINS - 1 : k;
		if (k < best_bin) {
			++i;
		} else {
			b->order[i] = b->order[--j];
			b->order[j] = p;
		}
	}
	return i;
}

bool emissive_gpu_bvh_build(const float* boxes, uint32_t count, EmissiveGpuBvh* out) {
	memset(out, 0, sizeof *out);
	Builder b = { .boxes = boxes };
	b.centroids = malloc(((size_t)count * 3 + 1) * sizeof *b.centroids);
	b.order = malloc(((size_t)count + 1) * sizeof *b.order);
	b.nodes = calloc(2 * (size_t)count + 1, sizeof *b.nodes);
	Task* tasks = malloc((2 * (size_t)EMISSIVE_GPU_BVH_DEPTH + 2) * sizeof *tasks);
	if (!b.centroids || !b.order || !b.nodes || !tasks) {
		free(b.centroids);
		free(b.order);
		free(b.nodes);
		free(tasks);
		return false;
	}
	for (uint32_t p = 0; p < count; ++p) {
		b.order[p] = p;
		for (int i = 0; i < 3; ++i)
			b.centroids[3 * (size_t)p + i] = 0.5f * (boxes[6 * (size_t)p + i] + boxes[6 * (size_t)p + 3 + i]);
	}
	/* The root. An empty tree is a root leaf with an empty box. */
	b.node_count = 1;
	b.nodes[0] =
		(EmissiveGpuBvhNode) { { INFINITY, INFINITY, INFINITY }, 0, { -INFINITY, -INFINITY, -INFINITY }, 0 };
	size_t top = 0;
	if (count)
		tasks[top++] = (Task) { 0, 0, count, 0 };
	/* Depth first, so the stack holds at most two tasks per level. */
	while (top > 0) {
		const Task task = tasks[--top];
		const uint32_t middle = split_task(&b, &task);
		if (middle == task.end) {
			set_leaf(&b, &task);
			continue;
		}
		const uint32_t left = b.node_count;
		b.node_count += 2;
		b.nodes[task.node].first = left;
		b.nodes[task.node].count = 0;
		tasks[top++] = (Task) { left + 1, middle, task.end, task.depth + 1 };
		tasks[top++] = (Task) { left, task.begin, middle, task.depth + 1 };
	}
	free(b.centroids);
	free(tasks);
	out->nodes = b.nodes;
	out->node_count = b.node_count;
	out->order = b.order;
	out->count = count;
	return true;
}

void emissive_gpu_bvh_free(EmissiveGpuBvh* bvh) {
	free(bvh->nodes);
	free(bvh->order);
	memset(bvh, 0, sizeof *bvh);
}
