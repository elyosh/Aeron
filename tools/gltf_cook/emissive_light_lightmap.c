#include "emissive_light_lightmap.h"

#include "emissive_light_compress.h"
#include "emissive_light_denoise.h"
#include "emissive_light_gpu_bake.h"
#include "emissive_light_gpu_bounce.h"
#include "emissive_light_model.h"
#include "emissive_light_tree.h"
#include "envmap.h"

#include "aeron/time.h"
#include "tool_log.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846
/* A texel's point moves at least this far past a wall, in metres. The
 * shaders' rays leave a surface this far in front of it. It is much smaller
 * than the lamps' sides, which can be 0.25 mm tall and light the surface
 * next to them. */
#define LIFT 0.00005f
/* Far from the model's origin, floats can't hold a step of LIFT: 4 km away
 * they are 0.5 mm apart, and half of the rays of a slanted surface would
 * start behind it. So the step is at least this many times the gap between
 * the floats at the point. That passes LIFT at 26 m from the origin. The
 * shaders have the same rule (emissive_light_trace.hlsli). */
#define LIFT_STEPS 16.0f

/* Returns how far in front of its surface a ray from point p starts. */
static float lift_at(const float p[3]) {
	const float largest = fmaxf(fabsf(p[0]), fmaxf(fabsf(p[1]), fabsf(p[2])));
	return fmaxf(LIFT, LIFT_STEPS * FLT_EPSILON * largest);
}

/* Each texel takes about EMISSIVE_LIGHT_SAMPLES samples by default, split
 * between the emitters that reach its tile in proportion to the light that
 * each one is estimated to give it. Each emitter that can light the texel
 * gets at least MIN_SAMPLES. */
#define MIN_SAMPLES 4u
/* The bounce's rays rarely hit the brightest lit surfaces, next to the
 * lamps, and a texel with a ray that hits one gets far too much light. So
 * each emitter's brightest sources, the hot sources, are sampled like
 * emitters instead, with EMISSIVE_LIGHT_HOT_SAMPLES samples per texel by
 * default and at least HOT_MIN_SAMPLES per emitter. They are the brightest HOT_SHARE of the
 * emitter's sources, but at least HOT_LEAST of them, and at most HOT_MOST
 * for all the emitters together, so that their points fit in one GPU
 * buffer. */
#define HOT_SHARE 0.03
#define HOT_LEAST 1024u
#define HOT_MOST 1000000u
#define HOT_MIN_SAMPLES 2u
/* The reach test takes this many triangles at a time. */
#define REACH_CHUNK 64u
/* A texel inside a wall is found with this many rays in its plane. */
#define WALL_RAYS 8

#define TILE AERON_FLIGHT_EMISSIVE_LIGHT_TILE
#define TILE_TEXELS AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS
#define NONE UINT32_MAX
/* BakeJob.sealed marks a texel with one of these. */
#define SEALED 1
#define HIDDEN 2

static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

static uint32_t part_bit(uint8_t slot) { return slot < EMISSIVE_TRACE_MAX_PARTS ? 1u << slot : 0u; }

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
	float* albedo;   /* [3] the share of light that its surface reflects (texel_albedo) */
	float* area;     /* the area of the surfaces in it (find_areas), in square metres */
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

/* This is a triangle of the lightmap, prepared for texel_triangle_reads. */
typedef struct TexelTriangle {
	/* The corners are wound so that `area` is positive. `swapped` says that
	 * corners 1 and 2 changed places for that. */
	FixedPoint p[3];
	bool swapped;
	int64_t area;
	int64_t min_x, max_x, min_y, max_y;
	/* The test looks at texels x0 to x1 and y0 to y1, both included. */
	int64_t x0, x1, y0, y1;
} TexelTriangle;

/* Prepares the triangle with the corner UVs `uv` in a lightmap of w x h
 * texels. Returns false for a triangle without area, which reads no texel. */
static bool texel_triangle(const uint32_t uv[3], uint32_t w, uint32_t h, TexelTriangle* out) {
	FixedPoint* p = out->p;
	for (int c = 0; c < 3; ++c)
		p[c] = (FixedPoint) { (int64_t)(uv[c] & 0xFFFFu) * w * 2, (int64_t)(uv[c] >> 16) * h * 2 };
	out->area = edge_function(p[0], p[1], p[2].x, p[2].y);
	if (out->area == 0)
		return false;
	out->swapped = out->area < 0;
	if (out->swapped) {
		const FixedPoint swap = p[1];
		p[1] = p[2];
		p[2] = swap;
		out->area = -out->area;
	}
	int64_t min_x = p[0].x, max_x = p[0].x, min_y = p[0].y, max_y = p[0].y;
	for (int c = 1; c < 3; ++c) {
		min_x = p[c].x < min_x ? p[c].x : min_x;
		max_x = p[c].x > max_x ? p[c].x : max_x;
		min_y = p[c].y < min_y ? p[c].y : min_y;
		max_y = p[c].y > max_y ? p[c].y : max_y;
	}
	out->min_x = min_x;
	out->max_x = max_x;
	out->min_y = min_y;
	out->max_y = max_y;
	/* The candidates are the texels of the bounding box and one more on
	 * each side. texel_triangle_reads decides which of them are read. */
	int64_t x0 = (min_x - FIXED_TEXEL) / FIXED_TEXEL - 1, x1 = (max_x + FIXED_TEXEL) / FIXED_TEXEL + 1;
	int64_t y0 = (min_y - FIXED_TEXEL) / FIXED_TEXEL - 1, y1 = (max_y + FIXED_TEXEL) / FIXED_TEXEL + 1;
	out->x0 = x0 < 0 ? 0 : x0;
	out->y0 = y0 < 0 ? 0 : y0;
	out->x1 = x1 > (int64_t)w - 1 ? (int64_t)w - 1 : x1;
	out->y1 = y1 > (int64_t)h - 1 ? (int64_t)h - 1 : y1;
	return true;
}

/* Tells whether bilinear filtering on the triangle reads texel (x, y).
 * `inside` receives whether the triangle holds the texel's centre, and
 * `values` the edge functions at the centre. */
static bool texel_triangle_reads(const TexelTriangle* t, int64_t x, int64_t y, bool* inside,
								 int64_t values[3]) {
	const int64_t cx = x * FIXED_TEXEL + 65535, cy = y * FIXED_TEXEL + 65535;
	/* Bilinear filtering at a point reads the texels whose centre is less
	 * than a texel away along both axes: the open square around the centre
	 * must meet the triangle. */
	if (t->max_x <= cx - FIXED_TEXEL || t->min_x >= cx + FIXED_TEXEL || t->max_y <= cy - FIXED_TEXEL ||
		t->min_y >= cy + FIXED_TEXEL)
		return false;
	*inside = true;
	for (int e = 0; e < 3; ++e) {
		const FixedPoint a = t->p[e], b = t->p[(e + 1) % 3];
		values[e] = edge_function(a, b, cx, cy);
		const int64_t dx = b.x - a.x, dy = b.y - a.y;
		const int64_t reach = FIXED_TEXEL * ((dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy));
		if (!(values[e] + reach > 0))
			return false;
		*inside = *inside && (values[e] > 0 || (values[e] == 0 && edge_takes_ties(a, b)));
	}
	return true;
}

void emissive_lightmap_triangle_texels(const uint32_t uv[3], uint32_t width, uint32_t height,
									   void (*visit)(void* context, size_t texel), void* context) {
	TexelTriangle triangle;
	if (!texel_triangle(uv, width, height, &triangle))
		return;
	for (int64_t y = triangle.y0; y <= triangle.y1; ++y)
		for (int64_t x = triangle.x0; x <= triangle.x1; ++x) {
			bool inside;
			int64_t values[3];
			if (texel_triangle_reads(&triangle, x, y, &inside, values))
				visit(context, (size_t)y * width + (size_t)x);
		}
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
		TexelTriangle triangle;
		if (!texel_triangle(uv, w, h, &triangle))
			continue;
		/* The nearest point needs the corners in the block's order. */
		double corner[3][2];
		for (int c = 0; c < 3; ++c) {
			corner[c][0] = (double)((int64_t)(uv[c] & 0xFFFFu) * w * 2);
			corner[c][1] = (double)((int64_t)(uv[c] >> 16) * h * 2);
		}
		for (int64_t y = triangle.y0; y <= triangle.y1; ++y)
			for (int64_t x = triangle.x0; x <= triangle.x1; ++x) {
				bool inside;
				int64_t values[3];
				if (!texel_triangle_reads(&triangle, x, y, &inside, values))
					continue;
				const size_t k = (size_t)y * w + (size_t)x;
				if (reader[k] == NONE) {
					reader[k] = t;
					/* Until a triangle holds the centre, the first reader's
					 * nearest point stands for it. */
					if (!inside) {
						const double centre[2] = { (double)(x * FIXED_TEXEL + 65535),
												   (double)(y * FIXED_TEXEL + 65535) };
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
				const float weight_p1 = (float)((double)values[2] / (double)triangle.area);
				const float weight_p2 = (float)((double)values[0] / (double)triangle.area);
				weights[2 * k] = triangle.swapped ? weight_p2 : weight_p1;
				weights[2 * k + 1] = triangle.swapped ? weight_p1 : weight_p2;
			}
	}
	for (size_t k = 0; k < (size_t)w * h; ++k)
		if (map->owner[k] == NONE && reader[k] != NONE) {
			map->owner[k] = reader[k];
			++map->owned_count;
		}
}

/* Clips polygon in[0, n) against a line of the texel grid, keeping the side
 * where coordinate `axis` is at least `bound`, or at most `bound` with
 * `below`. Writes the result to `out` and returns its corner count. */
static int clip_polygon(const double (*in)[2], int n, double (*out)[2], int axis, double bound, bool below) {
	int count = 0;
	for (int i = 0; i < n; ++i) {
		const double* a = in[i];
		const double* b = in[(i + 1) % n];
		const double da = below ? bound - a[axis] : a[axis] - bound;
		const double db = below ? bound - b[axis] : b[axis] - bound;
		if (da >= 0.0) {
			out[count][0] = a[0];
			out[count++][1] = a[1];
		}
		if ((da >= 0.0) != (db >= 0.0)) {
			const double s = da / (da - db);
			out[count][0] = a[0] + s * (b[0] - a[0]);
			out[count++][1] = a[1] + s * (b[1] - a[1]);
		}
	}
	return count;
}

/* Sets the area of each texel: the area of the parts of the triangles whose
 * texture coordinates fall in the texel, which is the surface that the
 * bounce's rays find there. A texel on the edge of a chart only gets the
 * part of the chart that it covers, and a texel that only bilinear filtering
 * reads gets little or nothing. */
#define MIN_TEXELS 1e-6

static void find_areas(EmissiveLightmap* map, const AeronFlightEmissiveLight* light) {
	const uint32_t w = map->width, h = map->height;
	for (uint32_t t = 0; t < light->corner_count / 3; ++t) {
		const uint32_t* uv = &light->corner_uvs[3 * (size_t)t];
		if (uv[0] == AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV)
			continue;
		double corner[3][2];
		for (int c = 0; c < 3; ++c) {
			corner[c][0] = (double)(uv[c] & 0xFFFFu) / 65535.0 * w;
			corner[c][1] = (double)(uv[c] >> 16) / 65535.0 * h;
		}
		const double texels = 0.5 * fabs((corner[1][0] - corner[0][0]) * (corner[2][1] - corner[0][1]) -
										 (corner[1][1] - corner[0][1]) * (corner[2][0] - corner[0][0]));
		float front[3];
		const double area = emissive_triangle_front(map->in->render, t, front);
		/* Clipping adds rounding errors of about 1e-16 texels, so a triangle
		 * with less UV area than MIN_TEXELS, whose corners are almost on a
		 * line, would multiply its area by those errors. */
		if (!(texels > MIN_TEXELS) || !(area > 0.0))
			continue;
		double lo[2], hi[2];
		for (int a = 0; a < 2; ++a) {
			lo[a] = fmin(corner[0][a], fmin(corner[1][a], corner[2][a]));
			hi[a] = fmax(corner[0][a], fmax(corner[1][a], corner[2][a]));
		}
		const uint32_t x0 = (uint32_t)fmax(floor(lo[0]), 0.0), y0 = (uint32_t)fmax(floor(lo[1]), 0.0);
		const uint32_t x1 = (uint32_t)fmin(floor(hi[0]), w - 1.0), y1 = (uint32_t)fmin(floor(hi[1]), h - 1.0);
		for (uint32_t y = y0; y <= y1; ++y)
			for (uint32_t x = x0; x <= x1; ++x) {
				/* A triangle clipped by four lines has at most 7 corners. */
				double a[8][2], b[8][2];
				int n = clip_polygon(corner, 3, a, 0, x, false);
				n = clip_polygon(a, n, b, 0, x + 1.0, true);
				n = clip_polygon(b, n, a, 1, y, false);
				n = clip_polygon(a, n, b, 1, y + 1.0, true);
				double twice = 0.0;
				for (int i = 0; i < n; ++i)
					twice += b[i][0] * b[(i + 1) % n][1] - b[(i + 1) % n][0] * b[i][1];
				map->area[(size_t)y * w + x] += (float)(0.5 * fabs(twice) / texels * area);
			}
	}
}

/* Finds the share of light that triangle t reflects at texture coordinates
 * `uv`: its diffuse colour, base colour times (1 - metallic), which the
 * shader multiplies the emissive light by. A triangle without a material
 * reflects nothing. Returns false when out of memory. */
static bool texel_albedo(const EmissiveLightmapInput* in, uint32_t t, const float uv[2], float albedo[3]) {
	const uint32_t material = emissive_triangle_material(in->render, t);
	albedo[0] = albedo[1] = albedo[2] = 0.0f;
	if (material == AERON_GLTF_NO_MATERIAL)
		return true;
	const AeronGltfMaterial* m = &in->render->materials[material];
	float base[4], metal_rough[4];
	if (!model_texels_sample(in->texels, m, AERON_GLTF_CHANNEL_BASE_COLOR, uv, base) ||
		!model_texels_sample(in->texels, m, AERON_GLTF_CHANNEL_METALLIC_ROUGHNESS, uv, metal_rough))
		return false;
	const float diffuse = 1.0f - fminf(fmaxf(metal_rough[2] * m->metallic_factor, 0.0f), 1.0f);
	for (int c = 0; c < 3; ++c)
		albedo[c] = fminf(fmaxf(base[c] * m->base_color_factor[c], 0.0f), 1.0f) * diffuse;
	return true;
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
	map->albedo = calloc(texels * 3, sizeof *map->albedo);
	map->area = calloc(texels, sizeof *map->area);
	map->tile_of = malloc((size_t)map->tiles_x * map->tiles_y * sizeof *map->tile_of);
	light->tiles = malloc(((size_t)map->tiles_x * map->tiles_y + 1) * sizeof *light->tiles);
	light->tile_count = 0;
	bool ok = weights && reader && map->owner && map->point && map->normal && map->smooth && map->albedo &&
			  map->area && map->tile_of && light->tiles;
	if (ok) {
		memset(reader, 0xFF, texels * sizeof *reader);
		memset(map->owner, 0xFF, texels * sizeof *map->owner);
		find_owners(map, light, weights, reader);
		find_areas(map, light);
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
		const float uv[2] = { w0 * c0->uv[0] + w1 * c1->uv[0] + w2 * c2->uv[0],
							  w0 * c0->uv[1] + w1 * c1->uv[1] + w2 * c2->uv[1] };
		ok = texel_albedo(input, t, uv, &map->albedo[3 * k]);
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
			if (!input->reach_all && !(emissive_emitter_bound(emitters, e, box, box + 3, floor_distance) >=
									   EMISSIVE_LIGHT_THRESHOLD))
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
	free(map->albedo);
	free(map->area);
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
	/* Per entry r of reach: where its light starts in `values`, 64 per
	 * channel. The light step writes it, the bounce adds to it and the
	 * denoiser works on it in place. */
	size_t* offset;
	float* values;
	size_t value_count;
	/* The light that the next pass of the bounce reflects, in the layout of
	 * `values`: the light step's light for the first pass, then the light
	 * that the pass before added. */
	const float* sources;
	uint64_t* rays; /* per tile */
	/* Per texel of the lightmap: its centre out of walls (leave_walls),
	 * found with its points (find_points). */
	float* origin;
	/* Per texel of each tile, 64 per tile: its points over its area
	 * (find_points), POINTS of 3 floats, and how many it has. */
	float* points;
	uint8_t* point_count;
	/* The bounce's sources (find_sources): for texel k of tile i, the
	 * emitters whose light it reflects, entries [source_first[64 i + k],
	 * source_first[64 i + k + 1]) of source_emitter and source_light.
	 * source_light is the light that the texel reflects: its albedo times
	 * the emitter's light. An RGB emitter has three entries in a row, one
	 * per channel. hot_emitters sets the light of the hot sources to 0. */
	uint32_t* source_first;
	uint8_t* source_emitter;
	float* source_light;
	/* The hot sources as emitters (hot_emitters): hot emitter e holds the
	 * hot sources that reflect the light of emitter e, and uses its block. */
	EmissiveEmitters hot;
	/* Per texel of each tile, 64 per tile: the share of its bounce rays
	 * that leave the model (gather_tile). */
	float* sky;
	/* The texels of a batch of the GPU's light step or bounce, and their
	 * points. */
	uint32_t gpu_first;
	EmissiveGpuTexel* gpu_texels;
	float* gpu_points;
	/* Each texel of the lightmap has a mark here: SEALED when sealed_tile
	 * found it sealed, HIDDEN when find_hidden found it hidden, and 0
	 * otherwise. */
	uint8_t* sealed;
	/* Set during the first light step: as it fills a batch, gpu_texel_tile
	 * first finds the points and the sealed texels of the batch's tiles,
	 * while the GPU works on the batch before. */
	bool find_points;
} BakeJob;

/* Returns the index in the lightmap of texel k of a tile. */
static size_t tile_texel(const EmissiveLightmap* map, const AeronFlightEmissiveTile* tile, uint32_t k) {
	return (size_t)(tile->y * TILE + k / TILE) * map->width + tile->x * TILE + k % TILE;
}

/* Moves a texel's point out of a wall: when one of 8 rays in the plane of
 * its triangle, one texel long, first hits the back of a triangle, the
 * point moves a little (lift_at) past the nearest such hit. `nearby` holds the leaves
 * around the texel (points_tile). */
static void leave_walls(const EmissiveLightmapInput* in, const EmissiveNearby* nearby, uint32_t t,
						const float front[3], float texel, uint32_t shown, float p[3], uint64_t* rays) {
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
		if (!emissive_trace_closest_nearby(in->tracer, nearby, p, direction, texel, shown, &hit) ||
			hit.triangle == t || !(hit.distance < best))
			continue;
		float hit_front[3];
		emissive_triangle_front(in->render, hit.triangle, hit_front);
		if (dot3(direction, hit_front) > 0.0f) {
			best = hit.distance;
			memcpy(best_direction, direction, sizeof best_direction);
		}
	}
	if (best < INFINITY) {
		const float lift = lift_at(p);
		for (int i = 0; i < 3; ++i)
			p[i] += (best + lift) * best_direction[i];
	}
}

/* ---- Texel points ------------------------------------------------------ */

/* A texel takes its light from points spread over its area, not only from
 * its centre: the points of a POINT_GRID x POINT_GRID grid over its square
 * that lie on its triangle. A point under other geometry is dropped, such
 * as a point of a wall inside a pillar that stands on the wall: a ray
 * straight out from it hits the back of a triangle within 4 texels. The
 * other points move out of walls, as the centre does.
 *
 * The light step's samples, the bounce's rays and the sealed test's rays
 * start from the points in turn, so a texel traces as many rays as with
 * one point. A texel without any point left takes its light from its
 * centre. With one point, a texel next to a pillar or a wall junction gets
 * the light of its centre only, which can be in a shadow that covers a
 * small part of the texel, or out of one that covers most of it. Walls are
 * then too dark or too bright in patches. */
#define POINT_GRID 4
#define POINTS EMISSIVE_GPU_TEXEL_POINTS

/* The grid's points, y * POINT_GRID + x, by the ranks of a 4 x 4 Bayer
 * matrix: the first points of any count are spread over the square. A
 * texel keeps its points in this order, and a pair that only takes a few
 * samples uses its first ones. */
static const uint8_t POINT_ORDER[POINTS] = { 0, 10, 2, 8, 5, 15, 7, 13, 1, 11, 3, 9, 4, 14, 6, 12 };

/* Finds point `grid_point` (y * POINT_GRID + x) of the square of texel `at`
 * on triangle t. Returns false when the point is off the triangle. */
static bool texel_grid_point(const EmissiveLightmap* map, const AeronFlightEmissiveLight* light, uint32_t t,
							 size_t at, uint32_t grid_point, float p[3]) {
	const uint32_t* uv = &light->corner_uvs[3 * (size_t)t];
	double c[3][2];
	for (int i = 0; i < 3; ++i) {
		c[i][0] = (double)(uv[i] & 0xFFFFu) / 65535.0 * map->width;
		c[i][1] = (double)(uv[i] >> 16) / 65535.0 * map->height;
	}
	const double x = (double)(at % map->width) + ((double)(grid_point % POINT_GRID) + 0.5) / POINT_GRID;
	const double y = (double)(at / map->width) + ((double)(grid_point / POINT_GRID) + 0.5) / POINT_GRID;
	const double d = (c[1][0] - c[0][0]) * (c[2][1] - c[0][1]) - (c[2][0] - c[0][0]) * (c[1][1] - c[0][1]);
	if (d == 0.0)
		return false;
	const double w1 = ((x - c[0][0]) * (c[2][1] - c[0][1]) - (c[2][0] - c[0][0]) * (y - c[0][1])) / d;
	const double w2 = ((c[1][0] - c[0][0]) * (y - c[0][1]) - (x - c[0][0]) * (c[1][1] - c[0][1])) / d;
	const double w0 = 1.0 - w1 - w2;
	if (w0 < 0.0 || w1 < 0.0 || w2 < 0.0)
		return false;
	const AeronGltfVertex* c0 = emissive_corner(map->in->render, t, 0);
	const AeronGltfVertex* c1 = emissive_corner(map->in->render, t, 1);
	const AeronGltfVertex* c2 = emissive_corner(map->in->render, t, 2);
	for (int i = 0; i < 3; ++i)
		p[i] = (float)(w0 * c0->pos[i] + w1 * c1->pos[i] + w2 * c2->pos[i]);
	return true;
}

/* Returns true when a ray straight out from point p of triangle t, up to 4
 * texels long, first hits the back of a triangle: the point is inside other
 * geometry. `nearby` holds the leaves around the texel (points_tile). */
static bool point_covered(const EmissiveLightmapInput* in, const EmissiveNearby* nearby, uint32_t t,
						  const float front[3], float texel, uint32_t shown, const float p[3],
						  uint64_t* rays) {
	const float lift = lift_at(p);
	const float o[3] = { p[0] + lift * front[0], p[1] + lift * front[1], p[2] + lift * front[2] };
	EmissiveHit hit;
	++*rays;
	if (!emissive_trace_closest_nearby(in->tracer, nearby, o, front, 4.0f * texel, shown, &hit) ||
		hit.triangle == t)
		return false;
	float hit_front[3];
	emissive_triangle_front(in->render, hit.triangle, hit_front);
	return dot3(front, hit_front) > 0.0f;
}

/* Finds the centre and the points of the texels of a tile. */
static void points_tile(void* context, int index) {
	BakeJob* job = context;
	const EmissiveLightmap* map = job->map;
	const EmissiveLightmapInput* in = map->in;
	const AeronFlightEmissiveTile* tile = &job->light->tiles[index];
	uint64_t rays = 0;
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		const size_t at = tile_texel(map, tile, k), slot = (size_t)index * TILE_TEXELS + k;
		const uint32_t t = map->owner[at];
		job->point_count[slot] = 0;
		if (t == NONE)
			continue;
		float front[3];
		emissive_triangle_front(in->render, t, front);
		const float texel = in->texel * (float)(1u << in->scales[t]);
		const uint32_t shown = part_bit(in->parts[t]);
		float* origin = &job->origin[3 * at];
		memcpy(origin, &map->point[3 * at], 3 * sizeof *origin);
		/* The texel's rays are short and start from its centre and its
		 * points. They stay inside the box of these, grown by a bit more
		 * than the longest ray, so they only need the BVH's leaves that
		 * meet it. */
		float grid[POINTS][3], box_min[3], box_max[3];
		bool on_triangle[POINTS];
		memcpy(box_min, origin, sizeof box_min);
		memcpy(box_max, origin, sizeof box_max);
		for (uint32_t j = 0; j < POINTS; ++j) {
			on_triangle[j] = texel_grid_point(map, job->light, t, at, POINT_ORDER[j], grid[j]);
			for (int i = 0; on_triangle[j] && i < 3; ++i) {
				box_min[i] = fminf(box_min[i], grid[j][i]);
				box_max[i] = fmaxf(box_max[i], grid[j][i]);
			}
		}
		const float longest = 4.0f * texel * 1.01f + 2.0f * fmaxf(lift_at(box_min), lift_at(box_max));
		for (int i = 0; i < 3; ++i) {
			box_min[i] -= longest;
			box_max[i] += longest;
		}
		EmissiveNearby nearby;
		emissive_trace_nearby(in->tracer, box_min, box_max, &nearby);
		leave_walls(in, &nearby, t, front, texel, shown, origin, &rays);
		float* points = &job->points[slot * POINTS * 3];
		uint8_t n = 0;
		for (uint32_t j = 0; j < POINTS; ++j) {
			float* p = &points[3 * n];
			if (!on_triangle[j])
				continue;
			memcpy(p, grid[j], 3 * sizeof *p);
			if (point_covered(in, &nearby, t, front, texel, shown, p, &rays))
				continue;
			leave_walls(in, &nearby, t, front, texel, shown, p, &rays);
			++n;
		}
		job->point_count[slot] = n;
	}
	job->rays[index] += rays;
}

static void sealed_tile(void* context, int index);

/* Logs how many texels have points and how many are sealed. */
static void log_points(const BakeJob* job) {
	const EmissiveLightmap* map = job->map;
	uint64_t points = 0;
	uint32_t texels = 0, sealed = 0;
	for (size_t k = 0; k < (size_t)map->tile_count * TILE_TEXELS; ++k) {
		points += job->point_count[k];
		texels += job->point_count[k] > 0;
	}
	for (size_t k = 0; k < (size_t)map->width * map->height; ++k)
		sealed += job->sealed[k] != 0;
	ToolLog_Write(TOOL_LOG_DETAIL,
				  "[aeron_gltf_cook] emissive light: %u of %u texels have points over their area, %.1f each",
				  texels, map->owned_count, texels ? (double)points / texels : 0.0);
	ToolLog_Write(TOOL_LOG_DETAIL, "[aeron_gltf_cook] emissive light: %u of %u texels are sealed (%.2f%%)",
				  sealed, map->owned_count, 100.0 * sealed / (map->owned_count ? map->owned_count : 1));
}

/* Fills texel k of a tile in a batch of the GPU: its centre and its points. */
static void gpu_texel_points(const BakeJob* job, uint32_t tile, int index, uint32_t k, EmissiveGpuTexel* g) {
	const size_t at = tile_texel(job->map, &job->light->tiles[tile], k), slot = (size_t)tile * TILE_TEXELS + k;
	memcpy(g->p, &job->origin[3 * at], sizeof g->p);
	g->points = job->point_count[slot];
	float* out = &job->gpu_points[((size_t)index * TILE_TEXELS + k) * POINTS * 4];
	for (uint32_t j = 0; j < g->points; ++j) {
		memcpy(&out[4 * j], &job->points[(slot * POINTS + j) * 3], 3 * sizeof *out);
		out[4 * j + 3] = 0.0f;
	}
}

/* Fills the texels of a tile in a batch of the light step. A tile that no
 * emitter reaches is left empty. In the first light step, it first finds
 * the tile's points and sealed texels. */
static void gpu_texel_tile(void* context, int index) {
	BakeJob* job = context;
	const EmissiveLightmap* map = job->map;
	const EmissiveLightmapInput* in = map->in;
	const uint32_t i = job->gpu_first + (uint32_t)index;
	if (job->find_points) {
		points_tile(job, (int)i);
		sealed_tile(job, (int)i);
	}
	const AeronFlightEmissiveTile* tile = &job->light->tiles[i];
	EmissiveGpuTexel* texels = &job->gpu_texels[(size_t)index * TILE_TEXELS];
	memset(texels, 0, TILE_TEXELS * sizeof *texels);
	if (map->reach_first[i] == map->reach_first[i + 1])
		return;
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		EmissiveGpuTexel* g = &texels[k];
		const size_t at = tile_texel(map, tile, k);
		const uint32_t t = map->owner[at];
		if (t == NONE || job->sealed[at])
			continue;
		emissive_triangle_front(in->render, t, g->front);
		const float texel = in->texel * (float)(1u << in->scales[t]);
		g->receiver = part_bit(in->parts[t]);
		gpu_texel_points(job, i, index, k, g);
		g->floor_squared = 0.25f * texel * texel;
		memcpy(g->normal, &map->normal[3 * at], sizeof g->normal);
		memcpy(g->smooth, &map->smooth[3 * at], sizeof g->smooth);
		g->owned = 1;
	}
}

/* Finds the points and the sealed texels of a tile, for a bake that has no
 * light step. */
static void points_and_sealed_tile(void* context, int index) {
	points_tile(context, index);
	sealed_tile(context, index);
}

static void gpu_texels(void* context, uint32_t first, uint32_t end, EmissiveGpuTexel* texels, float* points) {
	BakeJob* job = context;
	job->gpu_first = first;
	job->gpu_texels = texels;
	job->gpu_points = points;
	envmap_parallel_for((int)(end - first), job->map->in->jobs, gpu_texel_tile, job);
}

/* ---- The bounce ---------------------------------------------------------- */

/* Returns the light that `values` holds for entry r (emitter e) at texel k
 * of the tile. That is the largest channel, with the emitter at its
 * brightest. */
static float entry_light(const BakeJob* job, const float* values, uint32_t e, uint32_t r, uint32_t k) {
	const EmissiveEmitters* emitters = job->map->in->emitters;
	const float* v = &values[job->offset[r]];
	float most = 0.0f;
	for (uint32_t c = 0; c < emitters->block[e].channels; ++c)
		most = fmaxf(most, v[c * TILE_TEXELS + k]);
	return most * emitters->emitters[e].peak;
}

/* Counts the sources of texel k of tile `index` into source_first[k + 1].
 * With `write`, writes them from source_first[k] instead. A texel reflects
 * the light that job->sources holds for the entries kept for it. An entry
 * is kept when its light, with every emitter at its brightest, reaches the
 * threshold and its share of the texel's light. Weaker light is skipped,
 * because its bounce would be pruned anyway. */
static void tile_sources(BakeJob* job, int index, bool write) {
	const EmissiveLightmap* map = job->map;
	const EmissiveEmitters* emitters = map->in->emitters;
	const AeronFlightEmissiveTile* tile = &job->light->tiles[index];
	const uint32_t first = map->reach_first[index], end = map->reach_first[index + 1];
	uint32_t* source_first = &job->source_first[(size_t)index * TILE_TEXELS];
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		const size_t at = tile_texel(map, tile, k);
		uint32_t n = write ? source_first[k] : 0;
		if (map->owner[at] != NONE) {
			float total = 0.0f;
			for (uint32_t r = first; r < end; ++r)
				total += entry_light(job, job->sources, map->reach[r], r, k);
			const float* albedo = &map->albedo[3 * at];
			const float grey = emissive_luminance(albedo);
			for (uint32_t r = first; r < end; ++r) {
				const uint32_t e = map->reach[r];
				const float light = entry_light(job, job->sources, e, r, k);
				if (!(light >= EMISSIVE_LIGHT_THRESHOLD) || !(light >= EMISSIVE_LIGHT_SHARE * total))
					continue;
				const uint32_t channels = emitters->block[e].channels;
				for (uint32_t c = 0; write && c < channels; ++c) {
					job->source_emitter[n + c] = (uint8_t)e;
					job->source_light[n + c] = job->sources[job->offset[r] + c * TILE_TEXELS + k] *
											   (channels == 3 ? albedo[c] : grey);
				}
				n += channels;
			}
		}
		if (!write)
			source_first[k + 1] = n;
	}
}

static void count_sources(void* context, int index) { tile_sources(context, index, false); }

static void write_sources(void* context, int index) { tile_sources(context, index, true); }

/* Finds the sources of the bounce from the light step's light. Returns
 * false when out of memory. */
static bool find_sources(BakeJob* job) {
	const EmissiveLightmap* map = job->map;
	const size_t texels = (size_t)map->tile_count * TILE_TEXELS;
	job->source_first = calloc(texels + 1, sizeof *job->source_first);
	if (!job->source_first)
		return false;
	envmap_parallel_for((int)map->tile_count, map->in->jobs, count_sources, job);
	uint64_t total = 0;
	for (size_t k = 0; k < texels; ++k) {
		total += job->source_first[k + 1];
		if (total > UINT32_MAX)
			return false;
		job->source_first[k + 1] = (uint32_t)total;
	}
	job->source_emitter = malloc((size_t)total + 1);
	job->source_light = malloc(((size_t)total + 1) * sizeof *job->source_light);
	if (!job->source_emitter || !job->source_light)
		return false;
	envmap_parallel_for((int)map->tile_count, map->in->jobs, write_sources, job);
	return true;
}

static void free_sources(BakeJob* job) {
	free(job->source_first);
	free(job->source_emitter);
	free(job->source_light);
	job->source_first = NULL;
	job->source_emitter = NULL;
	job->source_light = NULL;
}

/* Returns the largest channel of source record i, of emitter e. */
static float source_most(const BakeJob* job, uint32_t i, uint32_t e) {
	float most = 0.0f;
	for (uint32_t c = 0; c < job->map->in->emitters->block[e].channels; ++c)
		most = fmaxf(most, job->source_light[i + c]);
	return most;
}

/* Returns the k-th smallest of v[0, n), k < n, and reorders them. */
static float select_kth(float* v, size_t n, size_t k) {
	size_t lo = 0, hi = n;
	while (hi - lo > 1) {
		/* [lo, less) < pivot, [less, more) == pivot, [more, hi) > pivot. */
		const float pivot = v[lo + (hi - lo) / 2];
		size_t less = lo, i = lo, more = hi;
		while (i < more) {
			const float x = v[i];
			if (x < pivot) {
				v[i++] = v[less];
				v[less++] = x;
			} else if (x > pivot) {
				v[i] = v[--more];
				v[more] = x;
			} else {
				++i;
			}
		}
		if (k < less)
			hi = less;
		else if (k >= more)
			lo = more;
		else
			return pivot;
	}
	return v[k];
}

/* Finds, for each emitter, the least light of its hot sources, following
 * HOT_SHARE, HOT_LEAST and HOT_MOST. Returns false when out of memory. */
static bool hot_thresholds(const BakeJob* job, float* thresholds) {
	const EmissiveEmitters* emitters = job->map->in->emitters;
	const uint32_t end = job->source_first[(size_t)job->map->tile_count * TILE_TEXELS];
	size_t* first = calloc((size_t)emitters->count + 1, sizeof *first);
	size_t* want = calloc((size_t)emitters->count + 1, sizeof *want);
	if (!first || !want) {
		free(first);
		free(want);
		return false;
	}
	for (uint32_t i = 0; i < end; i += emitters->block[job->source_emitter[i]].channels)
		++first[job->source_emitter[i] + 1];
	size_t total = 0, wanted = 0;
	for (uint32_t e = 0; e < emitters->count; ++e)
		total += first[e + 1];
	const double share = fmin(HOT_SHARE, (double)HOT_MOST / fmax((double)total, 1.0));
	for (uint32_t e = 0; e < emitters->count; ++e) {
		const size_t n = first[e + 1];
		want[e] = (size_t)ceil(share * (double)n);
		want[e] = want[e] > HOT_LEAST ? want[e] : n < HOT_LEAST ? n : HOT_LEAST;
		wanted += want[e];
		first[e + 1] += first[e];
	}
	/* HOT_LEAST can still give more than HOT_MOST points. */
	for (uint32_t e = 0; wanted > HOT_MOST && e < emitters->count; ++e)
		want[e] = (size_t)((double)want[e] * HOT_MOST / (double)wanted);
	float* light = malloc((total + 1) * sizeof *light);
	size_t* at = malloc(((size_t)emitters->count + 1) * sizeof *at);
	const bool ok = light && at;
	if (ok) {
		memcpy(at, first, (size_t)emitters->count * sizeof *at);
		for (uint32_t i = 0; i < end; i += emitters->block[job->source_emitter[i]].channels)
			light[at[job->source_emitter[i]]++] = source_most(job, i, job->source_emitter[i]);
		for (uint32_t e = 0; e < emitters->count; ++e) {
			const size_t n = first[e + 1] - first[e];
			thresholds[e] = INFINITY;
			if (want[e] > 0 && want[e] < n)
				thresholds[e] = select_kth(&light[first[e]], n, n - want[e]);
			else if (want[e] > 0)
				thresholds[e] = 0.0f;
			/* A source without light is never hot. */
			thresholds[e] = fmaxf(thresholds[e], FLT_MIN);
		}
	}
	free(light);
	free(at);
	free(first);
	free(want);
	return ok;
}

/* Turns the hot sources into the points of job->hot, one per source: at its
 * texel's point out of walls, facing the front of its triangle, with its
 * reflected light times the texel's area. With that value, the light step
 * finds the same light as the bounce's rays would. Sets the light of the
 * sources to 0, so that gather_tile skips them. The points of each emitter
 * are in a row, in one cell. Returns false when out of memory. */
static bool hot_emitters(BakeJob* job, const float* thresholds) {
	const EmissiveLightmap* map = job->map;
	const EmissiveEmitters* emitters = map->in->emitters;
	EmissiveEmitters* hot = &job->hot;
	hot->count = emitters->count;
	hot->block = emitters->block;
	hot->emitters = calloc((size_t)emitters->count + 1, sizeof *hot->emitters);
	hot->cells = calloc((size_t)emitters->count + 1, sizeof *hot->cells);
	hot->cell_count = emitters->count;
	if (!hot->emitters || !hot->cells)
		return false;
	const uint32_t end = job->source_first[(size_t)map->tile_count * TILE_TEXELS];
	for (uint32_t i = 0; i < end; i += emitters->block[job->source_emitter[i]].channels)
		if (source_most(job, i, job->source_emitter[i]) >= thresholds[job->source_emitter[i]])
			++hot->cells[job->source_emitter[i]].point_count;
	for (uint32_t e = 0; e < hot->count; ++e) {
		EmissiveCell* cell = &hot->cells[e];
		cell->point_first = hot->point_count;
		hot->point_count += cell->point_count;
		hot->emitters[e].peak = emitters->emitters[e].peak;
		hot->emitters[e].cell_first = e;
		hot->emitters[e].cell_count = cell->point_count ? 1 : 0;
		cell->point_count = 0; /* counts the points again as they are made */
	}
	hot->points = malloc(((size_t)hot->point_count + 1) * sizeof *hot->points);
	if (!hot->points)
		return false;
	for (uint32_t tile = 0; tile < map->tile_count; ++tile)
		for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
			const size_t tk = (size_t)tile * TILE_TEXELS + k;
			const size_t at = tile_texel(map, &job->light->tiles[tile], k);
			for (uint32_t i = job->source_first[tk]; i < job->source_first[tk + 1];) {
				const uint32_t e = job->source_emitter[i], channels = emitters->block[e].channels;
				if (source_most(job, i, e) >= thresholds[e]) {
					EmissiveCell* cell = &hot->cells[e];
					EmissivePoint* x = &hot->points[cell->point_first + cell->point_count++];
					memset(x, 0, sizeof *x);
					memcpy(x->pos, &job->origin[3 * at], sizeof x->pos);
					emissive_triangle_front(map->in->render, map->owner[at], x->normal);
					for (uint32_t c = 0; c < channels; ++c) {
						x->value[c] = job->source_light[i + c] * map->area[at];
						x->weight = fmaxf(x->weight, x->value[c]);
						job->source_light[i + c] = 0.0f;
					}
					cell->weight += x->weight;
					hot->emitters[e].weight += x->weight;
				}
				i += channels;
			}
		}
	return emissive_tree_build(hot);
}

static void free_hot(BakeJob* job) {
	EmissiveEmitters* hot = &job->hot;
	free(hot->emitters);
	free(hot->cells);
	free(hot->points);
	free(hot->tree_nodes);
	free(hot->tree_points);
	memset(hot, 0, sizeof *hot);
}

/* Adds the bounce to the light of tile `index`, from the hits of its
 * texels' rays: EMISSIVE_BOUNCE_RAYS per texel, each the lightmap texel that
 * the ray hits, or NONE. A ray brings the light that the texel it hits
 * reflects, except that of the hot sources, which the light step adds. The
 * rays follow the cosine, so a texel's bounce is the mean of its rays'
 * light. An emitter only adds its bounce to the tiles that it reaches.
 *
 * Also sets the sky visibility of the tile's texels: the share of the rays
 * that leave the model. The rays that aren't cast don't count, so that a
 * texel in the open sees all the sky, whatever its normal. */
static void gather_tile(BakeJob* job, uint32_t index, const uint32_t* hits) {
	const EmissiveLightmap* map = job->map;
	const EmissiveEmitters* emitters = map->in->emitters;
	const AeronFlightEmissiveTile* tile = &job->light->tiles[index];
	const uint32_t first = map->reach_first[index], count = map->reach_first[index + 1] - first;
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		uint32_t open = 0, cast = 0;
		for (uint32_t ray = 0; ray < EMISSIVE_BOUNCE_RAYS; ++ray) {
			const uint32_t hit = hits[k * EMISSIVE_BOUNCE_RAYS + ray];
			open += hit == EMISSIVE_BOUNCE_SKY;
			cast += hit != EMISSIVE_BOUNCE_BELOW;
		}
		job->sky[(size_t)index * TILE_TEXELS + k] = cast ? (float)open / (float)cast : 1.0f;
	}
	if (!count)
		return;
	/* Each emitter's entry in the tile, or NONE. */
	uint32_t entry_of[AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS];
	memset(entry_of, 0xFF, sizeof entry_of);
	for (uint32_t r = 0; r < count; ++r)
		entry_of[map->reach[first + r]] = r;
	float sum[3 * AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS];
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		if (map->owner[tile_texel(map, tile, k)] == NONE)
			continue;
		memset(sum, 0, 3 * count * sizeof *sum);
		for (uint32_t ray = 0; ray < EMISSIVE_BOUNCE_RAYS; ++ray) {
			const uint32_t hit = hits[k * EMISSIVE_BOUNCE_RAYS + ray];
			if (hit >= EMISSIVE_BOUNCE_BELOW || map->owner[hit] == NONE)
				continue;
			const uint32_t x = hit % map->width, y = hit / map->width;
			const uint32_t hit_tile = map->tile_of[(size_t)(y / TILE) * map->tiles_x + x / TILE];
			const size_t at = (size_t)hit_tile * TILE_TEXELS + (y % TILE) * TILE + x % TILE;
			for (uint32_t i = job->source_first[at]; i < job->source_first[at + 1];) {
				const uint32_t e = job->source_emitter[i], channels = emitters->block[e].channels;
				if (entry_of[e] != NONE)
					for (uint32_t c = 0; c < channels; ++c)
						sum[3 * entry_of[e] + c] += job->source_light[i + c];
				i += channels;
			}
		}
		for (uint32_t r = 0; r < count; ++r) {
			const uint32_t channels = emitters->block[map->reach[first + r]].channels;
			for (uint32_t c = 0; c < channels; ++c)
				job->values[job->offset[first + r] + c * TILE_TEXELS + k] +=
					sum[3 * r + c] / (float)EMISSIVE_BOUNCE_RAYS;
		}
	}
}

typedef struct HitBatch {
	BakeJob* job;
	uint32_t first;
	const uint32_t* hits;
} HitBatch;

static void gather_batch_tile(void* context, int index) {
	const HitBatch* batch = context;
	gather_tile(batch->job, batch->first + (uint32_t)index,
				&batch->hits[(size_t)index * TILE_TEXELS * EMISSIVE_BOUNCE_RAYS]);
}

/* Adds the bounce of a batch of tiles. */
static void gpu_hits(void* context, uint32_t first, uint32_t end, const uint32_t* hits) {
	BakeJob* job = context;
	HitBatch batch = { job, first, hits };
	envmap_parallel_for((int)(end - first), job->map->in->jobs, gather_batch_tile, &batch);
}

/* Fills the texels of a tile in a batch of the bounce. */
static void gpu_bounce_texel_tile(void* context, int index) {
	BakeJob* job = context;
	const EmissiveLightmap* map = job->map;
	const EmissiveLightmapInput* in = map->in;
	const uint32_t i = job->gpu_first + (uint32_t)index;
	const AeronFlightEmissiveTile* tile = &job->light->tiles[i];
	EmissiveGpuTexel* texels = &job->gpu_texels[(size_t)index * TILE_TEXELS];
	memset(texels, 0, TILE_TEXELS * sizeof *texels);
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		EmissiveGpuTexel* g = &texels[k];
		const size_t at = tile_texel(map, tile, k);
		const uint32_t t = map->owner[at];
		if (t == NONE || job->sealed[at])
			continue;
		emissive_triangle_front(in->render, t, g->front);
		gpu_texel_points(job, i, index, k, g);
		g->receiver = part_bit(in->parts[t]);
		memcpy(g->normal, &map->normal[3 * at], sizeof g->normal);
		g->owned = 1;
	}
}

static void gpu_bounce_texels(void* context, uint32_t first, uint32_t end, EmissiveGpuTexel* texels,
							  float* points) {
	BakeJob* job = context;
	job->gpu_first = first;
	job->gpu_texels = texels;
	job->gpu_points = points;
	envmap_parallel_for((int)(end - first), job->map->in->jobs, gpu_bounce_texel_tile, job);
}

/* ---- Sealed texels ------------------------------------------------------- */

/* A texel is sealed when no light can reach it, such as a texel of a wall
 * that continues inside a column: more than SEALED_SHARE of SEALED_RAYS
 * rays first hit the back of a triangle. The rays leave the texel's points
 * in turn, or its centre when it has none, spread over its hemisphere by
 * the cosine. A share of 10%
 * also caught lit ceilings and railings. The light step, the bounce and
 * the denoiser skip sealed texels. Then each one takes the light of a
 * nearest texel that isn't sealed (fill_sealed). Without this, sealed
 * texels stay black, or the denoiser gives them a little light of a random
 * colour, mostly magenta. Neither shows, but both change BC6H's colours in
 * their 4 x 4 blocks, and the interior light bake's probes read them with
 * bilinear filtering. */
#define SEALED_RAYS 32
#define SEALED_SHARE 0.9f

static void sealed_tile(void* context, int index) {
	BakeJob* job = context;
	const EmissiveLightmap* map = job->map;
	const EmissiveLightmapInput* in = map->in;
	const AeronFlightEmissiveTile* tile = &job->light->tiles[index];
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		const size_t at = tile_texel(map, tile, k);
		const uint32_t t = map->owner[at];
		if (t == NONE)
			continue;
		float front[3], u[3], v[3];
		emissive_triangle_front(in->render, t, front);
		const uint32_t shown = part_bit(in->parts[t]);
		const size_t slot = (size_t)index * TILE_TEXELS + k;
		const uint32_t points = job->point_count[slot];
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
		const float turn = (float)(((uint32_t)at * 2654435761u) >> 16) / 65536.0f * (float)(2.0 * PI);
		uint32_t back = 0;
		for (uint32_t r = 0; r < SEALED_RAYS; ++r) {
			/* Stop once the rays left can't take it above the share. */
			if ((float)(back + SEALED_RAYS - r) <= SEALED_SHARE * (float)SEALED_RAYS)
				break;
			const float* p = points ? &job->points[(slot * POINTS + r % points) * 3] : &job->origin[3 * at];
			const float lift = 2.0f * lift_at(p);
			const float origin[3] = { p[0] + lift * front[0], p[1] + lift * front[1],
									  p[2] + lift * front[2] };
			const float q = ((float)r + 0.5f) / (float)SEALED_RAYS;
			const float phi = (float)r * 2.39996323f + turn;
			const float sin_t = sqrtf(q), cos_t = sqrtf(1.0f - q);
			const float direction[3] = {
				sin_t * (cosf(phi) * u[0] + sinf(phi) * v[0]) + cos_t * front[0],
				sin_t * (cosf(phi) * u[1] + sinf(phi) * v[1]) + cos_t * front[1],
				sin_t * (cosf(phi) * u[2] + sinf(phi) * v[2]) + cos_t * front[2],
			};
			EmissiveHit hit;
			if (!emissive_trace_closest(in->tracer, origin, direction, 1e6f, shown, &hit) ||
				hit.triangle == t)
				continue;
			float hit_front[3];
			emissive_triangle_front(in->render, hit.triangle, hit_front);
			back += dot3(direction, hit_front) > 0.0f;
		}
		job->sealed[at] = (float)back > SEALED_SHARE * (float)SEALED_RAYS ? SEALED : 0;
	}
}

/* Gives each sealed or hidden texel the light of a nearest texel that is
 * neither, found breadth first through the sealed and hidden texels. An
 * emitter's light comes from its entry in the tile of that texel, and is 0
 * when that tile has none. Texels that no other texel reaches keep 0.
 *
 * A sealed texel also takes that texel's sky visibility, because it cast no
 * rays. A hidden texel cast rays, and keeps its own. It is often on the
 * outside of the model, where it sees the sky, while the texel that gives
 * it its light is inside. Returns false when out of memory. */
static bool fill_sealed(BakeJob* job) {
	const EmissiveLightmap* map = job->map;
	const uint32_t w = map->width, h = map->height;
	const size_t n = (size_t)w * h;
	uint32_t* queue = malloc((n + 1) * sizeof *queue);
	uint32_t* from = malloc((n + 1) * sizeof *from);
	const bool ok = queue && from;
	if (ok) {
		size_t tail = 0;
		for (size_t k = 0; k < n; ++k) {
			from[k] = NONE;
			if (map->owner[k] != NONE && !job->sealed[k]) {
				from[k] = (uint32_t)k;
				queue[tail++] = (uint32_t)k;
			}
		}
		for (size_t head = 0; head < tail; ++head) {
			const uint32_t k = queue[head], x = k % w, y = k / w;
			const uint32_t around[4] = { x > 0 ? k - 1 : NONE, x + 1 < w ? k + 1 : NONE, y > 0 ? k - w : NONE,
										 y + 1 < h ? k + w : NONE };
			for (int a = 0; a < 4; ++a) {
				const uint32_t m = around[a];
				if (m == NONE || from[m] != NONE || !job->sealed[m])
					continue;
				from[m] = from[k];
				queue[tail++] = m;
			}
		}
		const EmissiveEmitters* emitters = map->in->emitters;
		for (uint32_t i = 0; i < map->tile_count; ++i)
			for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
				const size_t at = tile_texel(map, &job->light->tiles[i], k);
				if (!job->sealed[at] || from[at] == NONE)
					continue;
				const uint32_t x = from[at] % w, y = from[at] / w;
				const uint32_t j = map->tile_of[(size_t)(y / TILE) * map->tiles_x + x / TILE];
				const uint32_t q = (y % TILE) * TILE + x % TILE;
				if (job->sealed[at] == SEALED)
					job->sky[(size_t)i * TILE_TEXELS + k] = job->sky[(size_t)j * TILE_TEXELS + q];
				for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r) {
					uint32_t r2 = map->reach_first[j];
					while (r2 < map->reach_first[j + 1] && map->reach[r2] != map->reach[r])
						++r2;
					const bool found = r2 < map->reach_first[j + 1];
					for (uint32_t c = 0; c < emitters->block[map->reach[r]].channels; ++c)
						job->values[job->offset[r] + c * TILE_TEXELS + k] =
							found ? job->values[job->offset[r2] + c * TILE_TEXELS + q] : 0.0f;
				}
			}
	}
	free(queue);
	free(from);
	return ok;
}

/* ---- Hidden texels ------------------------------------------------------- */

/* A surface often goes on behind other geometry, such as a wall that goes
 * on above a beam. Its texels there get almost no light, and the sealed test
 * misses many of them. They share BC6H blocks with the lit texels in front,
 * which then get wrong colours. With the interior's open space, a texel is
 * hidden when its light after the bounce is below HIDDEN_DARK times the
 * median light of the texels, and no open voxel centre within HIDDEN_REACH,
 * in front of its triangle, sees the point HIDDEN_LIFT above the texel's
 * centre. After the denoiser, fill_sealed gives hidden texels the light of
 * a nearest texel, as it does for sealed ones. The denoiser still sees
 * them, because its result at the texels around them changes, and less
 * predictably, when they are left out of its input. */
#define HIDDEN_DARK 0.01f
#define HIDDEN_REACH 8.0f
#define HIDDEN_LIFT 0.01f

typedef struct HiddenJob {
	const BakeJob* job;
	const float* light; /* per texel of the lightmap */
	float dark;
	/* The voxel offsets within HIDDEN_REACH, nearest first. */
	const int32_t (*offsets)[3];
	uint32_t offset_count;
	uint8_t* hidden; /* per texel of the lightmap */
	uint64_t* rays;  /* per tile */
} HiddenJob;

static int compare_offsets(const void* a, const void* b) {
	const int32_t* p = a;
	const int32_t* q = b;
	const int32_t dp = p[0] * p[0] + p[1] * p[1] + p[2] * p[2], dq = q[0] * q[0] + q[1] * q[1] + q[2] * q[2];
	return (dp > dq) - (dp < dq);
}

static int compare_light(const void* a, const void* b) {
	const float x = *(const float*)a, y = *(const float*)b;
	return (x > y) - (x < y);
}

static void hidden_tile(void* context, int index) {
	HiddenJob* h = context;
	const EmissiveLightmap* map = h->job->map;
	const EmissiveLightmapInput* in = map->in;
	const EmissiveOpenSpace* space = in->open;
	const AeronFlightEmissiveTile* tile = &h->job->light->tiles[index];
	uint64_t rays = 0;
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		const size_t at = tile_texel(map, tile, k);
		const uint32_t t = map->owner[at];
		if (t == NONE || h->job->sealed[at] || h->light[at] >= h->dark)
			continue;
		float front[3], p[3];
		int32_t v[3];
		emissive_triangle_front(in->render, t, front);
		for (int c = 0; c < 3; ++c) {
			p[c] = map->point[3 * at + c] + HIDDEN_LIFT * front[c];
			v[c] = (int32_t)floorf((p[c] - space->min[c]) / space->voxel);
		}
		const uint32_t shown = part_bit(in->parts[t]);
		bool seen = false;
		for (uint32_t i = 0; i < h->offset_count && !seen; ++i) {
			int32_t q[3];
			bool inside = true;
			for (int c = 0; c < 3; ++c) {
				q[c] = v[c] + h->offsets[i][c];
				inside = inside && q[c] >= 0 && q[c] < space->size[c];
			}
			if (!inside || !space->open[((size_t)q[2] * space->size[1] + q[1]) * space->size[0] + q[0]])
				continue;
			float d[3];
			for (int c = 0; c < 3; ++c)
				d[c] = space->min[c] + ((float)q[c] + 0.5f) * space->voxel - p[c];
			const float length = sqrtf(dot3(d, d));
			if (length > HIDDEN_REACH || dot3(d, front) <= 0.0f)
				continue;
			for (int c = 0; c < 3; ++c)
				d[c] /= length;
			EmissiveHit hit;
			++rays;
			seen = !emissive_trace_closest(in->tracer, p, d, length, shown, &hit);
		}
		h->hidden[at] = !seen;
	}
	h->rays[index] = rays;
}

/* Finds the hidden texels from the light before the denoiser, and marks them
 * as HIDDEN in job->sealed. Returns false when out of memory. */
static bool find_hidden(BakeJob* job) {
	const EmissiveLightmap* map = job->map;
	const EmissiveEmitters* emitters = map->in->emitters;
	const EmissiveOpenSpace* space = map->in->open;
	const uint64_t start = Aeron_NowUs();
	const size_t n = (size_t)map->width * map->height;
	const int32_t cells = (int32_t)ceilf(HIDDEN_REACH / space->voxel);
	const uint32_t side = (uint32_t)(2 * cells + 1);
	HiddenJob h = { .job = job, .offset_count = side * side * side };
	float* light = calloc(n + 1, sizeof *light);
	float* sorted = malloc((n + 1) * sizeof *sorted);
	int32_t (*offsets)[3] = malloc(((size_t)h.offset_count + 1) * sizeof *offsets);
	h.hidden = calloc(n + 1, 1);
	h.rays = calloc((size_t)map->tile_count + 1, sizeof *h.rays);
	const bool ok = light && sorted && offsets && h.hidden && h.rays;
	if (ok) {
		/* Each texel's luminance, with every emitter at its brightest. */
		for (uint32_t i = 0; i < map->tile_count; ++i)
			for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r) {
				const EmissiveEmitter* e = &emitters->emitters[map->reach[r]];
				const float* v = &job->values[job->offset[r]];
				const bool rgb = emitters->block[map->reach[r]].channels == 3;
				for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
					const float l =
						rgb ? 0.2126f * v[k] + 0.7152f * v[TILE_TEXELS + k] + 0.0722f * v[2 * TILE_TEXELS + k]
							: v[k];
					light[tile_texel(map, &job->light->tiles[i], k)] += l * e->peak;
				}
			}
		size_t count = 0;
		for (size_t at = 0; at < n; ++at)
			if (map->owner[at] != NONE && !job->sealed[at])
				sorted[count++] = light[at];
		qsort(sorted, count, sizeof *sorted, compare_light);
		h.light = light;
		h.dark = count ? HIDDEN_DARK * sorted[count / 2] : 0.0f;
		uint32_t o = 0;
		for (int32_t z = -cells; z <= cells; ++z)
			for (int32_t y = -cells; y <= cells; ++y)
				for (int32_t x = -cells; x <= cells; ++x) {
					offsets[o][0] = x;
					offsets[o][1] = y;
					offsets[o][2] = z;
					++o;
				}
		qsort(offsets, h.offset_count, sizeof *offsets, compare_offsets);
		h.offsets = (const int32_t (*)[3])offsets;
		envmap_parallel_for((int)map->tile_count, map->in->jobs, hidden_tile, &h);
		uint32_t hidden = 0;
		uint64_t rays = 0;
		for (size_t at = 0; at < n; ++at)
			if (h.hidden[at]) {
				job->sealed[at] = HIDDEN;
				++hidden;
			}
		for (uint32_t i = 0; i < map->tile_count; ++i)
			rays += h.rays[i];
		ToolLog_Write(
			TOOL_LOG_DETAIL,
			"[aeron_gltf_cook] emissive light: %u of %u texels are hidden (%.2f%%), %llu rays, %.2f s",
			hidden, map->owned_count, 100.0 * hidden / (map->owned_count ? map->owned_count : 1),
			(unsigned long long)rays, (double)(Aeron_NowUs() - start) / 1e6);
	}
	free(light);
	free(sorted);
	free(offsets);
	free(h.hidden);
	free(h.rays);
	return ok;
}

/* ---- The bake ------------------------------------------------------------ */

/* Denoises the sky visibility, as the light of an emitter with one channel
 * that reaches every tile. With 64 rays per texel, its noise is about 0.06
 * where half the sky shows. */
static EmissiveGpuResult denoise_sky(BakeJob* job, AeronEmissiveLightGpu* gpu,
									 const EmissiveDenoiseInput* light) {
	const uint32_t tiles = job->map->tile_count;
	const AeronFlightEmissiveEmitter block = { .channels = 1 };
	const EmissiveEmitters sky = { .count = 1, .block = (AeronFlightEmissiveEmitter*)&block };
	uint32_t* reach_first = malloc(((size_t)tiles + 1) * sizeof *reach_first);
	uint32_t* reach = calloc((size_t)tiles + 1, sizeof *reach);
	size_t* offset = malloc(((size_t)tiles + 1) * sizeof *offset);
	EmissiveGpuResult result = EMISSIVE_GPU_OUT_OF_MEMORY;
	if (reach_first && reach && offset) {
		for (uint32_t i = 0; i <= tiles; ++i) {
			reach_first[i] = i;
			offset[i] = (size_t)i * TILE_TEXELS;
		}
		EmissiveDenoiseInput input = *light;
		input.emitters = &sky;
		input.reach_first = reach_first;
		input.reach = reach;
		input.offset = offset;
		result = emissive_denoise(gpu, &input, job->sky);
	}
	free(reach_first);
	free(reach);
	free(offset);
	return result;
}

/* Runs the light step with `samples` samples per texel, then `bounces`
 * passes of the bounce, then the denoiser. With `sky`, it also denoises the
 * sky visibility. The bounce starts from the light step's light before
 * denoising. A texel's bounce is the mean of the light of many texels, so
 * their noise matters little, and the denoiser removes all the noise at the
 * end. In each pass, rays find the bounce from the cooler sources. Then the
 * light step runs again with the hot sources as emitters and adds their
 * bounce. Each pass after the first reflects the light that the pass before
 * it added.
 *
 * A model without emitters has no light to bake. With `sky`, its bake only
 * casts the rays of the last bounce pass, which give the sky visibility. It
 * casts the same rays as a bake with emitters, so that a model's sky
 * visibility doesn't depend on its emitters. */
static EmissiveGpuResult bake_light(BakeJob* job, uint32_t samples, uint32_t hot_samples, uint32_t bounces,
									bool sky, EmissiveLightmapReport* report) {
	EmissiveLightmap* map = job->map;
	AeronEmissiveLightGpu* gpu = map->in->gpu;
	const EmissiveGpuLightInput light_input = {
		.emitters = map->in->emitters,
		.tracer = map->in->tracer,
		.tile_count = map->tile_count,
		.reach_first = map->reach_first,
		.reach = map->reach,
		.offset = job->offset,
		.samples = samples,
		.min_samples = MIN_SAMPLES,
		.points = true,
		.texels = gpu_texels,
		.context = job,
	};
	EmissiveGpuLightInput hot_input = light_input;
	hot_input.emitters = &job->hot;
	hot_input.samples = hot_samples ? hot_samples : EMISSIVE_LIGHT_HOT_SAMPLES;
	hot_input.min_samples = HOT_MIN_SAMPLES;
	hot_input.add = true;
	EmissiveGpuBounceInput bounce_input = {
		.tracer = map->in->tracer,
		.corner_uvs = job->light->corner_uvs,
		.corner_count = job->light->corner_count,
		.width = map->width,
		.height = map->height,
		.tile_count = map->tile_count,
		.points = true,
		.texels = gpu_bounce_texels,
		.hits = gpu_hits,
		.context = job,
	};
	const size_t texel_count = (size_t)map->width * map->height;
	uint32_t* denoise_owner = malloc((texel_count + 1) * sizeof *denoise_owner);
	if (!denoise_owner)
		return EMISSIVE_GPU_OUT_OF_MEMORY;
	const EmissiveDenoiseInput denoise_input = {
		.emitters = map->in->emitters,
		.width = map->width,
		.height = map->height,
		.tiles = job->light->tiles,
		.tile_count = map->tile_count,
		.reach_first = map->reach_first,
		.reach = map->reach,
		.offset = job->offset,
		.owner = denoise_owner,
		.charts = map->in->charts,
		.jobs = map->in->jobs,
	};
	const bool dark = map->in->emitters->count == 0;
	emissive_gpu_lock(gpu);
	EmissiveGpuResult result = EMISSIVE_GPU_DONE;
	if (dark) {
		envmap_parallel_for((int)map->tile_count, map->in->jobs, points_and_sealed_tile, job);
	} else {
		/* Finding the points and the sealed texels takes the CPU about as
		 * long as the light step takes the GPU. So the light step finds
		 * those of each batch as it fills it, while the GPU works on the
		 * batch before. */
		job->find_points = true;
		result = emissive_gpu_light(gpu, &light_input, job->values, &report->rays);
		job->find_points = false;
	}
	log_points(job);
	/* The denoiser sees the sealed texels as texels that no triangle reads. */
	for (size_t k = 0; k < texel_count; ++k)
		denoise_owner[k] = job->sealed[k] ? NONE : map->owner[k];
	if (result == EMISSIVE_GPU_DONE && dark && sky && bounces) {
		const uint64_t start = Aeron_NowUs();
		bounce_input.pass = bounces - 1;
		result = emissive_gpu_bounce(gpu, &bounce_input, &report->bounce_rays);
		report->bounce_seconds += (double)(Aeron_NowUs() - start) / 1e6;
	} else if (result == EMISSIVE_GPU_DONE && !dark) {
		const uint64_t start = Aeron_NowUs();
		job->sources = job->values;
		/* The light before the pass, and what the pass before added. */
		float* before = NULL;
		float* added = NULL;
		if (bounces > 1) {
			before = malloc((job->value_count + 1) * sizeof *before);
			added = malloc((job->value_count + 1) * sizeof *added);
			if (!before || !added)
				result = EMISSIVE_GPU_OUT_OF_MEMORY;
		}
		for (uint32_t pass = 0; result == EMISSIVE_GPU_DONE && pass < bounces; ++pass) {
			if (pass > 0) {
				for (size_t i = 0; i < job->value_count; ++i)
					added[i] = job->values[i] - before[i];
				job->sources = added;
			}
			if (before)
				memcpy(before, job->values, job->value_count * sizeof *before);
			bounce_input.pass = pass;
			float thresholds[AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS];
			result = find_sources(job) && hot_thresholds(job, thresholds) && hot_emitters(job, thresholds)
						 ? emissive_gpu_bounce(gpu, &bounce_input, &report->bounce_rays)
						 : EMISSIVE_GPU_OUT_OF_MEMORY;
			free_sources(job);
			if (result == EMISSIVE_GPU_DONE)
				result = emissive_gpu_light(gpu, &hot_input, job->values, &report->bounce_rays);
			free_hot(job);
			if (bounces > 1 && result == EMISSIVE_GPU_DONE) {
				double total = 0.0, previous = 0.0;
				for (size_t i = 0; i < job->value_count; ++i) {
					total += job->values[i];
					previous += before[i];
				}
				ToolLog_Write(TOOL_LOG_DETAIL,
							  "[aeron_gltf_cook] emissive light: bounce pass %u adds %.2f%% of the light",
							  pass + 1, previous > 0.0 ? 100.0 * (total - previous) / previous : 0.0);
			}
		}
		job->sources = NULL;
		free(before);
		free(added);
		report->bounce_seconds += (double)(Aeron_NowUs() - start) / 1e6;
	}
	if (result == EMISSIVE_GPU_DONE && !dark && map->in->open && !find_hidden(job))
		result = EMISSIVE_GPU_OUT_OF_MEMORY;
	if (result == EMISSIVE_GPU_DONE) {
		const uint64_t start = Aeron_NowUs();
		if (!dark)
			result = emissive_denoise(gpu, &denoise_input, job->values);
		if (result == EMISSIVE_GPU_DONE && sky)
			result = denoise_sky(job, gpu, &denoise_input);
		report->denoise_seconds += (double)(Aeron_NowUs() - start) / 1e6;
	}
	emissive_gpu_unlock(gpu);
	if (result == EMISSIVE_GPU_DONE && !fill_sealed(job))
		result = EMISSIVE_GPU_OUT_OF_MEMORY;
	free(denoise_owner);
	return result;
}

/* Writes the sky visibility into the block, as unorm8. Texels that no
 * triangle reads get 1. Returns false when out of memory. */
static bool store_sky(const BakeJob* job, AeronFlightEmissiveLight* light) {
	const EmissiveLightmap* map = job->map;
	const size_t count = (size_t)map->tile_count * TILE_TEXELS;
	light->sky_visibility = malloc(count + 1);
	if (!light->sky_visibility)
		return false;
	light->flags |= AERON_FLIGHT_EMISSIVE_LIGHT_SKY_VISIBILITY;
	for (uint32_t i = 0; i < map->tile_count; ++i)
		for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
			const size_t at = (size_t)i * TILE_TEXELS + k;
			const float v = map->owner[tile_texel(map, &light->tiles[i], k)] == NONE ? 1.0f : job->sky[at];
			light->sky_visibility[at] = (uint8_t)lrintf(fminf(fmaxf(v, 0.0f), 1.0f) * 255.0f);
		}
	return true;
}

/* Makes the arrays of a bake. Returns false when out of memory. */
static bool job_open(BakeJob* job, EmissiveLightmap* map, const AeronFlightEmissiveLight* light) {
	const EmissiveEmitters* emitters = map->in->emitters;
	const uint32_t entries = map->reach_first[map->tile_count];
	*job = (BakeJob) { .map = map, .light = light };
	job->offset = malloc(((size_t)entries + 1) * sizeof *job->offset);
	job->rays = calloc((size_t)map->tile_count + 1, sizeof *job->rays);
	size_t values = 0;
	for (uint32_t r = 0; job->offset && r < entries; ++r) {
		job->offset[r] = values;
		values += (size_t)TILE_TEXELS * emitters->block[map->reach[r]].channels;
	}
	job->value_count = values;
	job->values = calloc(values + 1, sizeof *job->values);
	job->origin = calloc((size_t)map->width * map->height * 3 + 1, sizeof *job->origin);
	job->points = malloc(((size_t)map->tile_count * TILE_TEXELS * POINTS * 3 + 1) * sizeof *job->points);
	job->point_count = malloc((size_t)map->tile_count * TILE_TEXELS + 1);
	job->sealed = calloc((size_t)map->width * map->height + 1, 1);
	job->sky = malloc(((size_t)map->tile_count * TILE_TEXELS + 1) * sizeof *job->sky);
	return job->offset && job->rays && job->values && job->origin && job->points && job->point_count &&
		   job->sealed && job->sky;
}

static void job_close(BakeJob* job) {
	free(job->offset);
	free(job->rays);
	free(job->values);
	free(job->origin);
	free(job->points);
	free(job->point_count);
	free(job->sky);
	free(job->sealed);
}

void emissive_lightmap_used(const EmissiveLightmap* map, const AeronFlightEmissiveLight* light,
							uint64_t* used) {
	for (uint32_t i = 0; i < map->tile_count; ++i) {
		used[i] = 0;
		for (uint32_t k = 0; k < TILE_TEXELS; ++k)
			if (map->owner[tile_texel(map, &light->tiles[i], k)] != NONE)
				used[i] |= (uint64_t)1 << k;
	}
}

bool emissive_lightmap_bake(EmissiveLightmap* map, AeronFlightEmissiveLight* light, uint32_t samples,
							uint32_t hot_samples, EmissiveLightmapReport* report) {
	const EmissiveEmitters* emitters = map->in->emitters;
	const uint32_t entries = map->reach_first[map->tile_count];
	BakeJob job;
	bool ok = job_open(&job, map, light);
	const EmissiveGpuResult result =
		ok ? bake_light(&job, samples ? samples : EMISSIVE_LIGHT_SAMPLES, hot_samples, 1, true, report)
		   : EMISSIVE_GPU_OUT_OF_MEMORY;
	ok = result == EMISSIVE_GPU_DONE;
	for (uint32_t i = 0; ok && i < map->tile_count; ++i)
		report->rays += job.rays[i];
	/* Keep the entries whose light reaches the threshold and its share of
	 * the texel's light at some texel of their tile, then compress their
	 * light. A tile holds texels of unrelated charts, so a share of the
	 * tile's brightest light would drop an emitter from texels where it
	 * matters. Each tile lists its RGB entries first, as the format wants. */
	const float** kept = NULL;
	uint64_t* used = NULL;
	if (ok) {
		light->entries = malloc(((size_t)entries + 1) * sizeof *light->entries);
		kept = malloc(((size_t)entries + 1) * sizeof *kept);
		used = malloc(((size_t)map->tile_count + 1) * sizeof *used);
		ok = light->entries && kept && used;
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
				texel_light[k] += entry_light(&job, job.values, map->reach[r], r, k);
		/* The reach of a tile is at most one entry per emitter. */
		bool keep[AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS];
		for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r) {
			const uint32_t e = map->reach[r];
			bool* keep_r = &keep[r - map->reach_first[i]];
			*keep_r = false;
			for (uint32_t k = 0; k < TILE_TEXELS && !*keep_r; ++k) {
				const float light_k = entry_light(&job, job.values, e, r, k);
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
				kept[light->entry_count] = &job.values[job.offset[r]];
				light->entries[light->entry_count++] = (AeronFlightEmissiveEntry) { (uint16_t)e, 0 };
			}
		tile->entry_count = (uint16_t)(light->entry_count - tile->entry_first);
		tile->rgb_count = (uint16_t)(light->bc6h_tile_count - tile->bc6h_first);
	}
	if (ok)
		emissive_lightmap_used(map, light, used);
	ok = ok && emissive_compress(light, kept, used, map->in->jobs) && store_sky(&job, light);
	if (result == EMISSIVE_GPU_NO_ROOM)
		ToolLog_Write(TOOL_LOG_ERROR,
					  "[aeron_gltf_cook] emissive light: the GPU has no room for the bake: %s",
					  SDL_GetError());
	else if (!ok)
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] emissive light: out of memory");
	report->entries = light->entry_count;
	free(kept);
	free(used);
	job_close(&job);
	return ok;
}

bool emissive_lightmap_bake_rgb(EmissiveLightmap* map, const AeronFlightEmissiveLight* light,
								uint32_t samples, uint32_t hot_samples, uint32_t bounces, float* rgb,
								float* sky, EmissiveLightmapReport* report) {
	const EmissiveEmitters* emitters = map->in->emitters;
	for (uint32_t e = 0; e < emitters->count; ++e)
		if (emitters->block[e].kind != AERON_FLIGHT_EMISSIVE_STATIC) {
			ToolLog_Write(TOOL_LOG_ERROR,
						  "[aeron_gltf_cook] emissive light: the RGB bake takes only static emitters");
			return false;
		}
	BakeJob job;
	bool ok = job_open(&job, map, light);
	const EmissiveGpuResult result = ok ? bake_light(&job, samples, hot_samples, bounces, sky != NULL, report)
										: EMISSIVE_GPU_OUT_OF_MEMORY;
	ok = result == EMISSIVE_GPU_DONE;
	for (uint32_t i = 0; ok && i < map->tile_count; ++i)
		report->rays += job.rays[i];
	if (ok) {
		memset(rgb, 0, (size_t)map->width * map->height * 3 * sizeof *rgb);
		for (uint32_t i = 0; i < map->tile_count; ++i)
			for (uint32_t r = map->reach_first[i]; r < map->reach_first[i + 1]; ++r)
				for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
					const size_t at = tile_texel(map, &light->tiles[i], k);
					if (map->owner[at] == NONE)
						continue;
					for (uint32_t c = 0; c < 3; ++c)
						rgb[3 * at + c] += job.values[job.offset[r] + c * TILE_TEXELS + k];
				}
	}
	if (ok && sky) {
		for (size_t at = 0; at < (size_t)map->width * map->height; ++at)
			sky[at] = -1.0f;
		for (uint32_t i = 0; i < map->tile_count; ++i)
			for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
				const size_t at = tile_texel(map, &light->tiles[i], k);
				if (map->owner[at] != NONE)
					sky[at] = fminf(fmaxf(job.sky[(size_t)i * TILE_TEXELS + k], 0.0f), 1.0f);
			}
	}
	if (result == EMISSIVE_GPU_NO_ROOM)
		ToolLog_Write(TOOL_LOG_ERROR,
					  "[aeron_gltf_cook] emissive light: the GPU has no room for the bake: %s",
					  SDL_GetError());
	else if (!ok)
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] emissive light: out of memory");
	job_close(&job);
	return ok;
}
