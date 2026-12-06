#include "emissive_light_sight.h"

#include "aeron/sync.h"
#include "envmap.h"
#include "tool_log.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define EYE_RAYS 1000000u
#define HEAD_RAYS 200000u
#define CHUNK_RAYS 8192u
#define MAX_HEADS 15u
/* The triangles per chunk of aimed rays. */
#define AIM_CHUNK 1024u
/* The points of a triangle that aimed rays go to, as weights of its
 * corners: its centre, and a point near each corner. */
#define AIM_POINTS 4u
static const float aim_weights[AIM_POINTS][3] = {
	{ 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f },
	{ 4.0f / 6.0f, 1.0f / 6.0f, 1.0f / 6.0f },
	{ 1.0f / 6.0f, 4.0f / 6.0f, 1.0f / 6.0f },
	{ 1.0f / 6.0f, 1.0f / 6.0f, 4.0f / 6.0f },
};

typedef struct SightJob {
	const AeronGltfModel* model;
	const EmissiveTracer* tracer;
	const float* normals; /* per triangle: the sum of its vertex normals */
	float heads[MAX_HEADS][3];
	uint32_t head_count;
	/* The first chunk of rays of each head, and the chunk count. */
	uint32_t chunk_first[MAX_HEADS + 1];
	uint32_t part_count;
	volatile int* seen;
	/* Per chunk of the eye's rays: the rays whose first hit, with every part
	 * shown, is a front face. */
	uint32_t* eye_front;
} SightJob;

/* Direction i of n, spread evenly over the sphere (a Fibonacci sphere). */
static void sphere_direction(uint32_t i, uint32_t n, float out[3]) {
	const double golden_angle = 2.39996322972865332;
	const double two_pi = 6.28318530717958648;
	const double z = 1.0 - 2.0 * ((double)i + 0.5) / (double)n;
	const double r = sqrt(fmax(0.0, 1.0 - z * z));
	const double phi = fmod(golden_angle * (double)i, two_pi);
	out[0] = (float)(r * cos(phi));
	out[1] = (float)(r * sin(phi));
	out[2] = (float)z;
}

static bool front_face(const SightJob* job, const EmissiveHit* hit, const float direction[3]) {
	if (hit->triangle == EMISSIVE_TRACE_NO_HIT)
		return false;
	const float* n = &job->normals[3 * (size_t)hit->triangle];
	return direction[0] * n[0] + direction[1] * n[1] + direction[2] * n[2] < 0.0f;
}

/* Marks the hit's triangle as seen when the ray meets its front face. */
static void mark(const SightJob* job, const EmissiveHit* hit, const float direction[3]) {
	if (front_face(job, hit, direction) && !Aeron_AtomicLoad(&job->seen[hit->triangle]))
		Aeron_AtomicStore(&job->seen[hit->triangle], 1);
}

static void sight_chunk(void* context, int index) {
	const SightJob* job = context;
	const uint32_t chunk = (uint32_t)index;
	uint32_t head = 0;
	while (chunk >= job->chunk_first[head + 1])
		++head;
	const uint32_t rays = head == 0 ? EYE_RAYS : HEAD_RAYS;
	const uint32_t first = (chunk - job->chunk_first[head]) * CHUNK_RAYS;
	const uint32_t end = first + CHUNK_RAYS < rays ? first + CHUNK_RAYS : rays;
	uint32_t front = 0;
	for (uint32_t i = first; i < end; ++i) {
		float direction[3];
		EmissiveHit hit, part_hits[EMISSIVE_TRACE_MAX_PARTS];
		sphere_direction(i, rays, direction);
		emissive_trace_sight(job->tracer, job->heads[head], direction, &hit, part_hits);
		mark(job, &hit, direction);
		/* The first hit with every part shown. Part hits are all closer than
		 * `hit`, or none. */
		const EmissiveHit* first_hit = &hit;
		for (uint32_t p = 0; p < job->part_count; ++p) {
			const EmissiveHit* part_hit = &part_hits[p];
			mark(job, part_hit, direction);
			if (part_hit->triangle != EMISSIVE_TRACE_NO_HIT &&
				(part_hit->distance < first_hit->distance ||
				 (part_hit->distance == first_hit->distance && part_hit->triangle < first_hit->triangle)))
				first_hit = part_hit;
		}
		if (front_face(job, first_hit, direction))
			++front;
	}
	if (head == 0)
		job->eye_front[chunk] = front;
}

/* Traces a ray and marks the triangles it sees: the first hit, and the
 * first hit of each optional part. */
static void see_along(const SightJob* job, const float head[3], const float direction[3]) {
	EmissiveHit hit, part_hits[EMISSIVE_TRACE_MAX_PARTS];
	emissive_trace_sight(job->tracer, head, direction, &hit, part_hits);
	mark(job, &hit, direction);
	for (uint32_t p = 0; p < job->part_count; ++p)
		mark(job, &part_hits[p], direction);
}

/* Rays from one head position to the points of a chunk of triangles. They
 * find the triangles too small for the rays spread over the sphere to
 * meet. */
static void aim_chunk(void* context, int index) {
	const SightJob* job = context;
	const AeronGltfModel* model = job->model;
	const uint32_t triangle_count = model->index_count / 3;
	const uint32_t chunks = (triangle_count + AIM_CHUNK - 1) / AIM_CHUNK;
	const float* head = job->heads[(uint32_t)index / chunks];
	const uint32_t first = (uint32_t)index % chunks * AIM_CHUNK;
	const uint32_t end = first + AIM_CHUNK < triangle_count ? first + AIM_CHUNK : triangle_count;
	for (uint32_t t = first; t < end; ++t) {
		const float* c0 = model->vertices[model->indices[3 * t]].pos;
		const float* c1 = model->vertices[model->indices[3 * t + 1]].pos;
		const float* c2 = model->vertices[model->indices[3 * t + 2]].pos;
		const float* n = &job->normals[3 * (size_t)t];
		for (uint32_t k = 0; k < AIM_POINTS && !Aeron_AtomicLoad(&job->seen[t]); ++k) {
			const float* w = aim_weights[k];
			float direction[3];
			for (int i = 0; i < 3; ++i)
				direction[i] = w[0] * c0[i] + w[1] * c1[i] + w[2] * c2[i] - head[i];
			const float length = sqrtf(direction[0] * direction[0] + direction[1] * direction[1] +
									   direction[2] * direction[2]);
			/* The head is behind the triangle or in its plane. */
			if (!(length > 0.0f) || !(direction[0] * n[0] + direction[1] * n[1] + direction[2] * n[2] < 0.0f))
				break;
			for (int i = 0; i < 3; ++i)
				direction[i] /= length;
			see_along(job, head, direction);
		}
	}
}

bool emissive_sight_test(const AeronGltfModel* model, const EmissiveTracer* tracer, const float eye[3],
						 int jobs, EmissiveSight* out) {
	memset(out, 0, sizeof *out);
	const uint32_t triangle_count = model->index_count / 3;
	const uint32_t eye_chunks = (EYE_RAYS + CHUNK_RAYS - 1) / CHUNK_RAYS;
	const uint32_t head_chunks = (HEAD_RAYS + CHUNK_RAYS - 1) / CHUNK_RAYS;
	SightJob job = { .model = model, .tracer = tracer, .part_count = emissive_trace_part_count(tracer) };
	float* normals = malloc((size_t)triangle_count * 3 * sizeof *normals);
	job.seen = calloc(triangle_count, sizeof *job.seen);
	job.eye_front = calloc(eye_chunks, sizeof *job.eye_front);
	out->seen = calloc(triangle_count, 1);
	if (!normals || !job.seen || !job.eye_front || !out->seen) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] emissive light: out of memory");
		free(normals);
		free((void*)job.seen);
		free(job.eye_front);
		emissive_sight_free(out);
		return false;
	}
	for (uint32_t t = 0; t < triangle_count; ++t)
		for (int i = 0; i < 3; ++i)
			normals[3 * (size_t)t + (size_t)i] = model->vertices[model->indices[3 * t]].normal[i] +
												 model->vertices[model->indices[3 * t + 1]].normal[i] +
												 model->vertices[model->indices[3 * t + 2]].normal[i];
	job.normals = normals;

	/* The head positions. Optional parts don't hide them: they can be
	 * hidden. */
	float offsets[MAX_HEADS][3] = { { 0.0f, 0.0f, 0.0f } };
	for (int axis = 0; axis < 3; ++axis) {
		offsets[1 + 2 * axis][axis] = -0.15f;
		offsets[2 + 2 * axis][axis] = 0.15f;
	}
	for (int corner = 0; corner < 8; ++corner)
		for (int axis = 0; axis < 3; ++axis)
			offsets[7 + corner][axis] = corner & (1 << axis) ? 0.1f : -0.1f;
	for (uint32_t k = 0; k < MAX_HEADS; ++k) {
		const float length = sqrtf(offsets[k][0] * offsets[k][0] + offsets[k][1] * offsets[k][1] +
								   offsets[k][2] * offsets[k][2]);
		EmissiveHit hit;
		if (k > 0) {
			const float direction[3] = { offsets[k][0] / length, offsets[k][1] / length,
										 offsets[k][2] / length };
			if (emissive_trace_closest(tracer, eye, direction, length, 0, &hit))
				continue;
		}
		for (int axis = 0; axis < 3; ++axis)
			job.heads[job.head_count][axis] = eye[axis] + offsets[k][axis];
		job.chunk_first[job.head_count + 1] =
			job.chunk_first[job.head_count] + (k == 0 ? eye_chunks : head_chunks);
		++job.head_count;
	}

	envmap_parallel_for((int)job.chunk_first[job.head_count], jobs, sight_chunk, &job);
	const uint32_t aim_chunks = (triangle_count + AIM_CHUNK - 1) / AIM_CHUNK;
	envmap_parallel_for((int)(job.head_count * aim_chunks), jobs, aim_chunk, &job);

	uint64_t front = 0;
	for (uint32_t c = 0; c < eye_chunks; ++c)
		front += job.eye_front[c];
	for (uint32_t t = 0; t < triangle_count; ++t)
		out->seen[t] = job.seen[t] ? 1 : 0;
	out->head_positions = job.head_count;
	out->surface_share = (double)front / (double)EYE_RAYS;
	free(normals);
	free((void*)job.seen);
	free(job.eye_front);
	return true;
}

void emissive_sight_free(EmissiveSight* sight) {
	free(sight->seen);
	memset(sight, 0, sizeof *sight);
}
