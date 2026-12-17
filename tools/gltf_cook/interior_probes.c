#include "interior_probes.h"

#include "emissive_light_gpu_bake.h"
#include "emissive_light_gpu_rays.h"
#include "emissive_light_model.h"
#include "envmap.h"

#include "aeron/time.h"
#include "tool_log.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] interior light: "
#define PI 3.14159265358979323846

/* The grid's points are about GRID_SPACING metres apart, 2 to 64 per axis:
 * the add-on's Add Light Grid without its cap of 8192 points. */
#define GRID_SPACING 4.0
/* Rays per grid point, for the light that the surfaces reflect. */
#define GRID_RAYS 1024u
/* Samples of the light step for each of the seven terms of a grid point. The
 * terms are sampled apart, so with too few samples they disagree: with 256,
 * a point's mean could come out 45% above Cycles', and above what its six
 * axis terms allow. Against Cycles, 1024 samples put most points within 3%,
 * and points with under a tenth of the usual light within 25%. 4096 samples
 * halve that, but take 13 s on the largest grid instead of 3.3 s. */
#define GRID_SAMPLES 1024u
#define GRID_MIN_SAMPLES 4u
/* The squared distance floor between a grid point and an emitter point.
 * An emitter point stands for a square of 0.25 m, so its light is only
 * right from about that far. */
#define GRID_FLOOR_SQUARED 0.0625f
/* A point is inside geometry when more than this share of its rays first
 * hit the back of a face, as in the add-on. */
#define INVALID_BACK_FACES 0.3
/* Fill with Probes: tiles about FILL_TILE metres wide, which grow by
 * FILL_GROWTH until there are at most FILL_MAX_PROBES of them. */
#define FILL_TILE 25.0
#define FILL_GROWTH 1.1
#define FILL_MAX_PROBES 16
#define FILL_FALLOFF 0.2f
/* The rays that test whether a probe's capture point is inside geometry,
 * and the spacing of the points that it moves to when it is. */
#define VALIDITY_RAYS 64u
#define MOVE_STEP 2.0f
/* Rays per side of the grid that fits each face of a probe's parallax
 * box. */
#define FIT_SIDE 8
/* Rays per texel of a probe's face: PROBE_SIDE x PROBE_SIDE, each at a
 * random point of its cell. */
#define PROBE_SIDE 2u
#define PROBE_SUBSAMPLES (PROBE_SIDE * PROBE_SIDE)
#define PROBE_SEED 0x9B0BE5u
/* Rays go this far, in metres. */
#define RAY_LENGTH 100000.0f
/* The seed of the grid points' rotations. */
#define GRID_SEED 0x6A7E5u
/* The six axes of the grid's terms, in the order of the grid image. */
static const float AXES[6][3] = { { 1, 0, 0 },  { -1, 0, 0 }, { 0, 1, 0 },
								  { 0, -1, 0 }, { 0, 0, 1 },  { 0, 0, -1 } };

static double seconds_since(uint64_t start) { return (double)(Aeron_NowUs() - start) / 1e6; }

static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* Direction i of n spread evenly over the sphere: a Fibonacci set. */
static void fibonacci(uint32_t i, uint32_t n, float out[3]) {
	const double golden = PI * (3.0 - sqrt(5.0));
	const double z = 1.0 - (2.0 * i + 1.0) / n;
	const double r = sqrt(fmax(0.0, 1.0 - z * z));
	const double phi = golden * i;
	out[0] = (float)(r * cos(phi));
	out[1] = (float)(r * sin(phi));
	out[2] = (float)z;
}

/* A random rotation, the same for the same seed and index (Shoemake's
 * uniform quaternion). */
static void random_rotation(uint64_t seed, uint64_t index, float m[9]) {
	EmissiveRandom r = emissive_random_seed(seed, index);
	const double u1 = emissive_random_float(&r), u2 = emissive_random_float(&r),
				 u3 = emissive_random_float(&r);
	const double a = sqrt(1.0 - u1), b = sqrt(u1);
	const double x = a * sin(2.0 * PI * u2), y = a * cos(2.0 * PI * u2);
	const double z = b * sin(2.0 * PI * u3), w = b * cos(2.0 * PI * u3);
	m[0] = (float)(1 - 2 * (y * y + z * z));
	m[1] = (float)(2 * (x * y - z * w));
	m[2] = (float)(2 * (x * z + y * w));
	m[3] = (float)(2 * (x * y + z * w));
	m[4] = (float)(1 - 2 * (x * x + z * z));
	m[5] = (float)(2 * (y * z - x * w));
	m[6] = (float)(2 * (x * z - y * w));
	m[7] = (float)(2 * (y * z + x * w));
	m[8] = (float)(1 - 2 * (x * x + y * y));
}

static void rotate(const float m[9], const float v[3], float out[3]) {
	for (int r = 0; r < 3; ++r)
		out[r] = m[3 * r] * v[0] + m[3 * r + 1] * v[1] + m[3 * r + 2] * v[2];
}

/* ---- Placement ----------------------------------------------------------- */

/* True when at most INVALID_BACK_FACES of VALIDITY_RAYS rays from p first
 * hit the back of a face. */
static bool point_valid(const InteriorProbesInput* in, const float p[3]) {
	uint32_t back = 0;
	for (uint32_t i = 0; i < VALIDITY_RAYS; ++i) {
		float direction[3], front[3];
		fibonacci(i, VALIDITY_RAYS, direction);
		EmissiveHit hit;
		if (!emissive_trace_closest(in->tracer, p, direction, RAY_LENGTH, ~0u, &hit))
			continue;
		emissive_triangle_front(&in->model->render, hit.triangle, front);
		back += dot3(direction, front) > 0.0f;
	}
	return back <= INVALID_BACK_FACES * VALIDITY_RAYS;
}

/* True when no face lies between a and b. */
static bool clear_between(const InteriorProbesInput* in, const float a[3], const float b[3]) {
	float d[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
	const float length = sqrtf(dot3(d, d));
	if (length < 1e-3f)
		return true;
	for (int k = 0; k < 3; ++k)
		d[k] /= length;
	EmissiveHit hit;
	return !emissive_trace_closest(in->tracer, a, d, length, ~0u, &hit);
}

/* The grid: the interior's box, with points about GRID_SPACING apart. */
static void place_grid(const Interior* interior, AeronFlightProbeLayout* layout) {
	for (int a = 0; a < 3; ++a) {
		const double size = interior->max[a] - interior->min[a];
		long r = lrint(size / GRID_SPACING) - 1;
		r = r < AERON_FLIGHT_PROBE_GRID_MIN   ? AERON_FLIGHT_PROBE_GRID_MIN
			: r > AERON_FLIGHT_PROBE_GRID_MAX ? AERON_FLIGHT_PROBE_GRID_MAX
											  : r;
		layout->grid_center[a] = 0.5f * (interior->min[a] + interior->max[a]);
		layout->grid_size[a] = (float)size;
		layout->grid_resolution[a] = (uint32_t)r;
	}
}

typedef struct Candidate {
	float p[3];
	float distance;
} Candidate;

static int compare_candidates(const void* a, const void* b) {
	const float x = ((const Candidate*)a)->distance, y = ((const Candidate*)b)->distance;
	return (x > y) - (x < y);
}

/* Moves a capture point inside geometry to the nearest valid point of a
 * MOVE_STEP lattice in its tile, from `lo` to `hi`. Returns false when
 * there is none, or when out of memory. */
static bool move_capture(const InteriorProbesInput* in, const float lo[3], const float hi[3], float p[3]) {
	uint32_t n[3];
	size_t count = 1;
	for (int a = 0; a < 3; ++a) {
		n[a] = (uint32_t)fmaxf(1.0f, floorf((hi[a] - lo[a]) / MOVE_STEP));
		count *= n[a];
	}
	Candidate* candidates = malloc(count * sizeof *candidates);
	if (!candidates)
		return false;
	size_t k = 0;
	for (uint32_t z = 0; z < n[2]; ++z)
		for (uint32_t y = 0; y < n[1]; ++y)
			for (uint32_t x = 0; x < n[0]; ++x) {
				Candidate* c = &candidates[k++];
				const uint32_t i[3] = { x, y, z };
				c->distance = 0.0f;
				for (int a = 0; a < 3; ++a) {
					c->p[a] = lo[a] + (hi[a] - lo[a]) * ((float)i[a] + 0.5f) / (float)n[a];
					c->distance += (c->p[a] - p[a]) * (c->p[a] - p[a]);
				}
			}
	qsort(candidates, count, sizeof *candidates, compare_candidates);
	bool found = false;
	for (size_t i = 0; i < count && !found; ++i)
		if (point_valid(in, candidates[i].p)) {
			memcpy(p, candidates[i].p, 3 * sizeof *p);
			found = true;
		}
	free(candidates);
	return found;
}

/* The median of v[0, n), n > 0. Reorders v. */
static float median(float* v, uint32_t n) {
	for (uint32_t i = 1; i < n; ++i)
		for (uint32_t j = i; j > 0 && v[j - 1] > v[j]; --j) {
			const float t = v[j];
			v[j] = v[j - 1];
			v[j - 1] = t;
		}
	return n % 2 ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

/* Finds where the face of a probe's parallax box on side `sign` of axis a
 * goes. Rays along that side start from a FIT_SIDE x FIT_SIDE grid that
 * spans range_u on axis u and range_v on axis v, on the plane through c,
 * the probe's centre. Each ray whose start c can see, and which first hits
 * the front of a face, gives that face's position on axis a. A ray that
 * leaves the model counts as the bay's box. The face goes at the median of
 * these positions, kept within the bay's box. */
static float fit_face(const InteriorProbesInput* in, const float c[3], int a, float sign, int u,
					  const float range_u[2], int v, const float range_v[2]) {
	const Interior* interior = in->interior;
	const float limit = sign > 0.0f ? interior->max[a] : interior->min[a];
	float found[FIT_SIDE * FIT_SIDE];
	uint32_t n = 0;
	for (int i = 0; i < FIT_SIDE; ++i)
		for (int j = 0; j < FIT_SIDE; ++j) {
			float origin[3] = { c[0], c[1], c[2] };
			origin[u] = range_u[0] + (range_u[1] - range_u[0]) * ((float)i + 0.5f) / FIT_SIDE;
			origin[v] = range_v[0] + (range_v[1] - range_v[0]) * ((float)j + 0.5f) / FIT_SIDE;
			if (!clear_between(in, c, origin))
				continue;
			float direction[3] = { 0.0f, 0.0f, 0.0f }, front[3];
			direction[a] = sign;
			EmissiveHit hit;
			float at = limit;
			if (emissive_trace_closest(in->tracer, origin, direction, RAY_LENGTH, ~0u, &hit)) {
				emissive_triangle_front(&in->model->render, hit.triangle, front);
				if (dot3(direction, front) > 0.0f)
					continue;
				at = origin[a] + sign * hit.distance;
			}
			found[n++] = fminf(fmaxf(at, interior->min[a]), interior->max[a]);
		}
	return n ? median(found, n) : limit;
}

/* Fits a probe's parallax box to the floor, ceiling and walls around its
 * centre, where its cube is captured, over its tile from lo to hi. The
 * bay's box takes in alcoves, side rooms and higher parts of the ceiling,
 * so its faces can be far behind the walls that a probe sees. A reflection
 * projected onto them points too high, and on a glossy floor the walls'
 * reflections slide toward the walls. */
static void fit_parallax(const InteriorProbesInput* in, AeronFlightProbe* probe, const float lo[3],
						 const float hi[3]) {
	const float* c = probe->center;
	float box_lo[3], box_hi[3];
	const float x_range[2] = { lo[0], hi[0] }, y_range[2] = { lo[1], hi[1] };
	box_lo[2] = fit_face(in, c, 2, -1.0f, 0, x_range, 1, y_range);
	box_hi[2] = fit_face(in, c, 2, 1.0f, 0, x_range, 1, y_range);
	const float z_range[2] = { box_lo[2], box_hi[2] };
	box_lo[0] = fit_face(in, c, 0, -1.0f, 1, y_range, 2, z_range);
	box_hi[0] = fit_face(in, c, 0, 1.0f, 1, y_range, 2, z_range);
	box_lo[1] = fit_face(in, c, 1, -1.0f, 0, x_range, 2, z_range);
	box_hi[1] = fit_face(in, c, 1, 1.0f, 0, x_range, 2, z_range);
	for (int a = 0; a < 3; ++a) {
		/* The centre stays inside. */
		box_lo[a] = fminf(box_lo[a], c[a] - 1.0f);
		box_hi[a] = fmaxf(box_hi[a], c[a] + 1.0f);
		probe->parallax_center[a] = 0.5f * (box_lo[a] + box_hi[a]);
		probe->parallax_size[a] = box_hi[a] - box_lo[a];
	}
}

/* Returns true when p is in a voxel that the interior search filled. */
static bool in_interior(const Interior* interior, const float p[3]) {
	int32_t i[3];
	for (int a = 0; a < 3; ++a) {
		i[a] = (int32_t)floorf((p[a] - interior->min[a]) / INTERIOR_VOXEL);
		if (i[a] < 0 || i[a] >= interior->open_size[a])
			return false;
	}
	return interior->open[((size_t)i[2] * interior->open_size[1] + i[1]) * interior->open_size[0] + i[0]];
}

/* Moves p to the middle of the part of the interior that is in the tile
 * from `lo` to `hi`. The middle is the centre of the filled voxel nearest to
 * the mean position of the tile's filled voxels. Returns false when the tile
 * has no filled voxel. */
static bool move_to_interior(const Interior* interior, const float lo[3], const float hi[3], float p[3]) {
	const int32_t* size = interior->open_size;
	int32_t first[3], end[3];
	for (int a = 0; a < 3; ++a) {
		/* The centre of voxel i is at min + (i + 0.5) * INTERIOR_VOXEL. */
		first[a] = (int32_t)ceilf((lo[a] - interior->min[a]) / INTERIOR_VOXEL - 0.5f);
		end[a] = (int32_t)ceilf((hi[a] - interior->min[a]) / INTERIOR_VOXEL - 0.5f);
		first[a] = first[a] < 0 ? 0 : first[a];
		end[a] = end[a] > size[a] ? size[a] : end[a];
	}
	double mean[3] = { 0.0, 0.0, 0.0 }, nearest = INFINITY;
	uint32_t count = 0;
	int32_t at[3] = { 0, 0, 0 };
	/* The first pass finds the mean position, and the second pass finds the
	 * voxel nearest to it. */
	for (int pass = 0; pass < 2; ++pass) {
		for (int32_t z = first[2]; z < end[2]; ++z)
			for (int32_t y = first[1]; y < end[1]; ++y)
				for (int32_t x = first[0]; x < end[0]; ++x) {
					if (!interior->open[((size_t)z * size[1] + y) * size[0] + x])
						continue;
					if (pass == 0) {
						mean[0] += x;
						mean[1] += y;
						mean[2] += z;
						++count;
						continue;
					}
					const double d[3] = { x - mean[0], y - mean[1], z - mean[2] };
					const double distance = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
					if (distance < nearest) {
						nearest = distance;
						at[0] = x;
						at[1] = y;
						at[2] = z;
					}
				}
		if (!count)
			return false;
		if (pass == 0)
			for (int a = 0; a < 3; ++a)
				mean[a] /= count;
	}
	for (int a = 0; a < 3; ++a)
		p[a] = interior->min[a] + ((float)at[a] + 0.5f) * INTERIOR_VOXEL;
	return true;
}

/* Places the probes over the grid's box, as the Blender add-on's Fill with
 * Probes does. Each probe is a tile of the floor plan, as high as the box,
 * with a falloff of FILL_FALLOFF over its neighbours. Its capture point is
 * the centre of the tile at half the height of the box.
 *
 * The box of a searched interior also holds space that isn't part of the
 * interior: the inside of the hull, or other rooms. In the familybase
 * hangar, two narrow shafts make the box 120 m high over a room of 21 m. A
 * capture point outside the interior's voxels moves to the middle of the
 * part of the interior that is in its tile. A tile with no part of the
 * interior gets no probe. A box from the settings file has no voxels, so its
 * probes only move when they are inside geometry.
 *
 * A probe's reflections are projected onto a box fitted to the surfaces
 * around it. */
static void place_probes(const InteriorProbesInput* in, AeronFlightProbeLayout* layout,
						 InteriorProbesReport* report) {
	const float* size = layout->grid_size;
	double tile = FILL_TILE;
	long n[2];
	for (;;) {
		for (int a = 0; a < 2; ++a) {
			n[a] = lrint(size[a] / tile);
			n[a] = n[a] < 1 ? 1 : n[a];
		}
		if (n[0] * n[1] <= FILL_MAX_PROBES)
			break;
		tile *= FILL_GROWTH;
	}
	const float tile_size[3] = { size[0] / (float)n[0], size[1] / (float)n[1], size[2] };
	uint32_t count = 0;
	for (long j = 0; j < n[1]; ++j)
		for (long i = 0; i < n[0]; ++i) {
			AeronFlightProbe* probe = &layout->probes[count++];
			const long at[2] = { i, j };
			float lo[3], hi[3];
			for (int a = 0; a < 3; ++a) {
				lo[a] =
					layout->grid_center[a] - 0.5f * size[a] + (a < 2 ? tile_size[a] * (float)at[a] : 0.0f);
				hi[a] = lo[a] + tile_size[a];
				probe->center[a] = 0.5f * (lo[a] + hi[a]);
				probe->size[a] = tile_size[a] / (1.0f - FILL_FALLOFF);
			}
			probe->shape = AERON_FLIGHT_PROBE_BOX;
			probe->parallax_shape = AERON_FLIGHT_PROBE_BOX;
			probe->falloff = FILL_FALLOFF;
			if (in->interior->open && !in_interior(in->interior, probe->center)) {
				const float was[3] = { probe->center[0], probe->center[1], probe->center[2] };
				if (!move_to_interior(in->interior, lo, hi, probe->center)) {
					ToolLog_Write(TOOL_LOG_DETAIL,
								  LOG_PREFIX "the tile around (%.1f, %.1f) m has no part of the interior, so "
											 "it gets no probe",
								  was[0], was[1]);
					--count;
					continue;
				}
				++report->probes_moved;
				ToolLog_Write(TOOL_LOG_DETAIL,
							  LOG_PREFIX "probe %u is outside the interior at (%.1f, %.1f, %.1f) m: moved to "
										 "(%.1f, %.1f, %.1f) m",
							  count - 1, was[0], was[1], was[2], probe->center[0], probe->center[1],
							  probe->center[2]);
			}
			if (!point_valid(in, probe->center)) {
				const float was[3] = { probe->center[0], probe->center[1], probe->center[2] };
				if (move_capture(in, lo, hi, probe->center)) {
					++report->probes_moved;
					ToolLog_Write(TOOL_LOG_DETAIL,
								  LOG_PREFIX "probe %u is inside geometry at (%.1f, %.1f, %.1f) m: moved to "
											 "(%.1f, %.1f, %.1f) m",
								  count - 1, was[0], was[1], was[2], probe->center[0], probe->center[1],
								  probe->center[2]);
				} else {
					ToolLog_Write(TOOL_LOG_WARNING,
								  LOG_PREFIX "probe %u is inside geometry at (%.1f, %.1f, %.1f) m, and its "
											 "tile has no better point",
								  count - 1, was[0], was[1], was[2]);
				}
			}
			fit_parallax(in, probe, lo, hi);
			ToolLog_Write(TOOL_LOG_DETAIL,
						  LOG_PREFIX "probe %u: parallax box from (%.1f, %.1f, %.1f) to (%.1f, %.1f, %.1f) m",
						  count - 1, probe->parallax_center[0] - 0.5f * probe->parallax_size[0],
						  probe->parallax_center[1] - 0.5f * probe->parallax_size[1],
						  probe->parallax_center[2] - 0.5f * probe->parallax_size[2],
						  probe->parallax_center[0] + 0.5f * probe->parallax_size[0],
						  probe->parallax_center[1] + 0.5f * probe->parallax_size[1],
						  probe->parallax_center[2] + 0.5f * probe->parallax_size[2]);
		}
	layout->probe_count = count;
}

/* ---- The grid's light step ----------------------------------------------- */

/* The grid's light step treats each grid point as several texels: one per
 * axis, facing it, for the six terms, and one that takes light from every
 * direction (EmissiveGpuLightInput.omni) for the mean. */
typedef struct DirectJob {
	const float (*points)[3];
	uint32_t point_count;
	uint32_t per_point; /* 6 for the axes, 1 for the mean */
} DirectJob;

static void direct_texels(void* context, uint32_t first, uint32_t end, EmissiveGpuTexel* texels,
						  float* points) {
	(void)points;
	const DirectJob* job = context;
	for (uint32_t tile = first; tile < end; ++tile)
		for (uint32_t k = 0; k < 64; ++k) {
			const uint64_t q = (uint64_t)tile * 64 + k;
			const uint64_t j = q / job->per_point;
			EmissiveGpuTexel* t = &texels[(size_t)(tile - first) * 64 + k];
			memset(t, 0, sizeof *t);
			if (j >= job->point_count)
				continue;
			memcpy(t->p, job->points[j], sizeof t->p);
			t->floor_squared = GRID_FLOOR_SQUARED;
			if (job->per_point == 6) {
				memcpy(t->front, AXES[q % 6], sizeof t->front);
				memcpy(t->normal, AXES[q % 6], sizeof t->normal);
			}
			t->owned = 1;
		}
}

/* Runs the light step on `per_point` texels per grid point, and writes
 * their light, irradiance / pi in RGB, to out[3 * (per_point * j + f) + c]. */
static EmissiveGpuResult direct_light(const InteriorProbesInput* in, const EmissiveGpuScene* scene,
									  const float (*points)[3], uint32_t count, uint32_t per_point, float* out,
									  uint64_t* rays) {
	const uint64_t texel_count = (uint64_t)count * per_point;
	const uint32_t tiles = (uint32_t)((texel_count + 63) / 64);
	float* values = malloc(((size_t)tiles * 192 + 1) * sizeof *values);
	size_t* offset = malloc(((size_t)tiles + 1) * sizeof *offset);
	uint32_t* reach_first = malloc(((size_t)tiles + 1) * sizeof *reach_first);
	uint32_t* reach = calloc((size_t)tiles + 1, sizeof *reach);
	EmissiveGpuResult result = EMISSIVE_GPU_OUT_OF_MEMORY;
	if (values && offset && reach_first && reach) {
		for (uint32_t i = 0; i <= tiles; ++i) {
			offset[i] = (size_t)i * 192;
			reach_first[i] = i;
		}
		DirectJob job = { points, count, per_point };
		const EmissiveGpuLightInput light_input = {
			.emitters = &in->surface->emitters,
			.scene = scene,
			.tile_count = tiles,
			.reach_first = reach_first,
			.reach = reach,
			.offset = offset,
			.samples = GRID_SAMPLES,
			.min_samples = GRID_MIN_SAMPLES,
			.omni = per_point == 1,
			.texels = direct_texels,
			.context = &job,
		};
		result = emissive_gpu_light(in->gpu, &light_input, values, rays);
		for (uint64_t q = 0; result == EMISSIVE_GPU_DONE && q < texel_count; ++q)
			for (int c = 0; c < 3; ++c)
				out[3 * q + c] = values[(q / 64) * 192 + (uint64_t)c * 64 + q % 64];
	}
	free(values);
	free(offset);
	free(reach_first);
	free(reach);
	return result;
}

/* ---- Rays ---------------------------------------------------------------- */

static void hit_of(const EmissiveGpuHit* gpu_hit, EmissiveHit* hit) {
	hit->triangle = gpu_hit->triangle & ~EMISSIVE_GPU_HIT_BACK;
	hit->distance = gpu_hit->distance;
	hit->u = gpu_hit->u;
	hit->v = gpu_hit->v;
}

typedef struct GridRays {
	const InteriorProbesInput* in;
	const float (*points)[3];
	const float (*rotations)[9];
	float directions[GRID_RAYS][3];
	/* Per point: the reflected light's terms, the mean last. */
	float (*light)[7][3];
	uint32_t* back;
	/* The batch that take_grid_hits shades. */
	const EmissiveGpuHit* hits;
	uint64_t first;
} GridRays;

static void make_grid_rays(void* context, uint64_t first, uint32_t count, EmissiveGpuRay* rays) {
	const GridRays* g = context;
	for (uint32_t r = 0; r < count; ++r) {
		const uint64_t index = first + r;
		const uint64_t j = index / GRID_RAYS;
		EmissiveGpuRay* ray = &rays[r];
		memcpy(ray->origin, g->points[j], sizeof ray->origin);
		ray->length = RAY_LENGTH;
		rotate(g->rotations[j], g->directions[index % GRID_RAYS], ray->direction);
		ray->reserved = 0;
	}
}

/* Shades the rays of one grid point of the batch. */
static void grid_point_hits(void* context, int index) {
	GridRays* g = context;
	const uint64_t j = g->first / GRID_RAYS + (uint64_t)index;
	const EmissiveGpuHit* hits = &g->hits[(size_t)index * GRID_RAYS];
	double sum[7][3] = { { 0 } };
	uint32_t back = 0;
	for (uint32_t i = 0; i < GRID_RAYS; ++i) {
		if (hits[i].triangle == EMISSIVE_TRACE_NO_HIT)
			continue;
		if (hits[i].triangle & EMISSIVE_GPU_HIT_BACK) {
			++back;
			continue;
		}
		EmissiveHit hit;
		hit_of(&hits[i], &hit);
		float rgb[3], direction[3];
		interior_surface_radiance(g->in->surface, &g->in->model->render, g->in->texels, &hit, false, rgb);
		if (!(rgb[0] > 0.0f || rgb[1] > 0.0f || rgb[2] > 0.0f))
			continue;
		rotate(g->rotations[j], g->directions[i], direction);
		for (int f = 0; f < 6; ++f) {
			const float w = fmaxf(dot3(direction, AXES[f]), 0.0f);
			for (int c = 0; c < 3; ++c)
				sum[f][c] += w * rgb[c];
		}
		for (int c = 0; c < 3; ++c)
			sum[6][c] += rgb[c];
	}
	for (int f = 0; f < 7; ++f)
		for (int c = 0; c < 3; ++c)
			g->light[j][f][c] = (float)(sum[f][c] * (f < 6 ? 4.0 : 1.0) / GRID_RAYS);
	g->back[j] = back;
}

static void take_grid_hits(void* context, uint64_t first, uint32_t count, const EmissiveGpuHit* hits) {
	GridRays* g = context;
	g->hits = hits;
	g->first = first;
	envmap_parallel_for((int)(count / GRID_RAYS), g->in->jobs, grid_point_hits, g);
}

typedef struct ProbeRays {
	const InteriorProbesInput* in;
	const AeronFlightProbeLayout* layout;
	float* faces;
	const EmissiveGpuHit* hits;
	uint64_t first;
	uint32_t count;
} ProbeRays;

/* The direction of a point (s, t) of cube face f, in [-1, 1], in the
 * order and directions of envmap.h. */
static void cube_direction(int face, float s, float t, float out[3]) {
	switch (face) {
		case 0:
			out[0] = 1, out[1] = -t, out[2] = -s;
			break;
		case 1:
			out[0] = -1, out[1] = -t, out[2] = s;
			break;
		case 2:
			out[0] = s, out[1] = 1, out[2] = t;
			break;
		case 3:
			out[0] = s, out[1] = -1, out[2] = -t;
			break;
		case 4:
			out[0] = s, out[1] = -t, out[2] = 1;
			break;
		default:
			out[0] = -s, out[1] = -t, out[2] = -1;
			break;
	}
}

static void make_probe_rays(void* context, uint64_t first, uint32_t count, EmissiveGpuRay* rays) {
	const ProbeRays* p = context;
	const uint64_t size = INTERIOR_PROBE_SIZE, face_rays = size * size * PROBE_SUBSAMPLES;
	for (uint32_t r = 0; r < count; ++r) {
		const uint64_t index = first + r;
		const uint64_t face = index / face_rays, texel = index % face_rays / PROBE_SUBSAMPLES;
		const uint64_t column = texel % size, row = texel / size;
		const uint32_t sub = (uint32_t)(index % PROBE_SUBSAMPLES);
		EmissiveRandom random = emissive_random_seed(PROBE_SEED, index);
		const float x =
			(float)column + ((float)(sub % PROBE_SIDE) + (float)emissive_random_float(&random)) / PROBE_SIDE;
		const float y =
			(float)row + ((float)(sub / PROBE_SIDE) + (float)emissive_random_float(&random)) / PROBE_SIDE;
		float cube[3];
		cube_direction((int)(face % 6), 2.0f * x / (float)size - 1.0f, 2.0f * y / (float)size - 1.0f, cube);
		/* The cube's x, y and z are the model's x, z and y. */
		const float length = sqrtf(dot3(cube, cube));
		EmissiveGpuRay* ray = &rays[r];
		memcpy(ray->origin, p->layout->probes[face / 6].center, sizeof ray->origin);
		ray->length = RAY_LENGTH;
		ray->direction[0] = cube[0] / length;
		ray->direction[1] = cube[2] / length;
		ray->direction[2] = cube[1] / length;
		ray->reserved = 0;
	}
}

#define PROBE_CHUNK 1024u

/* Shades PROBE_CHUNK texels of the batch. A ray that hits nothing, or the
 * back of a face, finds black. */
static void probe_texel_hits(void* context, int index) {
	ProbeRays* p = context;
	const uint64_t texels = p->count / PROBE_SUBSAMPLES;
	const uint64_t begin = (uint64_t)index * PROBE_CHUNK;
	const uint64_t end = begin + PROBE_CHUNK < texels ? begin + PROBE_CHUNK : texels;
	for (uint64_t k = begin; k < end; ++k) {
		float sum[3] = { 0.0f, 0.0f, 0.0f };
		for (uint32_t s = 0; s < PROBE_SUBSAMPLES; ++s) {
			const EmissiveGpuHit* h = &p->hits[k * PROBE_SUBSAMPLES + s];
			if (h->triangle == EMISSIVE_TRACE_NO_HIT || (h->triangle & EMISSIVE_GPU_HIT_BACK))
				continue;
			EmissiveHit hit;
			hit_of(h, &hit);
			float rgb[3];
			interior_surface_radiance(p->in->surface, &p->in->model->render, p->in->texels, &hit, true, rgb);
			for (int c = 0; c < 3; ++c)
				sum[c] += rgb[c];
		}
		float* out = &p->faces[3 * (p->first / PROBE_SUBSAMPLES + k)];
		for (int c = 0; c < 3; ++c)
			out[c] = sum[c] / PROBE_SUBSAMPLES;
	}
}

static void take_probe_hits(void* context, uint64_t first, uint32_t count, const EmissiveGpuHit* hits) {
	ProbeRays* p = context;
	p->hits = hits;
	p->first = first;
	p->count = count;
	const uint32_t texels = count / PROBE_SUBSAMPLES;
	envmap_parallel_for((int)((texels + PROBE_CHUNK - 1) / PROBE_CHUNK), p->in->jobs, probe_texel_hits, p);
}

/* ---- The bake ------------------------------------------------------------ */

static void grid_point(const AeronFlightProbeLayout* layout, uint32_t j, float p[3]) {
	const uint32_t* r = layout->grid_resolution;
	const uint32_t i[3] = { j % r[0], j / r[0] % r[1], j / (r[0] * r[1]) };
	for (int a = 0; a < 3; ++a)
		p[a] = layout->grid_center[a] + layout->grid_size[a] * ((float)(i[a] + 1) / (float)(r[a] + 1) - 0.5f);
}

static bool gpu_failed(EmissiveGpuResult result, const char* what) {
	if (result == EMISSIVE_GPU_DONE)
		return false;
	ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: %s", what,
				  result == EMISSIVE_GPU_OUT_OF_MEMORY ? "out of memory" : "the GPU has no room for it");
	return true;
}

bool interior_probes_bake(const InteriorProbesInput* in, InteriorProbes* out, InteriorProbesReport* report) {
	memset(out, 0, sizeof *out);
	memset(report, 0, sizeof *report);
	AeronFlightProbeLayout* layout = &out->layout;
	layout->intensity = in->intensity;
	layout->diffuse_strength = 1.0f;
	layout->specular_strength = 1.0f;
	layout->key_light_shadow = AERON_FLIGHT_KEY_LIGHT_SHADOW;
	place_grid(in->interior, layout);
	place_probes(in, layout, report);
	const uint32_t count =
		layout->grid_resolution[0] * layout->grid_resolution[1] * layout->grid_resolution[2];
	out->grid_count = count;
	out->size = INTERIOR_PROBE_SIZE;
	report->grid_points = count;
	report->probes = layout->probe_count;

	const size_t face_floats = (size_t)INTERIOR_PROBE_SIZE * INTERIOR_PROBE_SIZE * 3;
	float (*points)[3] = malloc((size_t)count * sizeof *points);
	float (*rotations)[9] = malloc((size_t)count * sizeof *rotations);
	float* axes = malloc((size_t)count * 6 * 3 * sizeof *axes);
	float* mean = malloc((size_t)count * 3 * sizeof *mean);
	uint32_t* back = calloc(count, sizeof *back);
	GridRays* grid = malloc(sizeof *grid);
	out->grid_light = calloc(count, sizeof *out->grid_light);
	out->grid_invalid = calloc(count, 1);
	out->faces = malloc((size_t)layout->probe_count * 6 * face_floats * sizeof *out->faces);
	bool ok = points && rotations && axes && mean && back && grid && out->grid_light && out->grid_invalid &&
			  out->faces;
	if (!ok)
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
	for (uint32_t j = 0; ok && j < count; ++j) {
		grid_point(layout, j, points[j]);
		random_rotation(GRID_SEED, j, rotations[j]);
	}

	emissive_gpu_lock(in->gpu);
	EmissiveGpuScene scene = { 0 };
	ok = ok && !gpu_failed(emissive_gpu_scene_open(in->gpu, in->tracer, &scene), "the grid's light step");
	/* The emitters' light at the grid points. */
	uint64_t step = Aeron_NowUs();
	if (ok)
		ok = !gpu_failed(direct_light(in, &scene, (const float (*)[3])points, count, 6, axes, &report->direct_rays),
						 "the grid's light step");
	if (ok)
		ok = !gpu_failed(direct_light(in, &scene, (const float (*)[3])points, count, 1, mean, &report->direct_rays),
						 "the grid's light step");
	report->direct_seconds = seconds_since(step);

	/* The light that the surfaces reflect, at the grid points and in the
	 * probes. */
	EmissiveGpuResult result = EMISSIVE_GPU_DONE;
	EmissiveGpuRays* rays = ok ? emissive_gpu_rays_open(in->gpu, &scene, ~0u, &result) : NULL;
	ok = ok && !gpu_failed(result, "the rays");
	step = Aeron_NowUs();
	if (ok) {
		grid->in = in;
		grid->points = (const float (*)[3])points;
		grid->rotations = (const float (*)[9])rotations;
		grid->light = out->grid_light;
		grid->back = back;
		for (uint32_t i = 0; i < GRID_RAYS; ++i)
			fibonacci(i, GRID_RAYS, grid->directions[i]);
		report->grid_rays = (uint64_t)count * GRID_RAYS;
		ok = !gpu_failed(
			emissive_gpu_rays_trace(rays, report->grid_rays, make_grid_rays, take_grid_hits, grid),
			"the grid's rays");
	}
	report->grid_seconds = seconds_since(step);
	step = Aeron_NowUs();
	if (ok) {
		ProbeRays probes = { .in = in, .layout = layout, .faces = out->faces };
		report->probe_rays =
			(uint64_t)layout->probe_count * 6 * INTERIOR_PROBE_SIZE * INTERIOR_PROBE_SIZE * PROBE_SUBSAMPLES;
		ok = !gpu_failed(
			emissive_gpu_rays_trace(rays, report->probe_rays, make_probe_rays, take_probe_hits, &probes),
			"the probes' rays");
	}
	report->probe_seconds = seconds_since(step);
	emissive_gpu_rays_close(rays);
	emissive_gpu_scene_close(in->gpu, &scene);
	emissive_gpu_unlock(in->gpu);

	/* Each term: the emitters' light plus the reflected light. The light
	 * step gives the omnidirectional texel (1 / pi) times the light from
	 * every direction, which is 4 times the mean radiance. */
	for (uint32_t j = 0; ok && j < count; ++j) {
		for (int f = 0; f < 6; ++f)
			for (int c = 0; c < 3; ++c)
				out->grid_light[j][f][c] += axes[3 * (6 * (size_t)j + f) + c];
		for (int c = 0; c < 3; ++c)
			out->grid_light[j][6][c] += 0.25f * mean[3 * (size_t)j + c];
		out->grid_invalid[j] = back[j] > INVALID_BACK_FACES * GRID_RAYS;
		report->grid_invalid += out->grid_invalid[j];
	}
	free(points);
	free(rotations);
	free(axes);
	free(mean);
	free(back);
	free(grid);
	if (!ok)
		interior_probes_free(out);
	return ok;
}

void interior_probes_free(InteriorProbes* probes) {
	free(probes->faces);
	free(probes->grid_light);
	free(probes->grid_invalid);
	memset(probes, 0, sizeof *probes);
}
