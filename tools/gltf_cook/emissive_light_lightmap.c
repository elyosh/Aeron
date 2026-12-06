#include "emissive_light_lightmap.h"

#include "emissive_light_model.h"
#include "envmap.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846
/* Rays leave a surface this far in front of it, in metres, and stop this
 * short of the point that they aim at. */
#define LIFT 0.001f
/* Each texel takes SAMPLES samples, shared between the emitters that reach
 * its tile. Each emitter gets at least MIN_SAMPLES. */
#define SAMPLES 128u
#define MIN_SAMPLES 4u
/* The lamp test casts LAMP_RAYS rays from each of 4 points of a triangle. */
#define LAMP_RAYS 16
#define LAMP_CHUNK 64u
/* A texel inside a wall is found with this many rays in its plane. */
#define WALL_RAYS 8
/* A border texel takes the light of the nearest texel of its chart that a
 * triangle holds, at most this many texels away. */
#define BORDER_REACH 3
/* The noise filter mixes texels whose normals are within 30 degrees. */
#define FILTER_COS 0.8660254f

#define TILE AERON_FLIGHT_EMISSIVE_LIGHT_TILE
#define TILE_TEXELS AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS
#define NONE UINT32_MAX

static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

static uint32_t part_bit(uint8_t slot) { return slot < EMISSIVE_TRACE_MAX_PARTS ? 1u << slot : 0u; }

/* The light that point x of an emitter gives a receiver whose rays leave
 * from `origin`, for a unit of x's value: cos at x * cos at the receiver /
 * (pi * d^2), with d^2 at least floor_squared. Zero when either side faces
 * away, or when something is in the way. `front` is the receiver's
 * triangle's front face, `shading` its normal there. */
static float transfer(const EmissiveTracer* tracer, const float origin[3], const float front[3],
					  const float shading[3], const EmissivePoint* x, uint32_t shown, float floor_squared,
					  uint64_t* rays) {
	float w[3] = { x->pos[0] - origin[0], x->pos[1] - origin[1], x->pos[2] - origin[2] };
	const float d2 = dot3(w, w);
	if (!(d2 > 0.0f))
		return 0.0f;
	const float d = sqrtf(d2);
	for (int i = 0; i < 3; ++i)
		w[i] /= d;
	float cos_x = -dot3(w, x->normal);
	cos_x = x->two_sided ? fabsf(cos_x) : cos_x;
	const float cos_receiver = dot3(w, shading);
	if (!(dot3(w, front) > 0.0f) || !(cos_x > 0.0f) || !(cos_receiver > 0.0f))
		return 0.0f;
	++*rays;
	if (d > LIFT && emissive_trace_occluded(tracer, origin, w, d - LIFT, shown))
		return 0.0f;
	return (float)(cos_x * cos_receiver / (PI * (d2 > floor_squared ? d2 : floor_squared)));
}

/* Writes the running sum of the bounds of emitter e's cells at the box into
 * bounds[c], for each of its cells c. Returns the total. */
static float cell_bounds(const EmissiveEmitters* emitters, uint32_t e, const float min[3], const float max[3],
						 float floor_squared, float* bounds) {
	const EmissiveEmitter* emitter = &emitters->emitters[e];
	float sum = 0.0f;
	for (uint32_t c = emitter->cell_first; c < emitter->cell_first + emitter->cell_count; ++c) {
		const EmissiveCell* cell = &emitters->cells[c];
		float d2 = 0.0f;
		for (int i = 0; i < 3; ++i) {
			const float gap = cell->min[i] > max[i]   ? cell->min[i] - max[i]
							  : min[i] > cell->max[i] ? min[i] - cell->max[i]
													  : 0.0f;
			d2 += gap * gap;
		}
		sum += cell->weight / (d2 > floor_squared ? d2 : floor_squared);
		bounds[c] = sum;
	}
	return sum;
}

/* Picks a cell of emitter e by its share of the bound, then a point in it.
 * *factor receives 1 / the chance of picking that point, times the point's
 * value over its weight, so that value * factor * transfer / samples is
 * the emitter's light. */
static const EmissivePoint* pick(const EmissiveEmitters* emitters, uint32_t e, const float* bounds, float sum,
								 float u_cell, float u_point, float* factor) {
	const EmissiveEmitter* emitter = &emitters->emitters[e];
	const float target = u_cell * sum;
	uint32_t lo = emitter->cell_first, hi = emitter->cell_first + emitter->cell_count - 1;
	while (lo < hi) {
		const uint32_t mid = lo + (hi - lo) / 2;
		if (bounds[mid] > target)
			hi = mid;
		else
			lo = mid + 1;
	}
	const float share = bounds[lo] - (lo > emitter->cell_first ? bounds[lo - 1] : 0.0f);
	const EmissiveCell* cell = &emitters->cells[lo];
	const EmissivePoint* point = emissive_cell_pick(emitters, cell, u_point);
	*factor = share > 0.0f && point->weight > 0.0f ? sum * cell->weight / (share * point->weight) : 0.0f;
	return point;
}

/* ---- The lamp test ------------------------------------------------------- */

typedef struct LampJob {
	const EmissiveLightmapInput* in;
	uint8_t* wanted;
	uint32_t triangle_count;
	uint64_t* rays; /* per chunk */
	volatile int failed;
} LampJob;

static void lamp_chunk(void* context, int index) {
	LampJob* job = context;
	const EmissiveLightmapInput* in = job->in;
	const EmissiveEmitters* emitters = in->emitters;
	/* One array holds the cell bounds of every emitter, each at its cells'
	 * indices. */
	float* bounds = malloc(((size_t)emitters->cell_count + 1) * sizeof *bounds);
	float* sums = malloc(((size_t)emitters->count + 1) * sizeof *sums);
	float* reach = malloc(((size_t)emitters->count + 1) * sizeof *reach);
	if (!bounds || !sums || !reach) {
		job->failed = 1;
		free(bounds);
		free(sums);
		free(reach);
		return;
	}
	const float floor_squared = 0.25f * in->texel * in->texel;
	const uint32_t first = (uint32_t)index * LAMP_CHUNK;
	const uint32_t end = first + LAMP_CHUNK < job->triangle_count ? first + LAMP_CHUNK : job->triangle_count;
	uint64_t rays = 0;
	for (uint32_t t = first; t < end; ++t) {
		if (!job->wanted[t])
			continue;
		job->wanted[t] = 0;
		float front[3], lo[3], hi[3];
		if (!(emissive_triangle_front(in->render, t, front) > 0.0f))
			continue;
		const AeronGltfVertex* c[3] = { emissive_corner(in->render, t, 0), emissive_corner(in->render, t, 1),
										emissive_corner(in->render, t, 2) };
		for (int i = 0; i < 3; ++i) {
			lo[i] = fminf(c[0]->pos[i], fminf(c[1]->pos[i], c[2]->pos[i]));
			hi[i] = fmaxf(c[0]->pos[i], fmaxf(c[1]->pos[i], c[2]->pos[i]));
		}
		float total = 0.0f;
		for (uint32_t e = 0; e < emitters->count; ++e) {
			sums[e] = cell_bounds(emitters, e, lo, hi, floor_squared, bounds);
			reach[e] = emitters->emitters[e].peak / (float)PI * sums[e];
			reach[e] = reach[e] >= EMISSIVE_LIGHT_THRESHOLD ? reach[e] : 0.0f;
			total += reach[e];
		}
		if (!(total > 0.0f))
			continue;
		static const float k_points[4][3] = { { 1.0f / 3, 1.0f / 3, 1.0f / 3 },
											  { 2.0f / 3, 1.0f / 6, 1.0f / 6 },
											  { 1.0f / 6, 2.0f / 3, 1.0f / 6 },
											  { 1.0f / 6, 1.0f / 6, 2.0f / 3 } };
		EmissiveRandom random = emissive_random_seed(t, 0x1A3B);
		const uint32_t receiver = part_bit(in->parts[t]);
		bool arrived = false;
		for (int p = 0; p < 4 && !arrived; ++p) {
			float origin[3];
			for (int i = 0; i < 3; ++i)
				origin[i] = k_points[p][0] * c[0]->pos[i] + k_points[p][1] * c[1]->pos[i] +
							k_points[p][2] * c[2]->pos[i] + LIFT * front[i];
			for (int r = 0; r < LAMP_RAYS && !arrived; ++r) {
				float target = emissive_random_float(&random) * total;
				uint32_t e = 0;
				while (e + 1 < emitters->count && (reach[e] <= 0.0f || target >= reach[e])) {
					target -= reach[e];
					++e;
				}
				const float u_cell = emissive_random_float(&random), u_point = emissive_random_float(&random);
				if (!(reach[e] > 0.0f))
					continue;
				float factor;
				const EmissivePoint* x = pick(emitters, e, bounds, sums[e], u_cell, u_point, &factor);
				const uint32_t shown = receiver | part_bit(emitters->block[e].part);
				arrived = transfer(in->tracer, origin, front, front, x, shown, floor_squared, &rays) > 0.0f;
			}
		}
		job->wanted[t] = arrived;
	}
	job->rays[index] = rays;
	free(bounds);
	free(sums);
	free(reach);
}

bool emissive_lamp_test(const EmissiveLightmapInput* input, uint8_t* wanted, uint64_t* rays) {
	const uint32_t triangle_count = input->render->index_count / 3;
	const uint32_t chunks = (triangle_count + LAMP_CHUNK - 1) / LAMP_CHUNK;
	LampJob job = { .in = input, .wanted = wanted, .triangle_count = triangle_count };
	job.rays = calloc(chunks + 1, sizeof *job.rays);
	if (!job.rays)
		return false;
	if (input->emitters->count)
		envmap_parallel_for((int)chunks, input->jobs, lamp_chunk, &job);
	else
		memset(wanted, 0, triangle_count);
	for (uint32_t c = 0; c < chunks; ++c)
		*rays += job.rays[c];
	free(job.rays);
	return !job.failed;
}

/* ---- Layout -------------------------------------------------------------- */

struct EmissiveLightmap {
	const EmissiveLightmapInput* in;
	uint32_t width, height, tiles_x, tiles_y;
	/* Per texel. */
	uint32_t* owner;  /* the triangle that holds its centre, or NONE */
	uint32_t* source; /* the texel whose light it takes, or NONE */
	float* point;     /* [3] the point of an owned texel */
	float* normal;    /* [3] its vertex normal */
	uint32_t owned_count;
	/* Per tile of the block: its box, the emitters that reach it in order,
	 * [reach_first[i], reach_first[i + 1]) of reach, and their bounds. */
	float* tile_box;   /* [6] */
	uint32_t* tile_of; /* per tile of the grid: its index, or NONE */
	uint32_t* reach_first;
	uint32_t* reach;
	float* reach_bound;
	uint32_t tile_count;
};

/* Lightmap positions in fixed point, with 2 * 65535 units per texel. A
 * corner UV code c (65535ths of the lightmap's size) is at c * size * 2, and
 * the centre of texel x is at (2x + 1) * 65535, so the tests below are
 * exact. */
#define FIXED_TEXEL (2 * 65535)

typedef struct FixedPoint {
	int64_t x, y;
} FixedPoint;

static int64_t edge_function(FixedPoint a, FixedPoint b, int64_t x, int64_t y) {
	return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
}

/* The top-left rule: a texel centre on an edge belongs to the triangle on
 * one side only. Two triangles that share an edge run along it in opposite
 * directions, and exactly one of the two directions passes this test. */
static bool edge_takes_ties(FixedPoint a, FixedPoint b) { return b.y > a.y || (b.y == a.y && b.x < a.x); }

/* Finds each texel's owner, the weights of the owner's corners at its
 * centre, and for the texels that only bilinear filtering reads, the first
 * triangle that reads them. */
static void find_owners(EmissiveLightmap* map, const AeronFlightEmissiveLight* light, float* weights,
						uint32_t* reader) {
	const uint32_t w = map->width, h = map->height;
	for (uint32_t t = 0; t < light->corner_count / 3; ++t) {
		const uint32_t* uv = &light->corner_uvs[3 * (size_t)t];
		if (uv[0] == AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV)
			continue;
		FixedPoint p[3];
		for (int c = 0; c < 3; ++c)
			p[c] = (FixedPoint) { (int64_t)(uv[c] & 0xFFFFu) * w * 2, (int64_t)(uv[c] >> 16) * h * 2 };
		int64_t area = edge_function(p[0], p[1], p[2].x, p[2].y);
		if (area == 0)
			continue;
		const bool swapped = area < 0;
		if (swapped) {
			const FixedPoint swap = p[1];
			p[1] = p[2];
			p[2] = swap;
			area = -area;
		}
		int64_t min_x = p[0].x, max_x = p[0].x, min_y = p[0].y, max_y = p[0].y;
		for (int c = 1; c < 3; ++c) {
			min_x = p[c].x < min_x ? p[c].x : min_x;
			max_x = p[c].x > max_x ? p[c].x : max_x;
			min_y = p[c].y < min_y ? p[c].y : min_y;
			max_y = p[c].y > max_y ? p[c].y : max_y;
		}
		/* Candidate texels, one more on each side; the tests decide. */
		int64_t x0 = (min_x - FIXED_TEXEL) / FIXED_TEXEL - 1, x1 = (max_x + FIXED_TEXEL) / FIXED_TEXEL + 1;
		int64_t y0 = (min_y - FIXED_TEXEL) / FIXED_TEXEL - 1, y1 = (max_y + FIXED_TEXEL) / FIXED_TEXEL + 1;
		x0 = x0 < 0 ? 0 : x0;
		y0 = y0 < 0 ? 0 : y0;
		x1 = x1 > (int64_t)w - 1 ? (int64_t)w - 1 : x1;
		y1 = y1 > (int64_t)h - 1 ? (int64_t)h - 1 : y1;
		for (int64_t y = y0; y <= y1; ++y)
			for (int64_t x = x0; x <= x1; ++x) {
				const int64_t cx = x * FIXED_TEXEL + 65535, cy = y * FIXED_TEXEL + 65535;
				/* Bilinear filtering at a point reads the texels whose centre
				 * is less than a texel away along both axes: the open square
				 * around the centre must meet the triangle. */
				if (max_x <= cx - FIXED_TEXEL || min_x >= cx + FIXED_TEXEL || max_y <= cy - FIXED_TEXEL ||
					min_y >= cy + FIXED_TEXEL)
					continue;
				bool read = true, inside = true;
				int64_t values[3];
				for (int e = 0; e < 3 && read; ++e) {
					const FixedPoint a = p[e], b = p[(e + 1) % 3];
					values[e] = edge_function(a, b, cx, cy);
					const int64_t dx = b.x - a.x, dy = b.y - a.y;
					const int64_t reach = FIXED_TEXEL * ((dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy));
					read = values[e] + reach > 0;
					inside = inside && (values[e] > 0 || (values[e] == 0 && edge_takes_ties(a, b)));
				}
				if (!read)
					continue;
				const size_t k = (size_t)y * w + (size_t)x;
				if (reader[k] == NONE)
					reader[k] = t;
				if (!inside || map->owner[k] != NONE)
					continue;
				map->owner[k] = t;
				++map->owned_count;
				/* The edge opposite a corner gives that corner's weight. */
				const float weight_p1 = (float)((double)values[2] / (double)area);
				const float weight_p2 = (float)((double)values[0] / (double)area);
				weights[2 * k] = swapped ? weight_p2 : weight_p1;
				weights[2 * k + 1] = swapped ? weight_p1 : weight_p2;
			}
	}
}

/* The nearest owned texel of the same chart as `reader`, within
 * BORDER_REACH texels; the first in row order on a tie. */
static uint32_t nearest_owned(const EmissiveLightmap* map, uint32_t x, uint32_t y, uint32_t reader) {
	const int32_t chart = map->in->charts[reader];
	uint32_t best = NONE;
	int best_distance = INT32_MAX;
	for (int dy = -BORDER_REACH; dy <= BORDER_REACH; ++dy)
		for (int dx = -BORDER_REACH; dx <= BORDER_REACH; ++dx) {
			const int64_t nx = (int64_t)x + dx, ny = (int64_t)y + dy;
			if (nx < 0 || ny < 0 || nx >= map->width || ny >= map->height)
				continue;
			const size_t k = (size_t)ny * map->width + (size_t)nx;
			const int distance = dx * dx + dy * dy;
			if (map->owner[k] != NONE && map->in->charts[map->owner[k]] == chart &&
				distance < best_distance) {
				best = (uint32_t)k;
				best_distance = distance;
			}
		}
	return best;
}

EmissiveLightmap* emissive_lightmap_layout(const EmissiveLightmapInput* input,
										   AeronFlightEmissiveLight* light) {
	EmissiveLightmap* map = calloc(1, sizeof *map);
	if (!map)
		return NULL;
	map->in = input;
	map->width = light->width;
	map->height = light->height;
	map->tiles_x = light->width / TILE;
	map->tiles_y = light->height / TILE;
	const size_t texels = (size_t)map->width * map->height;
	float* weights = malloc(texels * 2 * sizeof *weights);
	uint32_t* reader = malloc(texels * sizeof *reader);
	map->owner = malloc(texels * sizeof *map->owner);
	map->source = malloc(texels * sizeof *map->source);
	map->point = calloc(texels * 3, sizeof *map->point);
	map->normal = calloc(texels * 3, sizeof *map->normal);
	map->tile_of = malloc((size_t)map->tiles_x * map->tiles_y * sizeof *map->tile_of);
	light->tiles = malloc(((size_t)map->tiles_x * map->tiles_y + 1) * sizeof *light->tiles);
	light->tile_count = 0;
	bool ok = weights && reader && map->owner && map->source && map->point && map->normal && map->tile_of &&
			  light->tiles;
	if (ok) {
		memset(reader, 0xFF, texels * sizeof *reader);
		memset(map->owner, 0xFF, texels * sizeof *map->owner);
		find_owners(map, light, weights, reader);
	}
	const AeronGltfModel* render = input->render;
	for (size_t k = 0; ok && k < texels; ++k) {
		const uint32_t x = (uint32_t)(k % map->width), y = (uint32_t)(k / map->width);
		const uint32_t t = map->owner[k];
		map->source[k] = t != NONE           ? (uint32_t)k
						 : reader[k] != NONE ? nearest_owned(map, x, y, reader[k])
											 : NONE;
		if (t == NONE)
			continue;
		const float w1 = weights[2 * k], w2 = weights[2 * k + 1], w0 = 1.0f - w1 - w2;
		const AeronGltfVertex* c0 = emissive_corner(render, t, 0);
		const AeronGltfVertex* c1 = emissive_corner(render, t, 1);
		const AeronGltfVertex* c2 = emissive_corner(render, t, 2);
		float* p = &map->point[3 * k];
		float* n = &map->normal[3 * k];
		for (int i = 0; i < 3; ++i) {
			p[i] = w0 * c0->pos[i] + w1 * c1->pos[i] + w2 * c2->pos[i];
			n[i] = w0 * c0->normal[i] + w1 * c1->normal[i] + w2 * c2->normal[i];
		}
		const float length = sqrtf(dot3(n, n));
		if (length > 0.0f)
			for (int i = 0; i < 3; ++i)
				n[i] /= length;
	}

	/* List the tiles that some triangle reads, each with the box of the
	 * points that its texels take their light from. */
	if (ok) {
		map->tile_box = malloc(((size_t)map->tiles_x * map->tiles_y + 1) * 6 * sizeof *map->tile_box);
		ok = map->tile_box != NULL;
	}
	for (uint32_t ty = 0; ok && ty < map->tiles_y; ++ty)
		for (uint32_t tx = 0; tx < map->tiles_x; ++tx) {
			bool any = false;
			float* box = &map->tile_box[6 * (size_t)light->tile_count];
			for (int i = 0; i < 3; ++i) {
				box[i] = INFINITY;
				box[3 + i] = -INFINITY;
			}
			for (uint32_t y = ty * TILE; y < (ty + 1) * TILE; ++y)
				for (uint32_t x = tx * TILE; x < (tx + 1) * TILE; ++x) {
					const size_t k = (size_t)y * map->width + x;
					any = any || reader[k] != NONE;
					if (map->source[k] == NONE)
						continue;
					const float* p = &map->point[3 * (size_t)map->source[k]];
					for (int i = 0; i < 3; ++i) {
						box[i] = p[i] < box[i] ? p[i] : box[i];
						box[3 + i] = p[i] > box[3 + i] ? p[i] : box[3 + i];
					}
				}
			map->tile_of[ty * map->tiles_x + tx] = any ? light->tile_count : NONE;
			if (any)
				light->tiles[light->tile_count++] =
					(AeronFlightEmissiveTile) { (uint16_t)tx, (uint16_t)ty, 0, 0 };
		}
	map->tile_count = light->tile_count;

	/* Find the emitters that reach each tile. */
	const EmissiveEmitters* emitters = input->emitters;
	if (ok) {
		map->reach_first = calloc((size_t)map->tile_count + 1, sizeof *map->reach_first);
		ok = map->reach_first != NULL;
	}
	uint32_t capacity = 0;
	const float floor_distance = 0.5f * input->texel;
	for (uint32_t i = 0; ok && i < map->tile_count; ++i) {
		const float* box = &map->tile_box[6 * (size_t)i];
		map->reach_first[i + 1] = map->reach_first[i];
		if (!(box[0] <= box[3]))
			continue;
		for (uint32_t e = 0; ok && e < emitters->count; ++e) {
			const float bound = emissive_emitter_bound(emitters, e, box, box + 3, floor_distance);
			if (!(bound >= EMISSIVE_LIGHT_THRESHOLD))
				continue;
			const uint32_t n = map->reach_first[i + 1];
			if (n == capacity) {
				capacity = capacity ? 2 * capacity : 4096;
				uint32_t* grown = realloc(map->reach, capacity * sizeof *grown);
				float* grown_bound = grown ? realloc(map->reach_bound, capacity * sizeof *grown_bound) : NULL;
				if (grown)
					map->reach = grown;
				if (grown_bound)
					map->reach_bound = grown_bound;
				ok = grown && grown_bound;
				if (!ok)
					break;
			}
			map->reach[n] = e;
			map->reach_bound[n] = bound;
			map->reach_first[i + 1]++;
		}
	}
	free(weights);
	free(reader);
	if (!ok) {
		emissive_lightmap_free(map);
		return NULL;
	}
	return map;
}

void emissive_lightmap_free(EmissiveLightmap* map) {
	if (!map)
		return;
	free(map->owner);
	free(map->source);
	free(map->point);
	free(map->normal);
	free(map->tile_box);
	free(map->tile_of);
	free(map->reach_first);
	free(map->reach);
	free(map->reach_bound);
	free(map);
}

uint32_t emissive_lightmap_texel_count(const EmissiveLightmap* map) { return map->owned_count; }

uint64_t emissive_lightmap_data_estimate(const EmissiveLightmap* map) {
	uint64_t bytes = 0;
	for (uint32_t i = 0; i < map->tile_count; ++i)
		for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r)
			bytes +=
				4ull * Aeron_FlightEmissiveLightEntryWords(map->in->emitters->block[map->reach[r]].channels);
	return bytes;
}

/* ---- The light ----------------------------------------------------------- */

typedef struct BakeJob {
	EmissiveLightmap* map;
	const AeronFlightEmissiveLight* light;
	/* Per entry r of reach: where its values start in `raw` and `filtered`,
	 * 64 per channel. */
	size_t* offset;
	float* raw;
	float* filtered;
	uint64_t* rays; /* per tile */
	volatile int failed;
} BakeJob;

/* Moves a texel's point out of a wall: when one of 8 rays in the plane of
 * its triangle, one texel long, first hits the back of a triangle, the
 * point moves 1 mm past the nearest such hit. */
static void leave_walls(const EmissiveLightmapInput* in, uint32_t t, const float front[3], float texel,
						uint32_t shown, float p[3], uint64_t* rays) {
	float u[3], v[3];
	const float* axis = fabsf(front[0]) < 0.9f ? (const float[3]) { 1.0f, 0.0f, 0.0f }
											   : (const float[3]) { 0.0f, 1.0f, 0.0f };
	u[0] = front[1] * axis[2] - front[2] * axis[1];
	u[1] = front[2] * axis[0] - front[0] * axis[2];
	u[2] = front[0] * axis[1] - front[1] * axis[0];
	const float length = sqrtf(dot3(u, u));
	for (int i = 0; i < 3; ++i)
		u[i] /= length;
	v[0] = front[1] * u[2] - front[2] * u[1];
	v[1] = front[2] * u[0] - front[0] * u[2];
	v[2] = front[0] * u[1] - front[1] * u[0];
	float best = INFINITY, best_direction[3] = { 0.0f, 0.0f, 0.0f };
	for (int r = 0; r < WALL_RAYS; ++r) {
		const float angle = (float)(2.0 * PI * r / WALL_RAYS);
		const float cs = cosf(angle), sn = sinf(angle);
		const float direction[3] = { cs * u[0] + sn * v[0], cs * u[1] + sn * v[1], cs * u[2] + sn * v[2] };
		EmissiveHit hit;
		++*rays;
		if (!emissive_trace_closest(in->tracer, p, direction, texel, shown, &hit) || hit.triangle == t ||
			!(hit.distance < best))
			continue;
		float hit_front[3];
		emissive_triangle_front(in->render, hit.triangle, hit_front);
		if (dot3(direction, hit_front) > 0.0f) {
			best = hit.distance;
			memcpy(best_direction, direction, sizeof best_direction);
		}
	}
	if (best < INFINITY)
		for (int i = 0; i < 3; ++i)
			p[i] += (best + LIFT) * best_direction[i];
}

static void bake_tile(void* context, int index) {
	BakeJob* job = context;
	EmissiveLightmap* map = job->map;
	const EmissiveLightmapInput* in = map->in;
	const EmissiveEmitters* emitters = in->emitters;
	const AeronFlightEmissiveTile* tile = &job->light->tiles[index];
	const uint32_t first = map->reach_first[index], count = map->reach_first[index + 1] - first;
	if (!count)
		return;
	/* One array holds the cell bounds of every emitter, each at its cells'
	 * indices. */
	float* bounds = malloc(((size_t)emitters->cell_count + 1) * sizeof *bounds);
	float* sums = malloc(count * sizeof *sums);
	uint32_t* samples = malloc(count * sizeof *samples);
	if (!bounds || !sums || !samples) {
		job->failed = 1;
		free(bounds);
		free(sums);
		free(samples);
		return;
	}
	const float* box = &map->tile_box[6 * (size_t)index];
	const float floor_bound = 0.25f * in->texel * in->texel;
	float total = 0.0f;
	for (uint32_t r = 0; r < count; ++r)
		total += map->reach_bound[first + r];
	for (uint32_t r = 0; r < count; ++r) {
		const uint32_t e = map->reach[first + r];
		sums[r] = cell_bounds(emitters, e, box, box + 3, floor_bound, bounds);
		const float share = (float)SAMPLES * map->reach_bound[first + r] / total;
		samples[r] = share > (float)MIN_SAMPLES ? (uint32_t)lroundf(share) : MIN_SAMPLES;
	}
	EmissiveRandom random = emissive_random_seed((uint64_t)index, 0xD1EC7);
	uint64_t rays = 0;
	for (uint32_t y = 0; y < TILE; ++y)
		for (uint32_t x = 0; x < TILE; ++x) {
			const size_t k = (size_t)(tile->y * TILE + y) * map->width + tile->x * TILE + x;
			const uint32_t t = map->owner[k];
			if (t == NONE)
				continue;
			float front[3], p[3];
			emissive_triangle_front(in->render, t, front);
			memcpy(p, &map->point[3 * k], sizeof p);
			const float texel = in->texel * (float)(1u << (in->scales[t] & 3u));
			const uint32_t receiver = part_bit(in->parts[t]);
			leave_walls(in, t, front, texel, receiver, p, &rays);
			for (int i = 0; i < 3; ++i)
				p[i] += LIFT * front[i];
			const float floor_squared = 0.25f * texel * texel;
			for (uint32_t r = 0; r < count; ++r) {
				const uint32_t e = map->reach[first + r];
				const uint32_t shown = receiver | part_bit(emitters->block[e].part);
				double sum[3] = { 0.0, 0.0, 0.0 };
				for (uint32_t s = 0; s < samples[r]; ++s) {
					const float u_cell = ((float)s + emissive_random_float(&random)) / (float)samples[r];
					const float u_point = emissive_random_float(&random);
					float factor;
					const EmissivePoint* point = pick(emitters, e, bounds, sums[r], u_cell, u_point, &factor);
					const float g = transfer(in->tracer, p, front, &map->normal[3 * k], point, shown,
											 floor_squared, &rays);
					if (!(g > 0.0f))
						continue;
					for (int c = 0; c < 3; ++c)
						sum[c] += (double)point->value[c] * factor * g;
				}
				const uint32_t channels = emitters->block[e].channels;
				float* out = &job->raw[job->offset[first + r]];
				for (uint32_t c = 0; c < channels; ++c)
					out[c * TILE_TEXELS + y * TILE + x] = (float)(sum[c] / samples[r]);
			}
		}
	job->rays[index] = rays;
	free(bounds);
	free(sums);
	free(samples);
}

/* The entry of emitter e in tile `tile`, or NONE. */
static uint32_t find_entry(const EmissiveLightmap* map, uint32_t tile, uint32_t e) {
	if (tile == NONE)
		return NONE;
	uint32_t lo = map->reach_first[tile], hi = map->reach_first[tile + 1];
	while (lo < hi) {
		const uint32_t mid = lo + (hi - lo) / 2;
		if (map->reach[mid] < e)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < map->reach_first[tile + 1] && map->reach[lo] == e ? lo : NONE;
}

/* The value of texel k in `values`, from one emitter's entries in the
 * tiles around `tile`: around[3 * (dy + 1) + dx + 1] is its entry in the
 * tile at (dx, dy) from `tile`, or NONE. */
static float around_value(const BakeJob* job, const float* values, const uint32_t around[9],
						  const AeronFlightEmissiveTile* tile, size_t k, uint32_t channel) {
	const EmissiveLightmap* map = job->map;
	const uint32_t x = (uint32_t)(k % map->width), y = (uint32_t)(k / map->width);
	const int dx = (int)(x / TILE) - (int)tile->x, dy = (int)(y / TILE) - (int)tile->y;
	if (dx < -1 || dx > 1 || dy < -1 || dy > 1)
		return 0.0f;
	const uint32_t entry = around[3 * (dy + 1) + dx + 1];
	return entry == NONE ? 0.0f
						 : values[job->offset[entry] + channel * TILE_TEXELS + (y % TILE) * TILE + x % TILE];
}

/* Finds emitter e's entries in the 3 x 3 tiles around `tile`, for
 * around_value. */
static void tile_around(const EmissiveLightmap* map, const AeronFlightEmissiveTile* tile, uint32_t e,
						uint32_t around[9]) {
	for (int dy = -1; dy <= 1; ++dy)
		for (int dx = -1; dx <= 1; ++dx) {
			const int64_t tx = (int64_t)tile->x + dx, ty = (int64_t)tile->y + dy;
			const bool inside = tx >= 0 && ty >= 0 && tx < map->tiles_x && ty < map->tiles_y;
			around[3 * (dy + 1) + dx + 1] =
				inside ? find_entry(map, map->tile_of[(size_t)ty * map->tiles_x + (size_t)tx], e) : NONE;
		}
}

/* The noise filter: a 3x3 tent over the texels of the same chart whose
 * normals are within 30 degrees. */
static void filter_tile(void* context, int index) {
	BakeJob* job = context;
	const EmissiveLightmap* map = job->map;
	const AeronFlightEmissiveTile* tile = &job->light->tiles[index];
	const int32_t* charts = map->in->charts;
	for (uint32_t r = map->reach_first[index]; r < map->reach_first[index + 1]; ++r) {
		const uint32_t e = map->reach[r];
		const uint32_t channels = map->in->emitters->block[e].channels;
		uint32_t around[9];
		tile_around(map, tile, e, around);
		for (uint32_t y = 0; y < TILE; ++y)
			for (uint32_t x = 0; x < TILE; ++x) {
				const uint32_t gx = tile->x * TILE + x, gy = tile->y * TILE + y;
				const size_t k = (size_t)gy * map->width + gx;
				const uint32_t t = map->owner[k];
				if (t == NONE)
					continue;
				float sum[3] = { 0.0f, 0.0f, 0.0f }, weight = 0.0f;
				for (int dy = -1; dy <= 1; ++dy)
					for (int dx = -1; dx <= 1; ++dx) {
						const int64_t nx = (int64_t)gx + dx, ny = (int64_t)gy + dy;
						if (nx < 0 || ny < 0 || nx >= map->width || ny >= map->height)
							continue;
						const size_t n = (size_t)ny * map->width + (size_t)nx;
						if (map->owner[n] == NONE || charts[map->owner[n]] != charts[t] ||
							dot3(&map->normal[3 * n], &map->normal[3 * k]) < FILTER_COS)
							continue;
						const float w = (float)((2 - abs(dx)) * (2 - abs(dy)));
						for (uint32_t c = 0; c < channels; ++c)
							sum[c] += w * around_value(job, job->raw, around, tile, n, c);
						weight += w;
					}
				for (uint32_t c = 0; c < channels; ++c)
					job->filtered[job->offset[r] + c * TILE_TEXELS + y * TILE + x] = sum[c] / weight;
			}
	}
}

/* Gives each border texel the filtered light of its source texel. */
static void fill_tile(void* context, int index) {
	BakeJob* job = context;
	const EmissiveLightmap* map = job->map;
	const AeronFlightEmissiveTile* tile = &job->light->tiles[index];
	for (uint32_t r = map->reach_first[index]; r < map->reach_first[index + 1]; ++r) {
		const uint32_t e = map->reach[r];
		const uint32_t channels = map->in->emitters->block[e].channels;
		uint32_t around[9];
		tile_around(map, tile, e, around);
		for (uint32_t y = 0; y < TILE; ++y)
			for (uint32_t x = 0; x < TILE; ++x) {
				const size_t k = (size_t)(tile->y * TILE + y) * map->width + tile->x * TILE + x;
				if (map->owner[k] != NONE || map->source[k] == NONE)
					continue;
				for (uint32_t c = 0; c < channels; ++c)
					job->filtered[job->offset[r] + c * TILE_TEXELS + y * TILE + x] =
						around_value(job, job->filtered, around, tile, map->source[k], c);
			}
	}
}

/* Converts a value of at least 0 to fp16, rounding to nearest even and
 * clamping to the largest finite fp16. */
static uint16_t half(float value) {
	if (!(value > 0.0f))
		return 0;
	if (value >= 65504.0f)
		return 0x7BFF;
	uint32_t bits;
	memcpy(&bits, &value, 4);
	const int exponent = (int)((bits >> 23) & 0xFF) - 127 + 15;
	uint32_t mantissa = bits & 0x7FFFFF;
	if (exponent <= 0) {
		if (exponent < -10)
			return 0;
		mantissa |= 0x800000;
		const int shift = 14 - exponent;
		uint32_t h = mantissa >> shift;
		const uint32_t rest = mantissa & ((1u << shift) - 1), middle = 1u << (shift - 1);
		if (rest > middle || (rest == middle && (h & 1)))
			++h;
		return (uint16_t)h;
	}
	uint32_t h = (uint32_t)exponent << 10 | mantissa >> 13;
	const uint32_t rest = mantissa & 0x1FFF;
	if (rest > 0x1000 || (rest == 0x1000 && (h & 1)))
		++h;
	return (uint16_t)h;
}

bool emissive_lightmap_bake(EmissiveLightmap* map, AeronFlightEmissiveLight* light,
							EmissiveLightmapReport* report) {
	const EmissiveEmitters* emitters = map->in->emitters;
	const uint32_t entries = map->reach_first[map->tile_count];
	BakeJob job = { .map = map, .light = light };
	job.offset = malloc(((size_t)entries + 1) * sizeof *job.offset);
	job.rays = calloc((size_t)map->tile_count + 1, sizeof *job.rays);
	size_t values = 0;
	for (uint32_t r = 0; job.offset && r < entries; ++r) {
		job.offset[r] = values;
		values += (size_t)TILE_TEXELS * emitters->block[map->reach[r]].channels;
	}
	job.raw = calloc(values + 1, sizeof *job.raw);
	job.filtered = calloc(values + 1, sizeof *job.filtered);
	bool ok = job.offset && job.rays && job.raw && job.filtered;
	if (ok) {
		envmap_parallel_for((int)map->tile_count, map->in->jobs, bake_tile, &job);
		envmap_parallel_for((int)map->tile_count, map->in->jobs, filter_tile, &job);
		envmap_parallel_for((int)map->tile_count, map->in->jobs, fill_tile, &job);
		ok = !job.failed;
	}
	for (uint32_t i = 0; i < map->tile_count; ++i)
		report->rays += job.rays[i];

	/* Keep the entries whose light reaches the threshold somewhere in their
	 * tile, and write their data. */
	if (ok) {
		light->entries = malloc(((size_t)entries + 1) * sizeof *light->entries);
		light->data = malloc((values / 2 + 1) * sizeof *light->data);
		ok = light->entries && light->data;
	}
	light->entry_count = 0;
	light->data_words = 0;
	for (uint32_t i = 0; ok && i < map->tile_count; ++i) {
		AeronFlightEmissiveTile* tile = &light->tiles[i];
		tile->entry_first = light->entry_count;
		for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r) {
			const uint32_t e = map->reach[r];
			const uint32_t channels = emitters->block[e].channels;
			const float* v = &job.filtered[job.offset[r]];
			float most = 0.0f;
			for (uint32_t k = 0; k < TILE_TEXELS * channels; ++k)
				most = v[k] > most ? v[k] : most;
			if (!(most * emitters->emitters[e].peak >= EMISSIVE_LIGHT_THRESHOLD))
				continue;
			light->entries[light->entry_count++] = (AeronFlightEmissiveEntry) { e, light->data_words };
			for (uint32_t k = 0; k < TILE_TEXELS * channels; k += 2)
				light->data[light->data_words++] = (uint32_t)half(v[k]) | (uint32_t)half(v[k + 1]) << 16;
		}
		tile->entry_count = light->entry_count - tile->entry_first;
	}
	report->entries = light->entry_count;
	free(job.offset);
	free(job.rays);
	free(job.raw);
	free(job.filtered);
	return ok;
}
