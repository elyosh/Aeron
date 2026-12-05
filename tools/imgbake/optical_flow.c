/*
 * optical_flow — see optical_flow.h.
 *
 * The flow is found on a pyramid of the two pictures, from the coarsest level to the finest one, which is
 * half the input's size. On each level:
 *   1. Each patch starts from the flow of the level above, at the patch's centre.
 *   2. Two passes go over the patches, the first from the top left and the second back from the bottom
 *      right. A patch first tries the vectors of the patches just before it in the pass, on its row and
 *      on its column, and keeps the one that matches best. Then Gauss-Newton iterations refine it. They
 *      compare the patch with its mean removed, so a change of brightness between the pictures isn't a
 *      mismatch. A vector that ends up further than a patch's side from where it started is dropped.
 *   3. Each texel's flow is the mean of the vectors of the patches over it, each weighted by how well it
 *      matches that texel.
 *   4. The flow is scaled up and doubled for the next level.
 * At the end, the finest level's flow is scaled up to the input's size.
 */
#include "optical_flow.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PATCH 8        /* patch side, in texels */
#define STRIDE 3       /* distance between patches */
#define ITERATIONS 25  /* Gauss-Newton iterations of a patch, shared by the passes */
#define PASSES 2       /* passes of spatial propagation */
#define FINEST_LEVEL 1 /* the input itself isn't searched: the finest level is half its size */
#define BORDER 16      /* texels of picture b repeated around it, so that a patch can move past the edge */
#define EPSILON 0.001f
#define MAX_LEVELS 16
#define BLUR_RADIUS 8 /* the consistency check's blur: a Gaussian of sigma 2 over 17 texels */
#define BLUR_SIGMA 2.0f

/* A level of the pyramid. */
typedef struct Level {
	int      w, h;
	uint8_t *a, *b;   /* the two pictures */
	uint8_t* b_ext;   /* picture b with BORDER texels repeated around it */
	int16_t *ax, *ay; /* the gradients of picture a */
	float *  ux, *uy; /* the dense flow */
} Level;

/* The patches of a level, and what the search keeps for each one. */
typedef struct Patches {
	int    ws, hs;  /* patches across and down */
	float *vx, *vy; /* each patch's vector */
	/* the sums of the gradients' products and of the gradients over the patch */
	float *gxx, *gyy, *gxy, *gx, *gy;
} Patches;

/* ---- pictures ---- */

/* The index of texel i on a side of n texels, mirrored at the edges without repeating the edge texel. */
static int mirror(int i, int n) {
	if (n == 1)
		return 0;
	while (i < 0 || i >= n)
		i = i < 0 ? -i : 2 * n - 2 - i;
	return i;
}

/* Scales a sw×sh picture to dw×dh by averaging the texels each new texel covers. `rows` holds dw×sh floats.
 */
static void resize_area(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh, float* rows) {
	const double sx = (double)sw / dw, sy = (double)sh / dh;
	for (int y = 0; y < sh; ++y)
		for (int x = 0; x < dw; ++x) {
			const double x0 = x * sx, x1 = x0 + sx;
			double       sum = 0.0;
			for (int k = (int)x0; k < sw && k < x1; ++k)
				sum += src[y * sw + k] * (fmin(x1, k + 1.0) - fmax(x0, (double)k));
			rows[y * dw + x] = (float)(sum / sx);
		}
	for (int y = 0; y < dh; ++y) {
		const double y0 = y * sy, y1 = y0 + sy;
		for (int x = 0; x < dw; ++x) {
			double sum = 0.0;
			for (int k = (int)y0; k < sh && k < y1; ++k)
				sum += rows[k * dw + x] * (fmin(y1, k + 1.0) - fmax(y0, (double)k));
			const double v  = floor(sum / sy + 0.5);
			dst[y * dw + x] = (uint8_t)(v < 0.0 ? 0.0 : v > 255.0 ? 255.0 : v);
		}
	}
}

/* Scales a sw×sh flow channel to dw×dh by bilinear filtering, with texel centres lined up, and multiplies it
 * by `scale`. */
static void resize_linear(const float* src, int sw, int sh, float* dst, int dw, int dh, float scale) {
	const float fx = (float)sw / dw, fy = (float)sh / dh;
	for (int y = 0; y < dh; ++y) {
		float sy = (y + 0.5f) * fy - 0.5f;
		int   y0 = (int)floorf(sy);
		float ty = sy - y0;
		if (y0 < 0)
			y0 = 0, ty = 0.0f;
		if (y0 >= sh - 1)
			y0 = sh - 1, ty = 0.0f;
		const int y1 = y0 + 1 < sh ? y0 + 1 : y0;
		for (int x = 0; x < dw; ++x) {
			float sx = (x + 0.5f) * fx - 0.5f;
			int   x0 = (int)floorf(sx);
			float tx = sx - x0;
			if (x0 < 0)
				x0 = 0, tx = 0.0f;
			if (x0 >= sw - 1)
				x0 = sw - 1, tx = 0.0f;
			const int   x1     = x0 + 1 < sw ? x0 + 1 : x0;
			const float top    = src[y0 * sw + x0] + (src[y0 * sw + x1] - src[y0 * sw + x0]) * tx;
			const float bottom = src[y1 * sw + x0] + (src[y1 * sw + x1] - src[y1 * sw + x0]) * tx;
			dst[y * dw + x]    = (top + (bottom - top) * ty) * scale;
		}
	}
}

/* The 3×3 Sobel gradients of a w×h picture. */
static void gradients(const uint8_t* p, int w, int h, int16_t* gx, int16_t* gy) {
	for (int y = 0; y < h; ++y) {
		const uint8_t* up   = p + mirror(y - 1, h) * w;
		const uint8_t* row  = p + y * w;
		const uint8_t* down = p + mirror(y + 1, h) * w;
		for (int x = 0; x < w; ++x) {
			const int l = mirror(x - 1, w), r = mirror(x + 1, w);
			gx[y * w + x] = (int16_t)((up[r] + 2 * row[r] + down[r]) - (up[l] + 2 * row[l] + down[l]));
			gy[y * w + x] = (int16_t)((down[l] + 2 * down[x] + down[r]) - (up[l] + 2 * up[x] + up[r]));
		}
	}
}

/* ---- the patch search ---- */

/* Where a patch of picture a moved by (ux, uy) reads picture b: its top left texel in b_ext and the bilinear
 * weights. The patch stays at least one texel over the picture. */
typedef struct Spot {
	const uint8_t* b;
	float          w00, w01, w10, w11;
} Spot;

static Spot spot_at(const Level* l, int i, int j, float ux, float uy) {
	const int   we = l->w + 2 * BORDER;
	float       bi = fminf(fmaxf(i + uy + BORDER, BORDER - PATCH + 1.0f), BORDER + l->h - 1.0f);
	float       bj = fminf(fmaxf(j + ux + BORDER, BORDER - PATCH + 1.0f), BORDER + l->w - 1.0f);
	const float di = bi - floorf(bi), dj = bj - floorf(bj);
	const Spot  s = { l->b_ext + (int)bi * we + (int)bj, (1.0f - di) * (1.0f - dj), (1.0f - di) * dj,
					  di * (1.0f - dj), di * dj };
	return s;
}

/* How badly the patch at (i, j) matches picture b when moved by (ux, uy): the sum of the squared differences,
 * with their mean removed. */
static float patch_error(const Level* l, int i, int j, float ux, float uy) {
	const Spot     s   = spot_at(l, i, j, ux, uy);
	const int      we  = l->w + 2 * BORDER;
	const uint8_t* a   = l->a + i * l->w + j;
	float          sum = 0.0f, sum_sq = 0.0f;
	for (int r = 0; r < PATCH; ++r)
		for (int c = 0; c < PATCH; ++c) {
			const uint8_t* b = s.b + r * we + c;
			const float d = s.w00 * b[0] + s.w01 * b[1] + s.w10 * b[we] + s.w11 * b[we + 1] - a[r * l->w + c];
			sum += d;
			sum_sq += d * d;
		}
	return sum_sq - sum * sum / (PATCH * PATCH);
}

/* The patch's error, as patch_error, and the gradient of the error for a Gauss-Newton step, in d_ux and d_uy.
 */
static float patch_step(const Level* l, const Patches* p, int k, int i, int j, float ux, float uy,
						float* d_ux, float* d_uy) {
	const Spot     s   = spot_at(l, i, j, ux, uy);
	const int      we  = l->w + 2 * BORDER;
	const uint8_t* a   = l->a + i * l->w + j;
	const int16_t* ax  = l->ax + i * l->w + j;
	const int16_t* ay  = l->ay + i * l->w + j;
	float          sum = 0.0f, sum_sq = 0.0f, sum_x = 0.0f, sum_y = 0.0f;
	for (int r = 0; r < PATCH; ++r)
		for (int c = 0; c < PATCH; ++c) {
			const uint8_t* b = s.b + r * we + c;
			const float d = s.w00 * b[0] + s.w01 * b[1] + s.w10 * b[we] + s.w11 * b[we + 1] - a[r * l->w + c];
			sum += d;
			sum_sq += d * d;
			sum_x += d * ax[r * l->w + c];
			sum_y += d * ay[r * l->w + c];
		}
	const float n = (float)(PATCH * PATCH);
	*d_ux         = sum_x - sum * p->gx[k] / n;
	*d_uy         = sum_y - sum * p->gy[k] / n;
	return sum_sq - sum * sum / n;
}

/* Sums the gradients of picture a over each patch, for the Gauss-Newton steps. */
static void sum_gradients(const Level* l, Patches* p) {
	for (int is = 0; is < p->hs; ++is)
		for (int js = 0; js < p->ws; ++js) {
			float xx = 0.0f, yy = 0.0f, xy = 0.0f, x = 0.0f, y = 0.0f;
			for (int r = 0; r < PATCH; ++r)
				for (int c = 0; c < PATCH; ++c) {
					const int   t  = (is * STRIDE + r) * l->w + js * STRIDE + c;
					const float gx = l->ax[t], gy = l->ay[t];
					xx += gx * gx;
					yy += gy * gy;
					xy += gx * gy;
					x += gx;
					y += gy;
				}
			const int k = is * p->ws + js;
			p->gxx[k] = xx, p->gyy[k] = yy, p->gxy[k] = xy, p->gx[k] = x, p->gy[k] = y;
		}
}

/* Finds each patch's vector, in two passes of spatial propagation and Gauss-Newton steps. */
static void search(const Level* l, Patches* p) {
	const int steps = ITERATIONS / PASSES;
	for (int pass = 0; pass < PASSES; ++pass) {
		const int dir = pass % 2 == 0 ? 1 : -1;
		const int is0 = dir > 0 ? 0 : p->hs - 1, is_end = dir > 0 ? p->hs : -1;
		const int js0 = dir > 0 ? 0 : p->ws - 1, js_end = dir > 0 ? p->ws : -1;
		for (int is = is0; is != is_end; is += dir)
			for (int js = js0; js != js_end; js += dir) {
				const int i = is * STRIDE, j = js * STRIDE, k = is * p->ws + js;
				if (pass == 0) {
					/* the flow of the level above, at the patch's centre */
					p->vx[k] = l->ux[(i + PATCH / 2) * l->w + j + PATCH / 2];
					p->vy[k] = l->uy[(i + PATCH / 2) * l->w + j + PATCH / 2];
				}
				/* the vectors of the patches just before it in this pass */
				float     best      = patch_error(l, i, j, p->vx[k], p->vy[k]);
				const int before[2] = { js != js0 ? k - dir : -1, is != is0 ? k - dir * p->ws : -1 };
				for (int c = 0; c < 2; ++c) {
					if (before[c] < 0)
						continue;
					const float e = patch_error(l, i, j, p->vx[before[c]], p->vy[before[c]]);
					if (e < best) {
						best     = e;
						p->vx[k] = p->vx[before[c]];
						p->vy[k] = p->vy[before[c]];
					}
				}
				/* Gauss-Newton steps with the inverse of the patch's structure tensor */
				float det = p->gxx[k] * p->gyy[k] - p->gxy[k] * p->gxy[k];
				if (fabsf(det) < EPSILON)
					det = EPSILON;
				const float inv11 = p->gyy[k] / det, inv12 = -p->gxy[k] / det, inv22 = p->gxx[k] / det;
				float       ux = p->vx[k], uy = p->vy[k], previous = INFINITY;
				for (int t = 0; t < steps; ++t) {
					float       d_ux, d_uy;
					const float e = patch_step(l, p, k, i, j, ux, uy, &d_ux, &d_uy);
					ux -= inv11 * d_ux + inv12 * d_uy;
					uy -= inv12 * d_ux + inv22 * d_uy;
					if (e >= previous)
						break;
					previous = e;
				}
				if (hypotf(ux - p->vx[k], uy - p->vy[k]) <= PATCH)
					p->vx[k] = ux, p->vy[k] = uy;
			}
	}
}

/* Each texel's flow: the mean of the vectors of the patches over it, each weighted by how well it matches the
 * texel. A texel past the last patch takes the last patches. */
static void densify(const Patches* p, Level* l) {
	const int w = l->w, h = l->h;
	int       is_first = 0, is_last = -1;
	for (int i = 0; i < h; ++i) {
		if (i % STRIDE == 0 && i + PATCH <= h)
			is_last++;
		if (i - PATCH >= 0 && (i - PATCH) % STRIDE == 0 && is_first < is_last)
			is_first++;
		int js_first = 0, js_last = -1;
		for (int j = 0; j < w; ++j) {
			if (j % STRIDE == 0 && j + PATCH <= w)
				js_last++;
			if (j - PATCH >= 0 && (j - PATCH) % STRIDE == 0 && js_first < js_last)
				js_first++;
			float sum_x = 0.0f, sum_y = 0.0f, sum_w = 0.0f;
			for (int is = is_first; is <= is_last; ++is)
				for (int js = js_first; js <= js_last; ++js) {
					const int   k  = is * p->ws + js;
					const float jm = fminf(fmaxf(j + p->vx[k], 0.0f), w - 1.0f - EPSILON);
					const float im = fminf(fmaxf(i + p->vy[k], 0.0f), h - 1.0f - EPSILON);
					const int   jl = (int)jm, il = (int)im, ju = jl + 1, iu = il + 1;
					const float d      = (jm - jl) * (im - il) * l->b[iu * w + ju] +
										 (ju - jm) * (im - il) * l->b[iu * w + jl] +
										 (jm - jl) * (iu - im) * l->b[il * w + ju] +
										 (ju - jm) * (iu - im) * l->b[il * w + jl] - l->a[i * w + j];
					const float weight = 1.0f / fmaxf(1.0f, fabsf(d));
					sum_x += weight * p->vx[k];
					sum_y += weight * p->vy[k];
					sum_w += weight;
				}
			l->ux[i * w + j] = sum_x / sum_w;
			l->uy[i * w + j] = sum_y / sum_w;
		}
	}
}

/* ---- the pyramid ---- */

static void free_level(Level* l) {
	free(l->a), free(l->b), free(l->b_ext), free(l->ax), free(l->ay), free(l->ux), free(l->uy);
	memset(l, 0, sizeof *l);
}

/* Makes a level of w×h from the pictures of the level below (or the input), sw×sh. Returns false when memory
 * runs out. */
static bool make_level(Level* l, int w, int h, const uint8_t* a, const uint8_t* b, int sw, int sh) {
	const size_t n = (size_t)w * h, we = (size_t)w + 2 * BORDER, he = (size_t)h + 2 * BORDER;
	l->w = w, l->h = h;
	l->a = malloc(n), l->b = malloc(n), l->b_ext = malloc(we * he);
	l->ax = malloc(n * sizeof(int16_t)), l->ay = malloc(n * sizeof(int16_t));
	l->ux = calloc(n, sizeof(float)), l->uy = calloc(n, sizeof(float));
	float* rows = malloc((size_t)w * sh * sizeof(float));
	if (!l->a || !l->b || !l->b_ext || !l->ax || !l->ay || !l->ux || !l->uy || !rows) {
		free(rows);
		return false;
	}
	resize_area(a, sw, sh, l->a, w, h, rows);
	resize_area(b, sw, sh, l->b, w, h, rows);
	free(rows);
	for (size_t y = 0; y < he; ++y) {
		const int sy = y < BORDER ? 0 : y - BORDER >= (size_t)h ? h - 1 : (int)(y - BORDER);
		for (size_t x = 0; x < we; ++x) {
			const int sx         = x < BORDER ? 0 : x - BORDER >= (size_t)w ? w - 1 : (int)(x - BORDER);
			l->b_ext[y * we + x] = l->b[sy * w + sx];
		}
	}
	gradients(l->a, w, h, l->ax, l->ay);
	return true;
}

bool optical_flow_compute(const uint8_t* a, const uint8_t* b, int w, int h, float* out_flow) {
	if (!a || !b || !out_flow || w < PATCH || h < PATCH)
		return false;
	/* The coarsest level allows a motion of about a quarter of the picture, and still holds a patch. */
	const int longest = w > h ? w : h, shortest = w < h ? w : h;
	int       coarsest = (int)(log(longest / (4.0 * PATCH)) / log(2.0) + 0.5);
	const int deepest  = (int)(log(shortest / (double)PATCH) / log(2.0));
	if (coarsest > deepest)
		coarsest = deepest;
	if (coarsest < 0)
		coarsest = 0;
	if (coarsest >= MAX_LEVELS)
		coarsest = MAX_LEVELS - 1;
	const int finest = coarsest < FINEST_LEVEL ? coarsest : FINEST_LEVEL;

	Level   levels[MAX_LEVELS];
	Patches p;
	memset(levels, 0, sizeof levels);
	memset(&p, 0, sizeof p);
	bool ok = true;
	for (int i = finest; ok && i <= coarsest; ++i) {
		if (i == finest)
			ok = make_level(&levels[i], w >> finest, h >> finest, a, b, w, h);
		else
			ok = make_level(&levels[i], levels[i - 1].w / 2, levels[i - 1].h / 2, levels[i - 1].a,
							levels[i - 1].b, levels[i - 1].w, levels[i - 1].h);
	}
	/* the patch buffers, sized for the finest level */
	const size_t patches =
		(size_t)(1 + (levels[finest].w - PATCH) / STRIDE) * (1 + (levels[finest].h - PATCH) / STRIDE);
	float* buffers = ok ? malloc(patches * 7 * sizeof(float)) : NULL;
	ok             = ok && buffers;
	if (ok) {
		float*  next      = buffers;
		float** fields[7] = { &p.vx, &p.vy, &p.gxx, &p.gyy, &p.gxy, &p.gx, &p.gy };
		for (int f = 0; f < 7; ++f, next += patches)
			*fields[f] = next;
		for (int i = coarsest; i >= finest; --i) {
			Level* l = &levels[i];
			p.ws     = 1 + (l->w - PATCH) / STRIDE;
			p.hs     = 1 + (l->h - PATCH) / STRIDE;
			sum_gradients(l, &p);
			search(l, &p);
			densify(&p, l);
			if (i > finest) {
				Level* below = &levels[i - 1];
				resize_linear(l->ux, l->w, l->h, below->ux, below->w, below->h, 2.0f);
				resize_linear(l->uy, l->w, l->h, below->uy, below->w, below->h, 2.0f);
			}
		}
		/* the finest level's flow, at the input's size */
		float* x = malloc((size_t)w * h * sizeof(float));
		float* y = malloc((size_t)w * h * sizeof(float));
		ok       = x && y;
		if (ok) {
			const Level* l     = &levels[finest];
			const float  scale = (float)(1 << finest);
			resize_linear(l->ux, l->w, l->h, x, w, h, scale);
			resize_linear(l->uy, l->w, l->h, y, w, h, scale);
			for (size_t t = 0; t < (size_t)w * h; ++t)
				out_flow[2 * t] = x[t], out_flow[2 * t + 1] = y[t];
		}
		free(x), free(y);
	}
	free(buffers);
	for (int i = finest; i <= coarsest; ++i)
		free_level(&levels[i]);
	return ok;
}

/* ---- the consistency check ---- */

/* The flow at (x, y), bilinear, with zero outside the picture. */
static void flow_at(const float* flow, int w, int h, float x, float y, float* out) {
	const int   x0 = (int)floorf(x), y0 = (int)floorf(y);
	const float tx = x - x0, ty = y - y0;
	out[0] = out[1] = 0.0f;
	for (int dy = 0; dy < 2; ++dy)
		for (int dx = 0; dx < 2; ++dx) {
			const int xx = x0 + dx, yy = y0 + dy;
			if (xx < 0 || yy < 0 || xx >= w || yy >= h)
				continue;
			const float weight = (dx ? tx : 1.0f - tx) * (dy ? ty : 1.0f - ty);
			out[0] += weight * flow[2 * ((size_t)yy * w + xx)];
			out[1] += weight * flow[2 * ((size_t)yy * w + xx) + 1];
		}
}

/* Blurs a w×h picture of floats with a Gaussian of sigma BLUR_SIGMA, mirrored at the edges. `tmp` holds w×h.
 */
static void blur(float* p, float* tmp, int w, int h) {
	float kernel[2 * BLUR_RADIUS + 1], sum = 0.0f;
	for (int i = -BLUR_RADIUS; i <= BLUR_RADIUS; ++i)
		sum += kernel[i + BLUR_RADIUS] = expf(-(float)(i * i) / (2.0f * BLUR_SIGMA * BLUR_SIGMA));
	for (int i = 0; i <= 2 * BLUR_RADIUS; ++i)
		kernel[i] /= sum;
	for (int y = 0; y < h; ++y)
		for (int x = 0; x < w; ++x) {
			float v = 0.0f;
			for (int i = -BLUR_RADIUS; i <= BLUR_RADIUS; ++i)
				v += kernel[i + BLUR_RADIUS] * p[y * w + mirror(x + i, w)];
			tmp[y * w + x] = v;
		}
	for (int y = 0; y < h; ++y)
		for (int x = 0; x < w; ++x) {
			float v = 0.0f;
			for (int i = -BLUR_RADIUS; i <= BLUR_RADIUS; ++i)
				v += kernel[i + BLUR_RADIUS] * tmp[mirror(y + i, h) * w + x];
			p[y * w + x] = v;
		}
}

bool optical_flow_check_consistency(float* forward, const float* backward, int w, int h) {
	if (!forward || !backward || w < 1 || h < 1)
		return false;
	float* weight = malloc((size_t)w * h * sizeof(float));
	float* tmp    = malloc((size_t)w * h * sizeof(float));
	if (!weight || !tmp) {
		free(weight), free(tmp);
		return false;
	}
	for (int y = 0; y < h; ++y)
		for (int x = 0; x < w; ++x) {
			const float* f = forward + 2 * ((size_t)y * w + x);
			float        back[2];
			flow_at(backward, w, h, x + f[0], y + f[1], back);
			/* following the flow there and back should end near the start: trusted up to half a texel plus 5%
			 * of the motion, and not at all 2 texels further */
			const float error  = hypotf(f[0] + back[0], f[1] + back[1]);
			const float length = hypotf(f[0], f[1]) + hypotf(back[0], back[1]);
			weight[y * w + x]  = fminf(fmaxf(1.0f - (error - 0.5f - 0.05f * length) / 2.0f, 0.0f), 1.0f);
		}
	blur(weight, tmp, w, h);
	for (size_t t = 0; t < (size_t)w * h; ++t)
		forward[2 * t] *= weight[t], forward[2 * t + 1] *= weight[t];
	free(weight), free(tmp);
	return true;
}
