#include "interior.h"

#include "cooked_glb.h"
#include "emissive_light_gpu_rays.h"
#include "emissive_light_model.h"
#include "envmap.h"
#include "tool_log.h"

#include "aeron/asset/flight_names.h"
#include "aeron/collision/face_bvh.h"
#include "aeron/time.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[interior] "

/* The voxel size, and how high above the floor point the search starts, in
 * metres. */
#define VOXEL INTERIOR_VOXEL
#define START_HEIGHT 3.0f
/* A voxel's centre can be at most this far below the floor point. */
#define BELOW_FLOOR 2.0f
/* Each voxel is tested with ESCAPE_RAYS rays. At most ESCAPE_MAX of them may
 * leave the model, and at most BACK_MAX may hit the back of a face. Outside
 * the door, a point next to the hull sees about half of the sky, and near
 * the door the counts are close to their limits. With 32 rays, rotating the
 * directions moved some bay walls by several voxels, and let the fill leak
 * out of the Super Star Destroyer bay. With 64 rays, the boxes stay within a
 * few voxels for any rotation. */
#define ESCAPE_RAYS 64
/* The rays of a voxel's test: the escape rays, then the ray straight up. */
#define CLASSIFY_RAYS (ESCAPE_RAYS + 1)
#define ESCAPE_MAX 0.35f
#define BACK_MAX 0.3f
/* A ray that hits nothing within this distance leaves the model. */
#define REACH 2000.0f
/* The door rule. The escape share of a voxel is the part of its rays that
 * leave the model. Each voxel records the highest escape share on its path
 * from the start. When that is above DOOR, the fill has gone through an
 * opening to the outside, such as a hangar door. From there, it only moves to
 * voxels whose escape share is at most DOOR_DROP lower, so it doesn't go
 * into another enclosed space. */
#define DOOR 0.25f
#define DOOR_DROP 0.05f
/* The limit for interior_problems. */
#define SPARSE_SHARE 0.25f

/* A part mask that shows every optional part. */
#define ALL_PARTS 0xFFFFFFFFu
#define NO_VOXEL 0xFFFFFFFFu

enum {
	VOXEL_CLASSIFIED = 1u << 0,
	VOXEL_OPEN = 1u << 1, /* it can be part of the interior */
	VOXEL_ACCEPTED = 1u << 2,
	VOXEL_PROCESSED = 1u << 3, /* the fill has moved on from it, so it is in the interior */
	VOXEL_COVERED = 1u << 4,   /* a ray straight up hits the model */
};

typedef struct Voxel {
	int32_t c[3];
	uint32_t state;
	float escape;
	float back;
	float peak;
} Voxel;

static const int32_t STEPS[6][3] = { { 1, 0, 0 },  { -1, 0, 0 }, { 0, 1, 0 },
									 { 0, -1, 0 }, { 0, 0, 1 },  { 0, 0, -1 } };

/* What a voxel's rays hit, counted as classify counts them. */
typedef struct RayCounts {
	uint32_t escape, back;
	bool covered;
} RayCounts;

typedef struct Search {
	const AeronGltfModel* render;
	const EmissiveTracer* tracer;
	float start[3];
	float floor_z;
	float dirs[ESCAPE_RAYS][3];

	Voxel* voxels;
	uint32_t count, capacity;
	/* Maps voxel coordinates to voxel indices, with open addressing. */
	uint32_t* table;
	uint32_t table_size; /* a power of 2 */

	/* The layer that the fill is working on, and the next one. */
	uint32_t *layer, *next;
	uint32_t layer_count, next_count, layer_capacity, next_capacity;
	/* Has one value for each layer voxel and each of the 6 steps: 1 when no
	 * face lies between the voxel and that neighbour, 0 when a face does, and
	 * 2 when the neighbour was already accepted, so it wasn't tested. */
	uint8_t* open_steps;
	uint32_t open_capacity;
	/* Voxels that still need to be classified. */
	uint32_t* todo;
	uint32_t todo_count, todo_capacity;

	/* The model on the GPU, or NULL when the rays are traced on the CPU. */
	EmissiveGpuRays* gpu_rays;
	/* EMISSIVE_GPU_NO_ROOM once the GPU has failed. */
	EmissiveGpuResult gpu_result;
	/* The steps of the layer that the GPU tests, as indices into
	 * open_steps. */
	uint32_t* tests;
	uint32_t test_count, test_capacity;
	/* The GPU's counts for each voxel of todo. */
	RayCounts* counts;
	uint32_t counts_capacity;
} Search;

static void center(const Search* s, const int32_t c[3], float p[3]) {
	for (int k = 0; k < 3; ++k)
		p[k] = s->start[k] + (float)c[k] * VOXEL;
}

static uint64_t key_hash(const int32_t c[3]) {
	uint64_t h = (uint64_t)(uint32_t)c[0] * 0x9E3779B97F4A7C15ull;
	h ^= (uint64_t)(uint32_t)c[1] * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2);
	h ^= (uint64_t)(uint32_t)c[2] * 0x165667B19E3779F9ull + (h << 6) + (h >> 2);
	return h ^ (h >> 31);
}

static bool grow_table(Search* s) {
	const uint32_t size = s->table_size ? 2 * s->table_size : 1u << 16;
	uint32_t* table = malloc((size_t)size * sizeof *table);
	if (!table)
		return false;
	memset(table, 0xFF, (size_t)size * sizeof *table);
	for (uint32_t i = 0; i < s->count; ++i) {
		uint32_t slot = (uint32_t)key_hash(s->voxels[i].c) & (size - 1);
		while (table[slot] != NO_VOXEL)
			slot = (slot + 1) & (size - 1);
		table[slot] = i;
	}
	free(s->table);
	s->table = table;
	s->table_size = size;
	return true;
}

/* Returns the index of the voxel at `c`, or NO_VOXEL when there is none. */
static uint32_t find_voxel(const Search* s, const int32_t c[3]) {
	uint32_t slot = (uint32_t)key_hash(c) & (s->table_size - 1);
	for (;;) {
		const uint32_t i = s->table[slot];
		if (i == NO_VOXEL)
			return NO_VOXEL;
		const Voxel* v = &s->voxels[i];
		if (v->c[0] == c[0] && v->c[1] == c[1] && v->c[2] == c[2])
			return i;
		slot = (slot + 1) & (s->table_size - 1);
	}
}

/* Returns the index of the voxel at `c`, and adds the voxel when it is
 * missing. Returns NO_VOXEL when memory runs out. */
static uint32_t add_voxel(Search* s, const int32_t c[3]) {
	const uint32_t found = find_voxel(s, c);
	if (found != NO_VOXEL)
		return found;
	if (2 * (s->count + 1) > s->table_size && !grow_table(s))
		return NO_VOXEL;
	if (s->count == s->capacity) {
		const uint32_t capacity = s->capacity ? 2 * s->capacity : 4096;
		Voxel* voxels = realloc(s->voxels, (size_t)capacity * sizeof *voxels);
		if (!voxels)
			return NO_VOXEL;
		s->voxels = voxels;
		s->capacity = capacity;
	}
	const uint32_t i = s->count++;
	s->voxels[i] = (Voxel) { .c = { c[0], c[1], c[2] } };
	uint32_t slot = (uint32_t)key_hash(c) & (s->table_size - 1);
	while (s->table[slot] != NO_VOXEL)
		slot = (slot + 1) & (s->table_size - 1);
	s->table[slot] = i;
	return i;
}

static bool reserve(uint32_t** array, uint32_t* capacity, uint32_t wanted) {
	if (wanted <= *capacity)
		return true;
	uint32_t size = *capacity ? *capacity : 1024;
	while (size < wanted)
		size *= 2;
	uint32_t* grown = realloc(*array, (size_t)size * sizeof *grown);
	if (!grown)
		return false;
	*array = grown;
	*capacity = size;
	return true;
}

static const float UP[3] = { 0.0f, 0.0f, 1.0f };

/* Tells whether escape ray k, which hit `triangle`, hit its back face. */
static bool hits_back(const Search* s, int k, uint32_t triangle) {
	float front[3];
	emissive_triangle_front(s->render, triangle, front);
	return front[0] * s->dirs[k][0] + front[1] * s->dirs[k][1] + front[2] * s->dirs[k][2] > 0.0f;
}

/* Sets a voxel's state from what its rays hit. */
static void classify_counts(const Search* s, Voxel* v, uint32_t escape, uint32_t back, bool covered) {
	float p[3];
	center(s, v->c, p);
	v->escape = (float)escape / ESCAPE_RAYS;
	v->back = (float)back / ESCAPE_RAYS;
	const bool open =
		p[2] >= s->floor_z - BELOW_FLOOR && v->escape <= ESCAPE_MAX && v->back <= BACK_MAX && covered;
	v->state |= VOXEL_CLASSIFIED | (open ? VOXEL_OPEN : 0u) | (covered ? VOXEL_COVERED : 0u);
}

/* Tests whether a voxel can be part of the interior. */
static void classify(const Search* s, Voxel* v) {
	float p[3];
	center(s, v->c, p);
	uint32_t escape = 0, back = 0;
	for (int k = 0; k < ESCAPE_RAYS; ++k) {
		EmissiveHit hit;
		if (!emissive_trace_closest(s->tracer, p, s->dirs[k], REACH, ALL_PARTS, &hit))
			++escape;
		else if (hits_back(s, k, hit.triangle))
			++back;
	}
	EmissiveHit hit;
	const bool covered = emissive_trace_closest(s->tracer, p, UP, REACH, ALL_PARTS, &hit);
	classify_counts(s, v, escape, back, covered);
}

static void classify_task(void* context, int index) {
	Search* s = context;
	classify(s, &s->voxels[s->todo[index]]);
}

/* Tests whether a face lies between a layer voxel and its neighbour. */
static void step_task(void* context, int index) {
	Search* s = context;
	if (s->open_steps[index] == 2)
		return;
	const Voxel* v = &s->voxels[s->layer[index / 6]];
	const int32_t* step = STEPS[index % 6];
	const float dir[3] = { (float)step[0], (float)step[1], (float)step[2] };
	float p[3];
	center(s, v->c, p);
	EmissiveHit hit;
	s->open_steps[index] = !emissive_trace_closest(s->tracer, p, dir, VOXEL, ALL_PARTS, &hit);
}

/* The GPU rays of the step tests: from a voxel's centre to its neighbour's. */
static void make_step_rays(void* context, uint64_t first, uint32_t count, EmissiveGpuRay* rays) {
	const Search* s = context;
	for (uint32_t r = 0; r < count; ++r) {
		const uint32_t index = s->tests[first + r];
		const int32_t* step = STEPS[index % 6];
		EmissiveGpuRay* ray = &rays[r];
		center(s, s->voxels[s->layer[index / 6]].c, ray->origin);
		ray->length = VOXEL;
		for (int k = 0; k < 3; ++k)
			ray->direction[k] = (float)step[k];
		ray->reserved = 0;
	}
}

static void take_step_hits(void* context, uint64_t first, uint32_t count, const EmissiveGpuHit* hits) {
	Search* s = context;
	for (uint32_t r = 0; r < count; ++r)
		s->open_steps[s->tests[first + r]] = hits[r].triangle == EMISSIVE_TRACE_NO_HIT;
}

/* The GPU rays of the voxels of todo: CLASSIFY_RAYS each. */
static void make_classify_rays(void* context, uint64_t first, uint32_t count, EmissiveGpuRay* rays) {
	const Search* s = context;
	for (uint32_t r = 0; r < count; ++r) {
		const uint64_t at = first + r;
		const int k = (int)(at % CLASSIFY_RAYS);
		EmissiveGpuRay* ray = &rays[r];
		center(s, s->voxels[s->todo[at / CLASSIFY_RAYS]].c, ray->origin);
		ray->length = REACH;
		memcpy(ray->direction, k < ESCAPE_RAYS ? s->dirs[k] : UP, sizeof ray->direction);
		ray->reserved = 0;
	}
}

static void take_classify_hits(void* context, uint64_t first, uint32_t count, const EmissiveGpuHit* hits) {
	Search* s = context;
	for (uint32_t r = 0; r < count; ++r) {
		const uint64_t at = first + r;
		const int k = (int)(at % CLASSIFY_RAYS);
		RayCounts* counts = &s->counts[at / CLASSIFY_RAYS];
		const uint32_t triangle = hits[r].triangle;
		if (k == ESCAPE_RAYS)
			counts->covered = triangle != EMISSIVE_TRACE_NO_HIT;
		else if (triangle == EMISSIVE_TRACE_NO_HIT)
			++counts->escape;
		else if (hits_back(s, k, triangle & ~EMISSIVE_GPU_HIT_BACK))
			++counts->back;
	}
}

/* Runs the step tests of the layer on the GPU. Returns false when the GPU
 * fails or memory runs out. */
static bool gpu_steps(Search* s, uint32_t steps) {
	s->test_count = 0;
	for (uint32_t i = 0; i < steps; ++i) {
		if (s->open_steps[i] == 2)
			continue;
		if (!reserve(&s->tests, &s->test_capacity, s->test_count + 1))
			return false;
		s->tests[s->test_count++] = i;
	}
	s->gpu_result = emissive_gpu_rays_trace(s->gpu_rays, s->test_count, make_step_rays, take_step_hits, s);
	return s->gpu_result == EMISSIVE_GPU_DONE;
}

/* Classifies the voxels of todo on the GPU. Returns false when the GPU
 * fails or memory runs out. */
static bool gpu_classify(Search* s) {
	if (s->todo_count > s->counts_capacity) {
		RayCounts* grown = realloc(s->counts, (size_t)s->todo_count * sizeof *grown);
		if (!grown)
			return false;
		s->counts = grown;
		s->counts_capacity = s->todo_count;
	}
	memset(s->counts, 0, (size_t)s->todo_count * sizeof *s->counts);
	s->gpu_result = emissive_gpu_rays_trace(s->gpu_rays, (uint64_t)s->todo_count * CLASSIFY_RAYS,
											make_classify_rays, take_classify_hits, s);
	if (s->gpu_result != EMISSIVE_GPU_DONE)
		return false;
	for (uint32_t i = 0; i < s->todo_count; ++i) {
		const RayCounts* c = &s->counts[i];
		classify_counts(s, &s->voxels[s->todo[i]], c->escape, c->back, c->covered);
	}
	return true;
}


/* Spreads ESCAPE_RAYS directions evenly over the sphere (a Fibonacci set). */
static void sphere_directions(float dirs[ESCAPE_RAYS][3]) {
	const double golden = 3.14159265358979323846 * (3.0 - sqrt(5.0));
	for (int i = 0; i < ESCAPE_RAYS; ++i) {
		const double z = 1.0 - 2.0 * (i + 0.5) / ESCAPE_RAYS;
		const double r = sqrt(1.0 - z * z);
		dirs[i][0] = (float)(r * cos(golden * i));
		dirs[i][1] = (float)(r * sin(golden * i));
		dirs[i][2] = (float)z;
	}
}

bool interior_hangar_floor(const AeronFlightModel* model, float floor[3]) {
	const int type = Aeron_FlightNameFind(AERON_FLIGHT_HARDPOINT_TYPES, "inside_hangar");
	for (uint32_t c = 0; c < model->component_count; ++c) {
		const AeronFlightComponent* component = &model->components[c];
		for (uint32_t h = 0; h < component->hardpoint_count; ++h) {
			const AeronFlightHardpoint* hardpoint = &component->hardpoints[h];
			if (hardpoint->type == type) {
				floor[0] = hardpoint->position.x;
				floor[1] = hardpoint->position.y;
				floor[2] = hardpoint->position.z;
				return true;
			}
		}
	}
	return false;
}

static void free_search(Search* s) {
	free(s->voxels);
	free(s->table);
	free(s->layer);
	free(s->next);
	free(s->open_steps);
	free(s->todo);
	free(s->tests);
	free(s->counts);
}

/* Fills the interior from the start voxel. It processes the layers in order,
 * and the voxels of each layer in the order they were accepted. Only the ray
 * tests run in parallel. */
static bool fill(Search* s, int jobs, Interior* interior) {
	uint32_t processed = 0;
	s->layer[0] = 0;
	s->layer_count = 1;
	s->voxels[0].state |= VOXEL_ACCEPTED;
	while (s->layer_count) {
		/* Look for faces between the layer and its neighbours. */
		const uint32_t steps = 6 * s->layer_count;
		if (steps > s->open_capacity) {
			uint8_t* grown = realloc(s->open_steps, steps);
			if (!grown)
				return false;
			s->open_steps = grown;
			s->open_capacity = steps;
		}
		for (uint32_t i = 0; i < steps; ++i) {
			const Voxel* v = &s->voxels[s->layer[i / 6]];
			const int32_t* step = STEPS[i % 6];
			const int32_t n[3] = { v->c[0] + step[0], v->c[1] + step[1], v->c[2] + step[2] };
			const uint32_t found = find_voxel(s, n);
			s->open_steps[i] = found != NO_VOXEL && (s->voxels[found].state & VOXEL_ACCEPTED) ? 2 : 0;
			if (s->open_steps[i] != 2)
				++interior->rays;
		}
		if (!s->gpu_rays)
			envmap_parallel_for((int)steps, jobs, step_task, s);
		else if (!gpu_steps(s, steps))
			return false;

		/* List the neighbours that the layer can reach. */
		s->todo_count = 0;
		for (uint32_t i = 0; i < steps; ++i) {
			if (s->open_steps[i] != 1)
				continue;
			const Voxel* v = &s->voxels[s->layer[i / 6]];
			const int32_t* step = STEPS[i % 6];
			const int32_t n[3] = { v->c[0] + step[0], v->c[1] + step[1], v->c[2] + step[2] };
			const uint32_t index = add_voxel(s, n);
			if (index == NO_VOXEL || !reserve(&s->todo, &s->todo_capacity, s->todo_count + 1))
				return false;
			if (!(s->voxels[index].state & VOXEL_CLASSIFIED)) {
				s->voxels[index].state |= VOXEL_CLASSIFIED; /* listed once */
				s->todo[s->todo_count++] = index;
			}
		}
		for (uint32_t i = 0; i < s->todo_count; ++i)
			s->voxels[s->todo[i]].state &= ~VOXEL_CLASSIFIED;
		if (!s->gpu_rays)
			envmap_parallel_for((int)s->todo_count, jobs, classify_task, s);
		else if (!gpu_classify(s))
			return false;
		interior->rays += (uint64_t)s->todo_count * (ESCAPE_RAYS + 1);

		/* Accept the neighbours, in order. */
		s->next_count = 0;
		for (uint32_t i = 0; i < s->layer_count; ++i) {
			Voxel* v = &s->voxels[s->layer[i]];
			v->state |= VOXEL_PROCESSED;
			if (++processed > INTERIOR_MAX_VOXELS) {
				interior->fill_limit = true;
				return true;
			}
			const float top = fmaxf(v->peak, v->escape);
			const int32_t c[3] = { v->c[0], v->c[1], v->c[2] };
			for (int k = 0; k < 6; ++k) {
				if (s->open_steps[6 * i + (uint32_t)k] != 1)
					continue;
				const int32_t n[3] = { c[0] + STEPS[k][0], c[1] + STEPS[k][1], c[2] + STEPS[k][2] };
				const uint32_t index = find_voxel(s, n);
				Voxel* neighbour = &s->voxels[index];
				if ((neighbour->state & VOXEL_ACCEPTED) || !(neighbour->state & VOXEL_OPEN))
					continue;
				if (top > DOOR && neighbour->escape < top - DOOR_DROP)
					continue;
				neighbour->state |= VOXEL_ACCEPTED;
				neighbour->peak = top;
				if (!reserve(&s->next, &s->next_capacity, s->next_count + 1))
					return false;
				s->next[s->next_count++] = index;
			}
		}
		uint32_t* swap = s->layer;
		s->layer = s->next;
		s->next = swap;
		const uint32_t capacity = s->layer_capacity;
		s->layer_capacity = s->next_capacity;
		s->next_capacity = capacity;
		s->layer_count = s->next_count;
	}
	return true;
}

InteriorResult interior_find(const AeronFlightModel* model, const EmissiveTracer* tracer,
							 const float floor[3], int jobs, AeronEmissiveLightGpu* gpu, Interior* interior) {
	const uint64_t begin = Aeron_NowUs();
	memset(interior, 0, sizeof *interior);
	memcpy(interior->floor, floor, sizeof interior->floor);
	interior->has_floor = true;
	Search s;
	memset(&s, 0, sizeof s);
	s.render = &model->render;
	s.tracer = tracer;
	s.start[0] = interior->floor[0];
	s.start[1] = interior->floor[1];
	s.start[2] = interior->floor[2] + START_HEIGHT;
	s.floor_z = interior->floor[2];
	sphere_directions(s.dirs);
	InteriorResult result = INTERIOR_FAILED;

	const int32_t origin[3] = { 0, 0, 0 };
	if (!grow_table(&s) || add_voxel(&s, origin) != 0 || !reserve(&s.layer, &s.layer_capacity, 1))
		goto done;
	classify(&s, &s.voxels[0]);
	interior->rays = ESCAPE_RAYS + 1;
	interior->start_escape = s.voxels[0].escape;
	interior->start_back = s.voxels[0].back;
	interior->start_covered = (s.voxels[0].state & VOXEL_COVERED) != 0;
	if (!(s.voxels[0].state & VOXEL_OPEN)) {
		result = INTERIOR_OUTSIDE;
		goto done;
	}

	EmissiveGpuScene scene = { 0 };
	if (gpu) {
		emissive_gpu_lock(gpu);
		s.gpu_result = emissive_gpu_scene_open(gpu, tracer, &scene);
		if (s.gpu_result == EMISSIVE_GPU_DONE)
			s.gpu_rays = emissive_gpu_rays_open(gpu, &scene, ALL_PARTS, &s.gpu_result);
	}
	const bool filled = (!gpu || s.gpu_rays) && fill(&s, jobs, interior);
	emissive_gpu_rays_close(s.gpu_rays);
	s.gpu_rays = NULL;
	if (gpu) {
		emissive_gpu_scene_close(gpu, &scene);
		emissive_gpu_unlock(gpu);
	}
	if (!filled)
		goto done;

	float lo[3] = { INFINITY, INFINITY, INFINITY }, hi[3] = { -INFINITY, -INFINITY, -INFINITY };
	uint32_t voxels = 0;
	for (uint32_t i = 0; i < s.count; ++i) {
		const Voxel* v = &s.voxels[i];
		if (!(v->state & VOXEL_PROCESSED))
			continue;
		++voxels;
		for (int k = 0; k < 3; ++k) {
			lo[k] = fminf(lo[k], (float)v->c[k]);
			hi[k] = fmaxf(hi[k], (float)v->c[k]);
		}
	}
	double volume = 1.0;
	for (int k = 0; k < 3; ++k) {
		interior->min[k] = s.start[k] + lo[k] * VOXEL - 0.5f * VOXEL;
		interior->max[k] = s.start[k] + hi[k] * VOXEL + 0.5f * VOXEL;
		volume *= (double)(interior->max[k] - interior->min[k]);
	}
	interior->voxels = voxels;
	interior->filled = (float)((double)voxels * VOXEL * VOXEL * VOXEL / volume);
	/* Keeps the filled voxels. */
	for (int k = 0; k < 3; ++k)
		interior->open_size[k] = (int32_t)(hi[k] - lo[k]) + 1;
	interior->open =
		calloc((size_t)interior->open_size[0] * interior->open_size[1] * interior->open_size[2] + 1, 1);
	if (!interior->open)
		goto done;
	for (uint32_t i = 0; i < s.count; ++i) {
		const Voxel* v = &s.voxels[i];
		if (v->state & VOXEL_PROCESSED) {
			const int32_t x = v->c[0] - (int32_t)lo[0], y = v->c[1] - (int32_t)lo[1],
						  z = v->c[2] - (int32_t)lo[2];
			interior->open[((size_t)z * interior->open_size[1] + y) * interior->open_size[0] + x] = 1;
		}
	}
	result = INTERIOR_FOUND;

done:
	free_search(&s);
	interior->seconds = (double)(Aeron_NowUs() - begin) / 1e6;
	if (result == INTERIOR_FAILED)
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s", s.gpu_result == EMISSIVE_GPU_NO_ROOM
														   ? "the GPU has no room for the search, or failed"
														   : "out of memory");
	return result;
}

void interior_free(Interior* interior) {
	free(interior->open);
	interior->open = NULL;
}

uint32_t interior_problems(const Interior* interior) {
	if (interior->from_settings || interior->from_bounds)
		return 0;
	uint32_t problems = interior->fill_limit ? INTERIOR_FILL_LIMIT : 0u;
	if (interior->filled < SPARSE_SHARE)
		problems |= INTERIOR_SPARSE;
	return problems;
}

/* The level-0 triangles of a loaded model. The search uses them. The other
 * levels of detail don't matter. */
static AeronFaceBvhGeometry level0_geometry(const AeronGltfModel* render) {
	const AeronFaceBvhGeometry geometry = {
		.positions = render->vertex_count ? render->vertices[0].pos : NULL,
		.position_stride = sizeof *render->vertices,
		.position_count = render->vertex_count,
		.triangles = render->indices,
		.triangle_stride = 3 * sizeof *render->indices,
		.triangle_count = render->index_count / 3,
	};
	return geometry;
}

/* Gets the bounds of the model's level-0 triangles. Returns false when the
 * model has none. */
static bool level0_bounds(const AeronGltfModel* render, float min[3], float max[3]) {
	if (render->index_count < 3)
		return false;
	for (int a = 0; a < 3; ++a) {
		min[a] = INFINITY;
		max[a] = -INFINITY;
	}
	for (uint32_t i = 0; i < render->index_count; ++i) {
		const float* p = render->vertices[render->indices[i]].pos;
		for (int a = 0; a < 3; ++a) {
			min[a] = fminf(min[a], p[a]);
			max[a] = fmaxf(max[a], p[a]);
		}
	}
	return true;
}

bool interior_entry_glb(const uint8_t* bytes, size_t size, const InteriorSettings* settings, const char* name,
						uint64_t geometry_hash, InteriorEntry* entry) {
	AeronFlightModel model;
	interior_settings_entry(NULL, name, 0, entry);
	if (!glb_load_uncooked(bytes, size, &model)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the model doesn't load");
		return false;
	}
	Aeron_FlightModelFree(&model);
	interior_settings_entry(settings, name, geometry_hash, entry);
	return true;
}

InteriorResult interior_find_glb(const uint8_t* bytes, size_t size, const InteriorSettings* settings,
								 const char* name, uint64_t geometry_hash, int jobs, AeronEmissiveLightGpu* gpu,
								 Interior* interior, InteriorEntry* entry) {
	AeronFlightModel model;
	AeronFaceBvh* bvh = NULL;
	EmissiveTracer* tracer = NULL;
	InteriorResult result = INTERIOR_FAILED;
	memset(interior, 0, sizeof *interior);
	interior_settings_entry(NULL, name, 0, entry);
	if (!glb_load_uncooked(bytes, size, &model)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the model doesn't load");
		return INTERIOR_FAILED;
	}
	const AeronGltfModel* render = &model.render;
	const AeronFaceBvhGeometry geometry = level0_geometry(render);
	interior_settings_entry(settings, name, geometry_hash, entry);
	if (!entry->bake) {
		result = INTERIOR_NOT_BAKED;
		goto done;
	}
	if (entry->tunnel) {
		/* A tunnel is closed all around its axis, so its interior is the
		 * whole model. */
		if (entry->has_box) {
			memcpy(interior->min, entry->box_min, sizeof interior->min);
			memcpy(interior->max, entry->box_max, sizeof interior->max);
			interior->from_settings = true;
		} else if (level0_bounds(render, interior->min, interior->max)) {
			interior->from_bounds = true;
		} else {
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the model has no triangles");
			goto done;
		}
		result = INTERIOR_FOUND;
		goto done;
	}
	if (!interior_hangar_floor(&model, interior->floor)) {
		result = INTERIOR_NO_START;
		goto done;
	}
	interior->has_floor = true;
	if (entry->has_box) {
		memcpy(interior->min, entry->box_min, sizeof interior->min);
		memcpy(interior->max, entry->box_max, sizeof interior->max);
		interior->from_settings = true;
		result = INTERIOR_FOUND;
		goto done;
	}
	if (render->index_count < 3) {
		result = INTERIOR_OUTSIDE;
		goto done;
	}
	char error[256];
	if (!model.has_render_data ||
		!AeronFaceBvh_LoadCookedBoxes(model.render_data, model.render_data_size, model.render_mesh_hash,
									  &geometry, &bvh, error, sizeof error))
		bvh = AeronFaceBvh_BuildBoxes(&geometry);
	if (!bvh) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "can't build the render BVH");
		goto done;
	}
	tracer = emissive_trace_create_solid(render, bvh);
	if (!tracer)
		goto done;
	float floor[3];
	memcpy(floor, interior->floor, sizeof floor);
	result = interior_find(&model, tracer, floor, jobs, gpu, interior);

done:
	emissive_trace_free(tracer);
	AeronFaceBvh_Free(bvh);
	Aeron_FlightModelFree(&model);
	return result;
}
