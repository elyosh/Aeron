#include "emissive_light_lightmap.h"

#include "emissive_light_compress.h"
#include "emissive_light_denoise.h"
#include "emissive_light_gpu_bake.h"
#include "emissive_light_model.h"
#include "emissive_light_tree.h"
#include "envmap.h"

#include "aeron/time.h"
#include "tool_log.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846
/* Rays leave a surface this far in front of it, in metres, and stop this
 * short of the point that they aim at. It is much smaller than the lamps'
 * sides, which can be 0.25 mm tall and light the surface next to them. */
#define LIFT 0.00005f
/* Each texel takes about SAMPLES samples, shared between the emitters that
 * reach its tile by the estimate of the light that each one gives it. Each
 * emitter that can light the texel gets at least MIN_SAMPLES. On the GPU,
 * the denoiser removes the noise of GPU_SAMPLES samples better than the
 * blur removes the noise of SAMPLES. */
#define SAMPLES 1024u
#define GPU_SAMPLES 256u
#define MIN_SAMPLES 4u
/* The reach test takes this many triangles at a time. */
#define REACH_CHUNK 64u
/* A texel inside a wall is found with this many rays in its plane. */
#define WALL_RAYS 8
/* Shadow rays start from the smooth surface when the light is within about
 * this cosine of grazing the surface (see transfer). It is the default of
 * Cycles' shadow_terminator_geometry_offset. */
#define TERMINATOR_OFFSET 0.1f
/* The noise filter mixes texels whose normals are within 30 degrees. */
#define FILTER_COS 0.8660254f

#define TILE AERON_FLIGHT_EMISSIVE_LIGHT_TILE
#define TILE_TEXELS AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS
#define NONE UINT32_MAX

static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

static uint32_t part_bit(uint8_t slot) { return slot < EMISSIVE_TRACE_MAX_PARTS ? 1u << slot : 0u; }

static float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

static void sub3(const float a[3], const float b[3], float out[3]) {
	for (int i = 0; i < 3; ++i)
		out[i] = a[i] - b[i];
}

/* dot(a - b, c - d). */
static float dot_sub(const float a[3], const float b[3], const float c[3], const float d[3]) {
	float x[3], y[3];
	sub3(a, b, x);
	sub3(c, d, y);
	return dot3(x, y);
}

/* The offset from the point of triangle t with corner weights (u, v, w) to
 * the smooth surface that its corner normals describe, as Cycles'
 * shadow_ray_smooth_surface_offset finds it (Hanika, "Hacking the Shadow
 * Terminator", 2021): a parabola through the corners, at least the height
 * that the corners' tangent planes allow. `front` is the triangle's front
 * face. */
static void smooth_offset(const AeronGltfModel* render, uint32_t t, float u, float v, float w,
						  const float front[3], float out[3]) {
	const float *V[3], *N[3];
	for (uint32_t c = 0; c < 3; ++c) {
		V[c] = emissive_corner(render, t, c)->pos;
		N[c] = emissive_corner(render, t, c)->normal;
	}
	float P[3], n[3];
	for (int i = 0; i < 3; ++i) {
		P[i] = V[0][i] * u + V[1][i] * v + V[2][i] * w;
		n[i] = N[0][i] * u + N[1][i] * v + N[2][i] * w;
	}
	/* The parabola. */
	const float a = dot_sub(N[2], N[0], V[0], V[2]);
	const float b = dot_sub(N[2], N[1], V[1], V[2]);
	const float c = dot_sub(N[1], N[0], V[1], V[0]);
	float h = a * u * (u - 1.0f) + (a + b + c) * u * v + b * v * (v - 1.0f);
	float edge[3], to_p[3];
	if (dot3(n, front) > 0.0f) {
		/* The envelope of the corners' tangent planes. */
		float hc[3];
		for (int k = 0; k < 3; ++k) {
			float best = 0.0f;
			for (int j = 0; j < 3; ++j)
				if (j != k) {
					sub3(V[j], V[k], edge);
					best = fmaxf(best, dot3(edge, N[k]));
				}
			sub3(V[k], P, to_p);
			hc[k] = fmaxf(dot3(to_p, N[k]) + best, 0.0f);
		}
		h = fmaxf(fminf(fminf(hc[0], hc[1]), hc[2]), h * 0.5f);
	} else {
		float hc[3];
		for (int k = 0; k < 3; ++k) {
			float best = 0.0f;
			for (int j = 0; j < 3; ++j)
				if (j != k) {
					sub3(V[k], V[j], edge);
					best = fmaxf(best, dot3(edge, N[k]));
				}
			sub3(P, V[k], to_p);
			hc[k] = fmaxf(dot3(to_p, N[k]) + best, 0.0f);
		}
		h = fminf(-fminf(fminf(hc[0], hc[1]), hc[2]), h * 0.5f);
	}
	for (int i = 0; i < 3; ++i)
		out[i] = n[i] * h;
}

/* The light that point x of an emitter gives the receiver at `surface`, for
 * a unit of x's value: cos at x * cos at the receiver / (pi * d^2), with d^2
 * at least floor_squared. Zero when either side faces away, or when
 * something is in the way. `front` is the receiver's triangle's front face,
 * `shading` its normal there, and `smooth` its smooth_offset there.
 *
 * The shadow ray starts as in Cycles (shadow_ray_offset). On a low-poly
 * curved surface, the neighbouring triangles would shadow the light that
 * the smooth normal receives at grazing angles, and each triangle would
 * show as a band. So when the light is within about TERMINATOR_OFFSET (a
 * cosine) of grazing the shading normal or the triangle, or behind the
 * triangle, the ray starts on the smooth surface instead. A ray toward the
 * front of the triangle can't hit the triangle; Cycles skips it, and here
 * the ray leaves LIFT in front of it. A ray toward the back of the triangle
 * can hit it. */
static float transfer(const EmissiveTracer* tracer, const float surface[3], const float front[3],
					  const float shading[3], const float smooth[3], const EmissivePoint* x, uint32_t shown,
					  float floor_squared, uint64_t* rays) {
	float w[3] = { x->pos[0] - surface[0], x->pos[1] - surface[1], x->pos[2] - surface[2] };
	const float d2 = dot3(w, w);
	if (!(d2 > 0.0f))
		return 0.0f;
	const float d = sqrtf(d2);
	for (int i = 0; i < 3; ++i)
		w[i] /= d;
	float cos_x = -dot3(w, x->normal);
	cos_x = x->two_sided ? fabsf(cos_x) : cos_x;
	const float cos_receiver = dot3(w, shading);
	if (!(cos_x > 0.0f) || !(cos_receiver > 0.0f))
		return 0.0f;
	++*rays;
	const float facing = dot3(w, front);
	const float amount = cos_receiver < TERMINATOR_OFFSET
							 ? clamp01(2.0f - (facing + cos_receiver) / TERMINATOR_OFFSET)
							 : clamp01(1.0f - facing / TERMINATOR_OFFSET);
	float origin[3];
	for (int i = 0; i < 3; ++i)
		origin[i] = surface[i] + amount * smooth[i];
	if (facing > 0.0f) {
		for (int i = 0; i < 3; ++i)
			origin[i] += LIFT * front[i];
	} else if (!(amount * dot3(smooth, front) > LIFT)) {
		/* The ray would cross the triangle where it starts. */
		return 0.0f;
	}
	float ray[3] = { x->pos[0] - origin[0], x->pos[1] - origin[1], x->pos[2] - origin[2] };
	const float length = sqrtf(dot3(ray, ray));
	for (int i = 0; i < 3; ++i)
		ray[i] /= length;
	if (length > 2.0f * LIFT && emissive_trace_occluded(tracer, origin, ray, length - LIFT, shown))
		return 0.0f;
	return (float)(cos_x * cos_receiver / (PI * (d2 > floor_squared ? d2 : floor_squared)));
}

/* ---- The reach test ------------------------------------------------------ */

typedef struct ReachJob {
	const EmissiveLightmapInput* in;
	uint8_t* wanted;
	uint32_t triangle_count;
} ReachJob;

static void reach_chunk(void* context, int index) {
	ReachJob* job = context;
	const EmissiveLightmapInput* in = job->in;
	const EmissiveEmitters* emitters = in->emitters;
	const float floor_distance = 0.5f * in->texel;
	const uint32_t first = (uint32_t)index * REACH_CHUNK;
	const uint32_t end =
		first + REACH_CHUNK < job->triangle_count ? first + REACH_CHUNK : job->triangle_count;
	for (uint32_t t = first; t < end; ++t) {
		if (!job->wanted[t])
			continue;
		const AeronGltfVertex* c[3] = { emissive_corner(in->render, t, 0), emissive_corner(in->render, t, 1),
										emissive_corner(in->render, t, 2) };
		float lo[3], hi[3];
		for (int i = 0; i < 3; ++i) {
			lo[i] = fminf(c[0]->pos[i], fminf(c[1]->pos[i], c[2]->pos[i]));
			hi[i] = fmaxf(c[0]->pos[i], fmaxf(c[1]->pos[i], c[2]->pos[i]));
		}
		bool reached = false;
		for (uint32_t e = 0; e < emitters->count && !reached; ++e)
			reached = emissive_emitter_bound(emitters, e, lo, hi, floor_distance) >= EMISSIVE_LIGHT_THRESHOLD;
		job->wanted[t] = reached;
	}
}

void emissive_reach_test(const EmissiveLightmapInput* input, uint8_t* wanted) {
	const uint32_t triangle_count = input->render->index_count / 3;
	const uint32_t chunks = (triangle_count + REACH_CHUNK - 1) / REACH_CHUNK;
	ReachJob job = { .in = input, .wanted = wanted, .triangle_count = triangle_count };
	envmap_parallel_for((int)chunks, input->jobs, reach_chunk, &job);
}

/* ---- Layout -------------------------------------------------------------- */

struct EmissiveLightmap {
	const EmissiveLightmapInput* in;
	uint32_t width, height, tiles_x, tiles_y;
	/* Per texel. */
	uint32_t* owner; /* its triangle (find_owners), or NONE when no triangle reads it */
	float* point;    /* [3] the point of an owned texel */
	float* normal;   /* [3] its vertex normal */
	float* smooth;   /* [3] its smooth_offset */
	uint32_t owned_count;
	/* Per tile of the block: its box, and the emitters that reach it in
	 * order, [reach_first[i], reach_first[i + 1]) of reach. */
	float* tile_box;   /* [6] */
	uint32_t* tile_of; /* per tile of the grid: its index, or NONE */
	uint32_t* reach_first;
	uint32_t* reach;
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

/* The weights of corners b and c of triangle (a, b, c) at its point nearest
 * p, in 2D (Ericson, "Real-Time Collision Detection", 5.1.5). */
static void nearest_weights(const double a[2], const double b[2], const double c[2], const double p[2],
							double* wb, double* wc) {
	const double ab[2] = { b[0] - a[0], b[1] - a[1] }, ac[2] = { c[0] - a[0], c[1] - a[1] };
	const double ap[2] = { p[0] - a[0], p[1] - a[1] };
	const double d1 = ab[0] * ap[0] + ab[1] * ap[1], d2 = ac[0] * ap[0] + ac[1] * ap[1];
	*wb = *wc = 0.0;
	if (d1 <= 0.0 && d2 <= 0.0)
		return;
	const double bp[2] = { p[0] - b[0], p[1] - b[1] };
	const double d3 = ab[0] * bp[0] + ab[1] * bp[1], d4 = ac[0] * bp[0] + ac[1] * bp[1];
	if (d3 >= 0.0 && d4 <= d3) {
		*wb = 1.0;
		return;
	}
	const double vc = d1 * d4 - d3 * d2;
	if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
		*wb = d1 / (d1 - d3);
		return;
	}
	const double cp[2] = { p[0] - c[0], p[1] - c[1] };
	const double d5 = ab[0] * cp[0] + ab[1] * cp[1], d6 = ac[0] * cp[0] + ac[1] * cp[1];
	if (d6 >= 0.0 && d5 <= d6) {
		*wc = 1.0;
		return;
	}
	const double vb = d5 * d2 - d1 * d6;
	if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
		*wc = d2 / (d2 - d6);
		return;
	}
	const double va = d3 * d6 - d5 * d4;
	if (va <= 0.0 && d4 - d3 >= 0.0 && d5 - d6 >= 0.0) {
		*wc = (d4 - d3) / ((d4 - d3) + (d5 - d6));
		*wb = 1.0 - *wc;
		return;
	}
	const double scale = 1.0 / (va + vb + vc);
	*wb = vb * scale;
	*wc = vc * scale;
}

/* Finds each texel's owner and the weights of the owner's corners at its
 * point, and records the first triangle that reads each texel. A texel
 * belongs to the triangle that holds its centre, or to the first one when
 * two do, and its point is its centre. A texel that bilinear filtering reads
 * but whose centre no triangle holds belongs to the first triangle that
 * reads it, and its point is that triangle's point nearest its centre. So
 * every texel that a triangle reads has its own light: the light at the
 * edge of the triangle, rather than a copy of a texel further away. */
static void find_owners(EmissiveLightmap* map, const AeronFlightEmissiveLight* light, float* weights,
						uint32_t* reader) {
	const uint32_t w = map->width, h = map->height;
	for (uint32_t t = 0; t < light->corner_count / 3; ++t) {
		const uint32_t* uv = &light->corner_uvs[3 * (size_t)t];
		if (uv[0] == AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV)
			continue;
		FixedPoint p[3];
		double corner[3][2];
		for (int c = 0; c < 3; ++c) {
			p[c] = (FixedPoint) { (int64_t)(uv[c] & 0xFFFFu) * w * 2, (int64_t)(uv[c] >> 16) * h * 2 };
			corner[c][0] = (double)p[c].x;
			corner[c][1] = (double)p[c].y;
		}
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
				if (reader[k] == NONE) {
					reader[k] = t;
					/* Until a triangle holds the centre, the first reader's
					 * nearest point stands for it. */
					if (!inside) {
						const double centre[2] = { (double)cx, (double)cy };
						double wb, wc;
						nearest_weights(corner[0], corner[1], corner[2], centre, &wb, &wc);
						weights[2 * k] = (float)wb;
						weights[2 * k + 1] = (float)wc;
					}
				}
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
	for (size_t k = 0; k < (size_t)w * h; ++k)
		if (map->owner[k] == NONE && reader[k] != NONE) {
			map->owner[k] = reader[k];
			++map->owned_count;
		}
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
	map->point = calloc(texels * 3, sizeof *map->point);
	map->normal = calloc(texels * 3, sizeof *map->normal);
	map->smooth = calloc(texels * 3, sizeof *map->smooth);
	map->tile_of = malloc((size_t)map->tiles_x * map->tiles_y * sizeof *map->tile_of);
	light->tiles = malloc(((size_t)map->tiles_x * map->tiles_y + 1) * sizeof *light->tiles);
	light->tile_count = 0;
	bool ok = weights && reader && map->owner && map->point && map->normal && map->smooth && map->tile_of &&
			  light->tiles;
	if (ok) {
		memset(reader, 0xFF, texels * sizeof *reader);
		memset(map->owner, 0xFF, texels * sizeof *map->owner);
		find_owners(map, light, weights, reader);
	}
	const AeronGltfModel* render = input->render;
	for (size_t k = 0; ok && k < texels; ++k) {
		const uint32_t t = map->owner[k];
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
		float front[3];
		emissive_triangle_front(render, t, front);
		smooth_offset(render, t, w0, w1, w2, front, &map->smooth[3 * k]);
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
					if (map->owner[k] == NONE)
						continue;
					const float* p = &map->point[3 * k];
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
				ok = grown != NULL;
				if (!ok)
					break;
				map->reach = grown;
			}
			map->reach[n] = e;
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
	free(map->point);
	free(map->normal);
	free(map->smooth);
	free(map->tile_box);
	free(map->tile_of);
	free(map->reach_first);
	free(map->reach);
	free(map);
}

uint32_t emissive_lightmap_texel_count(const EmissiveLightmap* map) { return map->owned_count; }

uint64_t emissive_lightmap_data_estimate(const EmissiveLightmap* map) {
	uint64_t bytes = 0;
	for (uint32_t i = 0; i < map->tile_count; ++i)
		for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r)
			bytes += map->in->emitters->block[map->reach[r]].channels == 3
						 ? AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES
						 : AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES;
	return bytes;
}

/* ---- The light ----------------------------------------------------------- */

typedef struct BakeJob {
	EmissiveLightmap* map;
	const AeronFlightEmissiveLight* light;
	/* Per entry r of reach: where its values start in `raw` and `filtered`,
	 * 64 per channel. The denoiser works in place, so on the GPU both are
	 * the same. */
	size_t* offset;
	float* raw;
	float* filtered;
	uint64_t* rays; /* per tile */
	volatile int failed;
	/* The texels of a batch of the GPU light step. */
	uint32_t gpu_first;
	EmissiveGpuTexel* gpu_texels;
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
	uint32_t* samples = malloc(count * sizeof *samples);
	float* estimate = malloc(count * sizeof *estimate);
	EmissiveCut* cuts = malloc(count * sizeof *cuts);
	/* The picks of one emitter for one texel: at most SAMPLES. */
	double* u = malloc(SAMPLES * sizeof *u);
	double* chance = malloc(SAMPLES * sizeof *chance);
	const EmissivePoint** points = malloc(SAMPLES * sizeof *points);
	float* factors = malloc(SAMPLES * sizeof *factors);
	if (!samples || !estimate || !cuts || !u || !chance || !points || !factors) {
		free(samples);
		free(estimate);
		free(cuts);
		free(u);
		free(chance);
		free(points);
		free(factors);
		job->failed = 1;
		return;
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
			const float texel = in->texel * (float)(1u << in->scales[t]);
			const uint32_t receiver = part_bit(in->parts[t]);
			leave_walls(in, t, front, texel, receiver, p, &rays);
			const float floor_squared = 0.25f * texel * texel;
			const float* normal = &map->normal[3 * k];
			float total = 0.0f;
			for (uint32_t r = 0; r < count; ++r) {
				const uint32_t e = map->reach[first + r];
				estimate[r] = emitters->emitters[e].peak *
							  emissive_tree_estimate(emitters, e, p, normal, floor_squared, &cuts[r]);
				total += estimate[r];
			}
			for (uint32_t r = 0; r < count; ++r) {
				const float share = total > 0.0f ? (float)SAMPLES * estimate[r] / total : 0.0f;
				samples[r] = !(estimate[r] > 0.0f)        ? 0u
							 : share > (float)MIN_SAMPLES ? (uint32_t)lroundf(share)
														  : MIN_SAMPLES;
			}
			for (uint32_t r = 0; r < count; ++r) {
				const uint32_t e = map->reach[first + r];
				const uint32_t shown = receiver | part_bit(emitters->block[e].part);
				double sum[3] = { 0.0, 0.0, 0.0 };
				for (uint32_t s = 0; s < samples[r]; ++s)
					u[s] = ((double)s + emissive_random_double(&random)) / (double)samples[r];
				emissive_tree_pick_cut(emitters, &cuts[r], p, normal, floor_squared, samples[r], u, chance,
									   points, factors);
				for (uint32_t s = 0; s < samples[r]; ++s) {
					const EmissivePoint* point = points[s];
					const float factor = factors[s];
					if (!point)
						continue;
					const float g = transfer(in->tracer, p, front, normal, &map->smooth[3 * k], point, shown,
											 floor_squared, &rays);
					if (!(g > 0.0f))
						continue;
					for (int c = 0; c < 3; ++c)
						sum[c] += (double)point->value[c] * factor * g;
				}
				const uint32_t channels = emitters->block[e].channels;
				float* out = &job->raw[job->offset[first + r]];
				for (uint32_t c = 0; c < channels; ++c)
					out[c * TILE_TEXELS + y * TILE + x] = samples[r] ? (float)(sum[c] / samples[r]) : 0.0f;
			}
		}
	job->rays[index] = rays;
	free(samples);
	free(estimate);
	free(cuts);
	free(u);
	free(chance);
	free(points);
	free(factors);
}

/* ---- The light on the GPU ------------------------------------------------ */

/* Fills the texels of a tile of a batch for the GPU, as bake_tile sets them
 * up. A tile that no emitter reaches is left empty. */
static void gpu_texel_tile(void* context, int index) {
	BakeJob* job = context;
	const EmissiveLightmap* map = job->map;
	const EmissiveLightmapInput* in = map->in;
	const uint32_t i = job->gpu_first + (uint32_t)index;
	const AeronFlightEmissiveTile* tile = &job->light->tiles[i];
	EmissiveGpuTexel* texels = &job->gpu_texels[(size_t)index * TILE_TEXELS];
	memset(texels, 0, TILE_TEXELS * sizeof *texels);
	if (map->reach_first[i] == map->reach_first[i + 1])
		return;
	uint64_t rays = 0;
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		EmissiveGpuTexel* g = &texels[k];
		const size_t at = (size_t)(tile->y * TILE + k / TILE) * map->width + tile->x * TILE + k % TILE;
		const uint32_t t = map->owner[at];
		if (t == NONE)
			continue;
		emissive_triangle_front(in->render, t, g->front);
		memcpy(g->p, &map->point[3 * at], sizeof g->p);
		const float texel = in->texel * (float)(1u << in->scales[t]);
		g->receiver = part_bit(in->parts[t]);
		leave_walls(in, t, g->front, texel, g->receiver, g->p, &rays);
		g->floor_squared = 0.25f * texel * texel;
		memcpy(g->normal, &map->normal[3 * at], sizeof g->normal);
		memcpy(g->smooth, &map->smooth[3 * at], sizeof g->smooth);
		g->owned = 1;
	}
	job->rays[i] = rays;
}

static void gpu_texels(void* context, uint32_t first, uint32_t end, EmissiveGpuTexel* texels) {
	BakeJob* job = context;
	job->gpu_first = first;
	job->gpu_texels = texels;
	envmap_parallel_for((int)(end - first), job->map->in->jobs, gpu_texel_tile, job);
}

/* Bakes the light on the GPU and denoises it. Returns false when the GPU
 * can't, with *ok false when out of memory. The light may be done without
 * its denoising: then *lit is true. */
static bool bake_on_gpu(BakeJob* job, EmissiveLightmapReport* report, bool* lit, bool* ok) {
	EmissiveLightmap* map = job->map;
	AeronEmissiveLightGpu* gpu = map->in->gpu;
	const EmissiveGpuLightInput light_input = {
		.emitters = map->in->emitters,
		.tracer = map->in->tracer,
		.tile_count = map->tile_count,
		.reach_first = map->reach_first,
		.reach = map->reach,
		.offset = job->offset,
		.samples = GPU_SAMPLES,
		.min_samples = MIN_SAMPLES,
		.texels = gpu_texels,
		.context = job,
	};
	const EmissiveDenoiseInput denoise_input = {
		.emitters = map->in->emitters,
		.width = map->width,
		.height = map->height,
		.tiles = job->light->tiles,
		.tile_count = map->tile_count,
		.reach_first = map->reach_first,
		.reach = map->reach,
		.offset = job->offset,
		.owner = map->owner,
		.charts = map->in->charts,
		.jobs = map->in->jobs,
	};
	emissive_gpu_lock(gpu);
	EmissiveGpuResult result = emissive_gpu_light(gpu, &light_input, job->raw, &report->rays);
	*lit = result == EMISSIVE_GPU_DONE;
	if (*lit) {
		const uint64_t start = Aeron_NowUs();
		result = emissive_denoise(gpu, &denoise_input, job->raw);
		report->denoise_seconds += (double)(Aeron_NowUs() - start) / 1e6;
	}
	emissive_gpu_unlock(gpu);
	*ok = result != EMISSIVE_GPU_OUT_OF_MEMORY;
	if (result == EMISSIVE_GPU_NO_ROOM)
		ToolLog_Write(
			TOOL_LOG_WARNING,
			"[aeron_gltf_cook] emissive light: the GPU has no room for the %s, so it runs on the CPU",
			*lit ? "denoiser" : "bake");
	return result == EMISSIVE_GPU_DONE;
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

/* Returns the light of entry r, of emitter e, at texel k of its tile: the
 * largest of its channels, with the emitter at its brightest. */
static float entry_light(const BakeJob* job, const EmissiveEmitters* emitters, uint32_t e, uint32_t r,
						 uint32_t k) {
	const float* v = &job->filtered[job->offset[r]];
	float most = 0.0f;
	for (uint32_t c = 0; c < emitters->block[e].channels; ++c)
		most = fmaxf(most, v[c * TILE_TEXELS + k]);
	return most * emitters->emitters[e].peak;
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
	bool ok = job.offset && job.rays && job.raw;
	bool lit = false;
	report->gpu = ok && map->in->gpu && bake_on_gpu(&job, report, &lit, &ok);
	if (report->gpu) {
		job.filtered = job.raw;
		job.raw = NULL;
	} else if (ok) {
		/* On the CPU, or the blur alone when the GPU did the light. */
		job.filtered = calloc(values + 1, sizeof *job.filtered);
		ok = job.filtered != NULL;
		if (ok && !lit)
			envmap_parallel_for((int)map->tile_count, map->in->jobs, bake_tile, &job);
		if (ok)
			envmap_parallel_for((int)map->tile_count, map->in->jobs, filter_tile, &job);
		ok = ok && !job.failed;
		free(job.raw);
		job.raw = NULL;
	}
	for (uint32_t i = 0; i < map->tile_count; ++i)
		report->rays += job.rays[i];
	/* Keep the entries whose light reaches the threshold and its share of
	 * the texel's light at some texel of their tile, then compress their
	 * light. A tile holds texels of unrelated charts, so a share of the
	 * tile's brightest light would drop an emitter from texels where it
	 * matters. Each tile lists its RGB entries first, as the format wants. */
	const float** kept = NULL;
	if (ok) {
		light->entries = malloc(((size_t)entries + 1) * sizeof *light->entries);
		kept = malloc(((size_t)entries + 1) * sizeof *kept);
		ok = light->entries && kept;
	}
	light->entry_count = 0;
	light->bc4_tile_count = 0;
	light->bc6h_tile_count = 0;
	for (uint32_t i = 0; ok && i < map->tile_count; ++i) {
		AeronFlightEmissiveTile* tile = &light->tiles[i];
		tile->entry_first = light->entry_count;
		tile->bc6h_first = light->bc6h_tile_count;
		float texel_light[TILE_TEXELS] = { 0.0f };
		for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r)
			for (uint32_t k = 0; k < TILE_TEXELS; ++k)
				texel_light[k] += entry_light(&job, emitters, map->reach[r], r, k);
		/* The reach of a tile is at most one entry per emitter. */
		bool keep[AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS];
		for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r) {
			const uint32_t e = map->reach[r];
			bool* keep_r = &keep[r - map->reach_first[i]];
			*keep_r = false;
			for (uint32_t k = 0; k < TILE_TEXELS && !*keep_r; ++k) {
				const float light_k = entry_light(&job, emitters, e, r, k);
				*keep_r =
					light_k >= EMISSIVE_LIGHT_THRESHOLD && light_k >= EMISSIVE_LIGHT_SHARE * texel_light[k];
			}
		}
		for (int pass = 0; pass < 2; ++pass)
			for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r) {
				const uint32_t e = map->reach[r];
				const bool rgb = emitters->block[e].channels == 3;
				if (!keep[r - map->reach_first[i]] || rgb != (pass == 0))
					continue;
				++*(rgb ? &light->bc6h_tile_count : &light->bc4_tile_count);
				kept[light->entry_count] = &job.filtered[job.offset[r]];
				light->entries[light->entry_count++] = (AeronFlightEmissiveEntry) { (uint16_t)e, 0 };
			}
		tile->entry_count = (uint16_t)(light->entry_count - tile->entry_first);
		tile->rgb_count = (uint16_t)(light->bc6h_tile_count - tile->bc6h_first);
	}
	ok = ok && emissive_compress(light, kept, map->in->jobs);
	report->entries = light->entry_count;
	free(kept);
	free(job.offset);
	free(job.rays);
	free(job.raw);
	free(job.filtered);
	return ok;
}
