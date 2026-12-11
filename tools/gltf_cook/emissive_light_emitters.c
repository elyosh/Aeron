#include "emissive_light_emitters.h"

#include "effect_library_texels.h"
#include "emissive_light_model.h"
#include "emissive_light_tree.h"
#include "envmap.h"
#include "tool_log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] emissive light: "

/* An emitter has at most this many points. Above it, they are spread
 * further apart. */
#define MAX_POINTS 262144u
/* A screen takes its colour at this many points. */
#define COLOUR_POINTS 32u
/* The texels of a material all have one signature when the diagonal of its
 * triangles' bounds is shorter than this, in metres. */
#define ONE_GROUP_SIZE 0.25f
/* Lamp groups are found on a grid over the texture, with at most this many
 * texels per side. */
#define MAX_GRID 256u
/* The game's default display_emissive_strength (dynamic_cockpit.c). The
 * shader multiplies screens by it. */
#define DISPLAY_STRENGTH 1.5f
/* An image is on in a texel's signature when it gives more than
 * SIGNATURE_ON times the texel's brightest image. A texel is lit when its
 * brightest image gives more than LIT times the material's brightest
 * texel. */
#define SIGNATURE_ON 0.25f
#define LIT 0.02f
/* Texels stay in one group when their colours are at most this far apart
 * in every image where both are on: the distance between their
 * (r, g) / (r + g + b). Red and yellow are about 0.45 apart, and two whites
 * of slightly different tints about 0.05. */
#define COLOUR_APART 0.1f
/* The share of a texel's brightest image that P adds to its usual light. */
#define POWER_FLOOR 0.1f

static float max3(const float v[3]) {
	const float m = v[0] > v[1] ? v[0] : v[1];
	return m > v[2] ? m : v[2];
}

/* ---- Lamp groups --------------------------------------------------------- */

typedef struct SignatureRef {
	const uint64_t* bits;
	uint32_t words;
	uint32_t texel;
} SignatureRef;

static int compare_signatures(const void* a, const void* b) {
	const SignatureRef* x = a;
	const SignatureRef* y = b;
	for (uint32_t w = 0; w < x->words; ++w)
		if (x->bits[w] != y->bits[w])
			return x->bits[w] < y->bits[w] ? -1 : 1;
	return x->texel < y->texel ? -1 : x->texel > y->texel;
}

typedef struct GroupRank {
	double light;
	uint32_t group;
} GroupRank;

static int compare_ranks(const void* a, const void* b) {
	const GroupRank* x = a;
	const GroupRank* y = b;
	if (x->light != y->light)
		return x->light > y->light ? -1 : 1;
	return x->group < y->group ? -1 : x->group > y->group;
}

/* The colour of texel `t` in image `i`: its (r, g) / (r + g + b). */
static void image_colour(const EmissiveLampInput* in, uint32_t t, uint32_t i, float out[2]) {
	const float* rgb = &in->light[3 * ((size_t)t * in->image_count + i)];
	const float sum = rgb[0] + rgb[1] + rgb[2];
	out[0] = sum > 0.0f ? rgb[0] / sum : 1.0f / 3.0f;
	out[1] = sum > 0.0f ? rgb[1] / sum : 1.0f / 3.0f;
}

/* How far apart the colours of two texels are: the largest distance between
 * them over the images where both are on, or 0 when no image has both on.
 * It stops as soon as the distance passes `stop`. Comparing image by image
 * keeps apart a light that turns from red to green and one that stays red,
 * though their colours summed over the images are close. */
static float texels_apart(const EmissiveLampInput* in, const SignatureRef* a, const SignatureRef* b,
						  float stop) {
	float apart = 0.0f;
	for (uint32_t i = 0; i < in->image_count && apart <= stop; ++i) {
		const uint64_t bit = 1ull << (i % 64);
		if (!(a->bits[i / 64] & b->bits[i / 64] & bit))
			continue;
		float ca[2], cb[2];
		image_colour(in, a->texel, i, ca);
		image_colour(in, b->texel, i, cb);
		const float x = ca[0] - cb[0], y = ca[1] - cb[1], d = sqrtf(x * x + y * y);
		apart = d > apart ? d : apart;
	}
	return apart;
}

static uint32_t bit_count(uint64_t v) {
	uint32_t n = 0;
	for (; v; v &= v - 1)
		++n;
	return n;
}

void emissive_lamp_groups_free(EmissiveLampGroups* groups) {
	free(groups->texel_group);
	free(groups->texel_power);
	free(groups->table);
	memset(groups, 0, sizeof *groups);
}

bool emissive_lamp_groups(const EmissiveLampInput* in, EmissiveLampGroups* out) {
	memset(out, 0, sizeof *out);
	const uint32_t texels = in->texel_count, images = in->image_count;
	const uint32_t words = (images + 63) / 64;
	float* lum = malloc((size_t)texels * images * sizeof *lum + 1);
	float* brightest = malloc((size_t)texels * sizeof *brightest + 1);
	uint64_t* signatures = calloc((size_t)texels * words + 1, sizeof *signatures);
	SignatureRef* refs = malloc((size_t)texels * sizeof *refs + 1);
	GroupRank* ranks = malloc((size_t)texels * sizeof *ranks + 1);
	uint32_t* group_ref = malloc((size_t)texels * sizeof *group_ref + 1);
	int32_t* remap = malloc((size_t)texels * sizeof *remap + 1);
	double* denominator = calloc(AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS, sizeof *denominator);
	double* numerator =
		calloc((size_t)images * AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS * 3 + 1, sizeof *numerator);
	out->texel_group = malloc((size_t)texels * sizeof *out->texel_group + 1);
	out->texel_power = calloc((size_t)texels + 1, sizeof *out->texel_power);
	bool ok = lum && brightest && signatures && refs && ranks && group_ref && remap && denominator &&
			  numerator && out->texel_group && out->texel_power;
	if (!ok)
		goto done;

	float material_brightest = 0.0f;
	for (uint32_t t = 0; t < texels; ++t) {
		brightest[t] = 0.0f;
		for (uint32_t i = 0; i < images; ++i) {
			const float v = emissive_luminance(&in->light[3 * ((size_t)t * images + i)]) * in->image_scale[i];
			lum[(size_t)t * images + i] = v;
			if (in->shows[i])
				brightest[t] = v > brightest[t] ? v : brightest[t];
		}
		material_brightest = brightest[t] > material_brightest ? brightest[t] : material_brightest;
	}
	uint32_t lit_count = 0;
	for (uint32_t t = 0; t < texels; ++t) {
		out->texel_group[t] = -1;
		if (!(material_brightest > 0.0f) || !(brightest[t] > LIT * material_brightest))
			continue;
		float usual = 0.0f;
		for (uint32_t i = 0; i < images; ++i) {
			const float v = lum[(size_t)t * images + i];
			usual += in->usual[i] * v;
			if (in->shows[i] && v > SIGNATURE_ON * brightest[t])
				signatures[(size_t)t * words + i / 64] |= 1ull << (i % 64);
		}
		out->texel_power[t] = usual + POWER_FLOOR * brightest[t];
		refs[lit_count++] = (SignatureRef) { &signatures[(size_t)t * words], words, t };
	}

	/* The texels with the same signature, or all of them in a small
	 * material, are split by colour into groups: the brightest texel left
	 * starts a group, with the texels left whose colours are near its
	 * colours (texels_apart). Then sum each group's light. */
	uint32_t group_count = 0;
	if (!in->one_group)
		qsort(refs, lit_count, sizeof *refs, compare_signatures);
	for (uint32_t run = 0; run < lit_count;) {
		uint32_t end = in->one_group ? lit_count : run + 1;
		while (end < lit_count && memcmp(refs[end].bits, refs[run].bits, words * sizeof *refs[run].bits) == 0)
			++end;
		for (;;) {
			uint32_t seed = UINT32_MAX;
			for (uint32_t k = run; k < end; ++k)
				if (out->texel_group[refs[k].texel] < 0 &&
					(seed == UINT32_MAX || brightest[refs[k].texel] > brightest[refs[seed].texel]))
					seed = k;
			if (seed == UINT32_MAX)
				break;
			for (uint32_t k = run; k < end; ++k)
				if (out->texel_group[refs[k].texel] < 0 &&
					texels_apart(in, &refs[k], &refs[seed], COLOUR_APART) <= COLOUR_APART)
					out->texel_group[refs[k].texel] = (int32_t)group_count;
			group_ref[group_count++] = seed;
		}
		run = end;
	}
	for (uint32_t g = 0; g < group_count; ++g)
		ranks[g] = (GroupRank) { 0.0, g };
	for (uint32_t s = 0; s < in->sample_count; ++s) {
		const int32_t g = out->texel_group[in->sample_texel[s]];
		if (g >= 0)
			ranks[g].light += (double)out->texel_power[in->sample_texel[s]] * in->sample_area[s];
	}
	qsort(ranks, group_count, sizeof *ranks, compare_ranks);
	const uint32_t kept = group_count < AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS
							  ? group_count
							  : AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS;
	for (uint32_t r = 0; r < group_count; ++r)
		remap[ranks[r].group] = (int32_t)r;
	/* A group beyond the kept ones joins the kept group whose signature
	 * differs in the fewest bits, then whose colours are nearest
	 * (texels_apart), then that has more light. */
	for (uint32_t r = kept; r < group_count; ++r) {
		const SignatureRef* ref = &refs[group_ref[ranks[r].group]];
		uint32_t best = 0, best_bits = UINT32_MAX;
		float best_apart = INFINITY;
		for (uint32_t k = 0; k < kept; ++k) {
			const SignatureRef* other = &refs[group_ref[ranks[k].group]];
			uint32_t differ = 0;
			for (uint32_t w = 0; w < words; ++w)
				differ += bit_count(ref->bits[w] ^ other->bits[w]);
			const float apart = texels_apart(in, ref, other, INFINITY);
			if (differ < best_bits || (differ == best_bits && apart < best_apart)) {
				best_bits = differ;
				best_apart = apart;
				best = k;
			}
		}
		remap[ranks[r].group] = (int32_t)best;
	}
	for (uint32_t t = 0; t < texels; ++t)
		if (out->texel_group[t] >= 0)
			out->texel_group[t] = remap[out->texel_group[t]];
	out->group_count = kept;
	out->test_found = group_count; /* TEST ONLY */

	/* The frame table: each group's light in each image, divided by its P. */
	for (uint32_t s = 0; s < in->sample_count; ++s) {
		const uint32_t t = in->sample_texel[s];
		const int32_t g = out->texel_group[t];
		if (g < 0)
			continue;
		const double area = in->sample_area[s];
		denominator[g] += (double)out->texel_power[t] * area;
		for (uint32_t i = 0; i < images; ++i)
			for (int c = 0; c < 3; ++c)
				numerator[3 * ((size_t)i * AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS + (size_t)g) + (size_t)c] +=
					(double)in->light[3 * ((size_t)t * images + i) + (size_t)c] * area;
	}
	out->table = malloc((size_t)images * (kept ? kept : 1) * 3 * sizeof *out->table);
	ok = out->table != NULL;
	for (uint32_t i = 0; ok && i < images; ++i)
		for (uint32_t g = 0; g < kept; ++g)
			for (int c = 0; c < 3; ++c) {
				const double n =
					numerator[3 * ((size_t)i * AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS + (size_t)g) +
							  (size_t)c];
				out->table[3 * ((size_t)i * kept + g) + (size_t)c] =
					denominator[g] > 0.0 ? (float)(n / denominator[g]) : 0.0f;
			}

	if (ok) { /* TEST ONLY: how far the run time's emission is from the texture */
		static const float w[3] = { 0.2126f, 0.7152f, 0.0722f };
		double error[2] = { 0.0, 0.0 }, total[2] = { 0.0, 0.0 };
		for (uint32_t s = 0; s < in->sample_count; ++s) {
			const uint32_t t = in->sample_texel[s];
			const int32_t g = out->texel_group[t];
			if (g < 0)
				continue;
			for (uint32_t i = 0; i < images; ++i) {
				if (!in->shows[i])
					continue;
				const double weight[2] = { (double)in->sample_area[s] * in->usual[i] * in->image_scale[i],
										   (double)in->sample_area[s] * in->image_scale[i] };
				for (int c = 0; c < 3; ++c) {
					const double real = in->light[3 * ((size_t)t * images + i) + (size_t)c];
					const double given =
						(double)out->texel_power[t] * out->table[3 * ((size_t)i * kept + (size_t)g) + (size_t)c];
					for (int k = 0; k < 2; ++k) {
						error[k] += weight[k] * w[c] * fabs(given - real);
						total[k] += weight[k] * w[c] * real;
					}
				}
			}
		}
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] emissive light: TEST: lamp material of %u texels, %u images: %u groups "
					  "found, %u kept; emission error %.1f%% over time, %.1f%% with each image the same",
					  texels, images, group_count, kept, total[0] > 0.0 ? 100.0 * error[0] / total[0] : 0.0,
					  total[1] > 0.0 ? 100.0 * error[1] / total[1] : 0.0);
	}

done:
	free(lum);
	free(brightest);
	free(signatures);
	free(refs);
	free(ranks);
	free(group_ref);
	free(remap);
	free(denominator);
	free(numerator);
	if (!ok)
		emissive_lamp_groups_free(out);
	return ok;
}

/* ---- The model's textures ------------------------------------------------ */

/* The material's own emission at `uv`, as the shader draws it. */
static bool static_light(ModelTexels* texels, const AeronGltfMaterial* m, const float uv[2], float rgb[3]) {
	float tex[4];
	if (!model_texels_sample(texels, m, AERON_GLTF_CHANNEL_EMISSIVE, uv, tex))
		return false;
	for (int c = 0; c < 3; ++c)
		rgb[c] = m->emissive_factor[c] * tex[c] * m->emissive_strength;
	return true;
}

/* The material's base colour at `uv`, its factor included. */
static bool base_colour(ModelTexels* texels, const AeronGltfMaterial* m, const float uv[2], float rgba[4]) {
	if (!model_texels_sample(texels, m, AERON_GLTF_CHANNEL_BASE_COLOR, uv, rgba))
		return false;
	for (int c = 0; c < 4; ++c)
		rgba[c] *= m->base_color_factor[c];
	return true;
}

/* ---- Points -------------------------------------------------------------- */

/* A point before it belongs to an emitter. */
typedef struct RawPoint {
	float pos[3], normal[3], uv[2];
	float light[3]; /* a static emitter's light at the point */
	float area;
	uint32_t triangle;
	uint8_t part, two_sided;
} RawPoint;

typedef struct RawPoints {
	RawPoint* items;
	uint32_t count, capacity;
} RawPoints;

static bool raw_push(RawPoints* points, const RawPoint* p) {
	if (points->count == points->capacity) {
		const uint32_t capacity = points->capacity ? 2 * points->capacity : 1024;
		RawPoint* grown = realloc(points->items, capacity * sizeof *grown);
		if (!grown)
			return false;
		points->items = grown;
		points->capacity = capacity;
	}
	points->items[points->count++] = *p;
	return true;
}

/* Spreads points over `triangles`, about four per texel of size `texel`
 * and at most MAX_POINTS, at random places by area. Each point stands for
 * an equal share of the triangles' area. Masked triangles get no points in
 * their holes. With `lit`, a point gets the material's own emission, and
 * only the points that give light are kept. Returns false when out of
 * memory. */
static bool spread_points(const EmissiveEmitterInput* in, ModelTexels* texels, const uint32_t* triangles,
						  uint32_t triangle_count, bool lit, uint64_t seed, RawPoints* out) {
	const AeronFlightModel* model = in->model;
	const uint8_t* parts = in->parts;
	const float texel = in->texel;
	const AeronGltfModel* render = &model->render;
	out->count = 0;
	double area = 0.0;
	for (uint32_t k = 0; k < triangle_count; ++k) {
		float normal[3];
		area += emissive_triangle_front(render, triangles[k], normal);
	}
	if (!(area > 0.0))
		return true;
	const double spacing = 0.5 * (double)texel;
	double wanted = area / (spacing * spacing);
	wanted = wanted > MAX_POINTS ? MAX_POINTS : wanted < 1.0 ? 1.0 : wanted;
	EmissiveRandom random = emissive_random_seed(seed, 1);
	double carry = 0.5;
	uint32_t made = 0;
	for (uint32_t k = 0; k < triangle_count; ++k) {
		const uint32_t t = triangles[k];
		float normal[3];
		const double share = wanted * emissive_triangle_front(render, t, normal) / area;
		const uint32_t n = (uint32_t)floor(carry + share);
		carry += share - n;
		const uint32_t material = emissive_triangle_material(render, t);
		const AeronGltfMaterial* m = &render->materials[material];
		const AeronGltfVertex* c0 = emissive_corner(render, t, 0);
		const AeronGltfVertex* c1 = emissive_corner(render, t, 1);
		const AeronGltfVertex* c2 = emissive_corner(render, t, 2);
		for (uint32_t i = 0; i < n; ++i) {
			const float r1 = sqrtf(emissive_random_float(&random)), r2 = emissive_random_float(&random);
			const float w0 = 1.0f - r1, w1 = r1 * (1.0f - r2), w2 = r1 * r2;
			RawPoint p = { .triangle = t, .part = parts[t], .two_sided = m->double_sided != 0 };
			for (int a = 0; a < 3; ++a) {
				p.pos[a] = w0 * c0->pos[a] + w1 * c1->pos[a] + w2 * c2->pos[a];
				p.normal[a] = normal[a];
			}
			for (int a = 0; a < 2; ++a)
				p.uv[a] = w0 * c0->uv[a] + w1 * c1->uv[a] + w2 * c2->uv[a];
			++made;
			if (m->alpha_mode == AERON_GLTF_ALPHA_MASK) {
				float colour[4];
				if (!base_colour(texels, m, p.uv, colour))
					return false;
				if (colour[3] < m->alpha_cutoff)
					continue;
			}
			if (lit && !static_light(texels, m, p.uv, p.light))
				return false;
			if (lit && !(max3(p.light) > 0.0f))
				continue;
			if (!raw_push(out, &p))
				return false;
		}
	}
	for (uint32_t k = 0; k < out->count; ++k)
		out->items[k].area = (float)(area / made);
	return true;
}

/* The samples along each side of a square of spread_even. */
#define EVEN_SAMPLES 4
/* The tasks of spread_even, by area. */
#define EVEN_TASKS 64u

/* Places the even points of triangle t into `out`: see spread_even. */
static bool even_triangle(const EmissiveEmitterInput* in, ModelTexels* texels, uint32_t t, bool lit,
						  uint64_t seed, RawPoints* out) {
	const AeronGltfModel* render = &in->model->render;
	const float side = 0.5f * in->texel, step = side / EVEN_SAMPLES;
	float normal[3];
	if (!(emissive_triangle_front(render, t, normal) > 0.0f))
		return true;
	const AeronGltfMaterial* m = &render->materials[emissive_triangle_material(render, t)];
	/* The triangle in its plane: corner c[0] at (0, 0), corner c[1] at
	 * (length, 0) along the longest edge, and corner c[2] at (cx, cy), with
	 * cy > 0. */
	const AeronGltfVertex* c[3];
	float longest = -1.0f;
	for (uint32_t e = 0; e < 3; ++e) {
		const float* p = emissive_corner(render, t, e)->pos;
		const float* q = emissive_corner(render, t, (e + 1) % 3)->pos;
		const float d2 =
			(q[0] - p[0]) * (q[0] - p[0]) + (q[1] - p[1]) * (q[1] - p[1]) + (q[2] - p[2]) * (q[2] - p[2]);
		if (d2 > longest) {
			longest = d2;
			for (uint32_t i = 0; i < 3; ++i)
				c[i] = emissive_corner(render, t, (e + i) % 3);
		}
	}
	const float length = sqrtf(longest);
	float x_axis[3], y_axis[3], oc[3];
	for (int a = 0; a < 3; ++a) {
		x_axis[a] = (c[1]->pos[a] - c[0]->pos[a]) / length;
		oc[a] = c[2]->pos[a] - c[0]->pos[a];
	}
	const float cx = oc[0] * x_axis[0] + oc[1] * x_axis[1] + oc[2] * x_axis[2];
	for (int a = 0; a < 3; ++a)
		y_axis[a] = oc[a] - cx * x_axis[a];
	const float cy = sqrtf(y_axis[0] * y_axis[0] + y_axis[1] * y_axis[1] + y_axis[2] * y_axis[2]);
	if (!(cy > 0.0f))
		return true;
	const float x_min = cx < 0.0f ? cx : 0.0f, x_max = cx > length ? cx : length;
	const uint32_t columns = (uint32_t)ceilf((x_max - x_min) / side);
	const uint32_t rows = (uint32_t)ceilf(cy / side);
	EmissiveRandom random = emissive_random_seed(seed, t);
	for (uint32_t row = 0; row < rows; ++row)
		for (uint32_t column = 0; column < columns; ++column) {
			double light[3] = { 0.0, 0.0, 0.0 }, centre[3] = { 0.0, 0.0, 0.0 }, centre_uv[2] = { 0.0, 0.0 };
			double weight = 0.0;
			uint32_t kept = 0;
			for (uint32_t j = 0; j < EVEN_SAMPLES; ++j)
				for (uint32_t i = 0; i < EVEN_SAMPLES; ++i) {
					const float x =
						x_min + ((float)(column * EVEN_SAMPLES + i) + emissive_random_float(&random)) * step;
					const float y = ((float)(row * EVEN_SAMPLES + j) + emissive_random_float(&random)) * step;
					const float w2 = y / cy, w1 = (x - w2 * cx) / length, w0 = 1.0f - w1 - w2;
					if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f)
						continue;
					float uv[2], rgb[3] = { 0.0f, 0.0f, 0.0f };
					for (int a = 0; a < 2; ++a)
						uv[a] = w0 * c[0]->uv[a] + w1 * c[1]->uv[a] + w2 * c[2]->uv[a];
					if (m->alpha_mode == AERON_GLTF_ALPHA_MASK) {
						float colour[4];
						if (!base_colour(texels, m, uv, colour))
							return false;
						if (colour[3] < m->alpha_cutoff)
							continue;
					}
					if (lit && !static_light(texels, m, uv, rgb))
						return false;
					const float brightness = lit ? max3(rgb) : 1.0f;
					if (!(brightness > 0.0f))
						continue;
					++kept;
					weight += brightness;
					for (int a = 0; a < 3; ++a) {
						light[a] += rgb[a];
						centre[a] += brightness * (w0 * c[0]->pos[a] + w1 * c[1]->pos[a] + w2 * c[2]->pos[a]);
					}
					for (int a = 0; a < 2; ++a)
						centre_uv[a] += brightness * uv[a];
				}
			if (!kept)
				continue;
			RawPoint p = { .triangle = t, .part = in->parts[t], .two_sided = m->double_sided != 0 };
			for (int a = 0; a < 3; ++a) {
				p.pos[a] = (float)(centre[a] / weight);
				p.normal[a] = normal[a];
				p.light[a] = (float)(light[a] / kept);
			}
			for (int a = 0; a < 2; ++a)
				p.uv[a] = (float)(centre_uv[a] / weight);
			p.area = (float)kept * step * step;
			if (!raw_push(out, &p))
				return false;
		}
	return true;
}

/* A share of the triangles of spread_even, and its points. */
typedef struct EvenTask {
	const EmissiveEmitterInput* in;
	ModelTexels* texels;
	const uint32_t* triangles;
	uint32_t first, end;
	bool lit;
	uint64_t seed;
	RawPoints points;
	bool ok;
} EvenTask;

static void even_task(void* context, int index) {
	EvenTask* task = &((EvenTask*)context)[index];
	task->ok = true;
	for (uint32_t k = task->first; task->ok && k < task->end; ++k)
		task->ok =
			even_triangle(task->in, task->texels, task->triangles[k], task->lit, task->seed, &task->points);
}

/* Spreads the points of an emitter evenly (EmissiveEmitterInput.even).
 * Each triangle is cut into squares of half a texel, along its longest
 * edge. Each square gets EVEN_SAMPLES x EVEN_SAMPLES samples, one at a
 * random place in each of its small squares. The samples inside the
 * triangle and outside masked holes make one point, which stands for their
 * area:
 * - with `lit`, only the samples with light count. The point has their mean
 *   light and sits at the centre of their light;
 * - without, the point sits at the centre of the samples, and its UV is
 *   their mean UV.
 * Each triangle has its own random numbers, so the points don't depend on
 * the number of threads. Returns false when out of memory. */
static bool spread_even(const EmissiveEmitterInput* in, ModelTexels* texels, const uint32_t* triangles,
						uint32_t triangle_count, bool lit, uint64_t seed, RawPoints* out) {
	const AeronGltfModel* render = &in->model->render;
	out->count = 0;
	/* The pages are decoded here, so that the threads only read them. */
	double area = 0.0;
	for (uint32_t k = 0; k < triangle_count; ++k) {
		const uint32_t t = triangles[k];
		const AeronGltfMaterial* m = &render->materials[emissive_triangle_material(render, t)];
		const float* uv = emissive_corner(render, t, 0)->uv;
		float normal[3], rgba[4];
		area += emissive_triangle_front(render, t, normal);
		if ((lit && !model_texels_sample(texels, m, AERON_GLTF_CHANNEL_EMISSIVE, uv, rgba)) ||
			(m->alpha_mode == AERON_GLTF_ALPHA_MASK &&
			 !model_texels_sample(texels, m, AERON_GLTF_CHANNEL_BASE_COLOR, uv, rgba)))
			return false;
	}
	/* The tasks take about equal areas. */
	EvenTask tasks[EVEN_TASKS];
	uint32_t task_count = 0, first = 0;
	double done = 0.0;
	for (uint32_t k = 0; k < triangle_count; ++k) {
		float normal[3];
		done += emissive_triangle_front(render, triangles[k], normal);
		if (k + 1 == triangle_count || done >= area * (task_count + 1) / EVEN_TASKS) {
			tasks[task_count++] = (EvenTask) { in, texels, triangles, first, k + 1, lit, seed, { 0 }, false };
			first = k + 1;
			if (task_count == EVEN_TASKS - 1)
				break;
		}
	}
	if (first < triangle_count)
		tasks[task_count++] =
			(EvenTask) { in, texels, triangles, first, triangle_count, lit, seed, { 0 }, false };
	envmap_parallel_for((int)task_count, in->jobs > 1 ? in->jobs : 1, even_task, tasks);
	bool ok = true;
	for (uint32_t i = 0; i < task_count; ++i) {
		const RawPoints* points = &tasks[i].points;
		ok = ok && tasks[i].ok;
		for (uint32_t k = 0; ok && k < points->count; ++k)
			ok = raw_push(out, &points->items[k]);
		free(points->items);
	}
	return ok;
}

/* ---- Building the emitters ----------------------------------------------- */

/* An emitter and its points, before the points are sorted into cells. */
typedef struct Pending {
	AeronFlightEmissiveEmitter block;
	float peak;
	float test_peak_rgb[3]; /* TEST ONLY: EmissiveEmitter.test_peak_rgb */
	/* The average light per unit of the points' value: RGB, which
	 * multiplies value[0] for the emitters with one channel. */
	float average[3];
	EmissivePoint* points;
	uint32_t point_count;
} Pending;

typedef struct Builder {
	const EmissiveEmitterInput* input;
	const AeronGltfModel* render;
	ModelTexels* texels;
	EffectTexels* library;
	Pending* pending;
	uint32_t pending_count, pending_capacity;
	/* Per material, its triangles: [material_first[m], material_first[m + 1])
	 * of material_triangles. */
	uint32_t* material_first;
	uint32_t* material_triangles;
	RawPoints raw;
	EmissiveEmitters* out;
} Builder;

static EmissivePoint* pending_add(Builder* b, const AeronFlightEmissiveEmitter* block, float peak,
								  uint32_t point_count) {
	if (b->pending_count == b->pending_capacity) {
		const uint32_t capacity = b->pending_capacity ? 2 * b->pending_capacity : 32;
		Pending* grown = realloc(b->pending, capacity * sizeof *grown);
		if (!grown)
			return NULL;
		b->pending = grown;
		b->pending_capacity = capacity;
	}
	EmissivePoint* points = malloc((point_count ? point_count : 1) * sizeof *points);
	if (!points)
		return NULL;
	b->pending[b->pending_count++] = (Pending) { *block, peak, { peak, peak, peak }, { 1.0f, 1.0f, 1.0f }, points, 0 };
	return points;
}

static EmissivePoint emitter_point(const RawPoint* raw, const float value[3], float weight) {
	EmissivePoint p = { .two_sided = raw->two_sided, .weight = weight };
	for (int a = 0; a < 3; ++a) {
		p.pos[a] = raw->pos[a];
		p.normal[a] = raw->normal[a];
		p.value[a] = value[a];
	}
	return p;
}

static float material_scale(const Builder* b, uint32_t m) {
	return b->input->material_scales ? b->input->material_scales[m] : 1.0f;
}

static bool has_static_emission(const AeronGltfMaterial* m) {
	return m->emissive_strength > 0.0f &&
		   (m->emissive_factor[0] > 0.0f || m->emissive_factor[1] > 0.0f || m->emissive_factor[2] > 0.0f);
}

/* A flipbook that gives light: an emissive flipbook, or a colour flipbook
 * drawn partly unlit. */
static bool light_flipbook(const AeronGltfFlipbook* book) {
	return book->layer == AERON_ANIM_LAYER_ILLUMINATION || book->unlit > 0.0f;
}

static bool animated(const AeronGltfModel* render, const AeronGltfMaterial* m) {
	for (uint32_t f = m->flipbook_first; f < m->flipbook_first + m->flipbook_count; ++f)
		if (light_flipbook(&render->flipbooks[f]))
			return true;
	return false;
}

static bool is_screen(const AeronGltfMaterial* m) {
	return m->screen_count && !(m->screen_flags & AERON_GLTF_SCREEN_HOLOGRAM);
}

/* The parts that the points use, in order, with AERON_FLIGHT_EMISSIVE_LIGHT_NO_PART
 * last. Returns their count. */
static uint32_t point_parts(const RawPoints* raw, const int32_t* keep, uint8_t parts[256]) {
	uint8_t used[256] = { 0 };
	for (uint32_t k = 0; k < raw->count; ++k)
		if (!keep || keep[k] >= 0)
			used[raw->items[k].part] = 1;
	uint32_t count = 0;
	for (uint32_t p = 0; p < 256; ++p)
		if (used[p])
			parts[count++] = (uint8_t)p;
	return count;
}

/* Builds the static emitters from the materials with a fixed emission: one
 * per tag-group mask and optional part. */
static void emission_total(uint32_t material, const float rgb[3], float peak); /* TEST ONLY */

static bool build_static(Builder* b) {
	const AeronGltfModel* render = b->render;

	typedef struct Key {
		uint32_t tags;
		uint8_t part;
	} Key;

	const uint32_t triangle_count = render->index_count / 3;
	Key* keys = NULL;
	uint32_t key_count = 0;
	uint32_t* key_of = malloc((size_t)(triangle_count ? triangle_count : 1) * sizeof *key_of);
	uint32_t* list = malloc((size_t)(triangle_count ? triangle_count : 1) * sizeof *list);
	bool ok = key_of && list;
	for (uint32_t t = 0; ok && t < triangle_count; ++t) {
		key_of[t] = UINT32_MAX;
		const uint32_t material = emissive_triangle_material(render, t);
		if (material == AERON_GLTF_NO_MATERIAL)
			continue;
		const AeronGltfMaterial* m = &render->materials[material];
		if (!has_static_emission(m) || animated(render, m) || !(material_scale(b, material) > 0.0f))
			continue;
		const Key key = { m->tag_groups, b->input->parts[t] };
		uint32_t k = 0;
		while (k < key_count && (keys[k].tags != key.tags || keys[k].part != key.part))
			++k;
		if (k == key_count) {
			Key* grown = realloc(keys, (key_count + 1) * sizeof *grown);
			if (!grown) {
				ok = false;
				break;
			}
			keys = grown;
			keys[key_count++] = key;
		}
		key_of[t] = k;
	}
	/* Sort the emitters by part, then by tag-group mask. */
	for (uint32_t i = 1; ok && i < key_count; ++i)
		for (uint32_t j = i; j > 0; --j) {
			const Key x = keys[j - 1], y = keys[j];
			if (x.part < y.part || (x.part == y.part && x.tags <= y.tags))
				break;
			keys[j - 1] = y;
			keys[j] = x;
			for (uint32_t t = 0; t < triangle_count; ++t)
				key_of[t] = key_of[t] == j ? j - 1 : key_of[t] == j - 1 ? j : key_of[t];
		}
	for (uint32_t k = 0; ok && k < key_count; ++k) {
		uint32_t n = 0;
		for (uint32_t t = 0; t < triangle_count; ++t)
			if (key_of[t] == k)
				list[n++] = t;
		ok = b->input->even ? spread_even(b->input, b->texels, list, n, true, 0x5747u + k, &b->raw)
							: spread_points(b->input, b->texels, list, n, true, 0x5747u + k, &b->raw);
		const AeronFlightEmissiveEmitter block = {
			.kind = AERON_FLIGHT_EMISSIVE_STATIC,
			.channels = 3,
			.part = keys[k].part,
			.material = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
			.tag_groups = keys[k].tags,
			.group = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
			.anim_material = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
		};
		EmissivePoint* points = ok && b->raw.count ? pending_add(b, &block, 1.0f, b->raw.count) : NULL;
		ok = ok && (points || !b->raw.count);
		for (uint32_t i = 0; ok && i < b->raw.count; ++i) {
			const RawPoint* raw = &b->raw.items[i];
			const uint32_t material = emissive_triangle_material(b->render, raw->triangle);
			float rgb[3];
			const float scale = raw->area * material_scale(b, material);
			for (int c = 0; c < 3; ++c)
				rgb[c] = raw->light[c] * scale;
			if (max3(rgb) > 0.0f)
				points[b->pending[b->pending_count - 1].point_count++] = emitter_point(raw, rgb, max3(rgb));
			if (max3(rgb) > 0.0f)
				emission_total(material, rgb, 1.0f); /* TEST ONLY */
		}
		if (ok && b->raw.count && !b->pending[b->pending_count - 1].point_count)
			free(b->pending[--b->pending_count].points);
		else if (ok && b->raw.count)
			++b->out->static_count;
	}
	free(keys);
	free(key_of);
	free(list);
	return ok;
}

/* An image of an animated material: its static emission, an emissive
 * frame or a colour frame. */
enum { IMAGE_STATIC, IMAGE_EMISSIVE, IMAGE_COLOUR };

typedef struct Image {
	int kind;
	const char* library;
	const char* key;
	float value; /* the emission strength, or the colour frame's unlit weight */
	EffectTexelsImage texels;
} Image;

/* The images of material `m`, with their row per flipbook frame. Returns
 * the image count (at least 1, the static emission), or 0 when out of
 * memory. */
static uint32_t material_images(Builder* b, const AeronGltfMaterial* m, Image* images, uint32_t capacity,
								uint32_t* frame_rows) {
	const AeronGltfModel* render = b->render;
	uint32_t count = 1;
	images[0] = (Image) { .kind = IMAGE_STATIC };
	for (uint32_t f = m->flipbook_first; f < m->flipbook_first + m->flipbook_count; ++f) {
		const AeronGltfFlipbook* book = &render->flipbooks[f];
		if (!light_flipbook(book))
			continue;
		const bool emissive = book->layer == AERON_ANIM_LAYER_ILLUMINATION;
		for (uint32_t i = book->frame_first; i < book->frame_first + book->frame_count; ++i) {
			const AeronGltfFlipbookFrame* frame = &render->flipbook_frames[i];
			/* A frame missing from its library shows the static material,
			 * as in the shader. */
			if (!book->library || !frame->key) {
				frame_rows[i] = 0;
				++b->out->missing_frames;
				continue;
			}
			const Image image = {
				.kind = emissive ? IMAGE_EMISSIVE : IMAGE_COLOUR,
				.library = book->library,
				.key = frame->key,
				.value = emissive ? book->emissive_strength * frame->strength : book->unlit,
			};
			uint32_t k = 1;
			while (k < count &&
				   (images[k].kind != image.kind || images[k].value != image.value ||
					strcmp(images[k].key, image.key) != 0 || strcmp(images[k].library, image.library) != 0))
				++k;
			if (k == count) {
				bool out_of_memory = false;
				Image found = image;
				const bool present = effect_texels_find(b->library, book->library, frame->key, &found.texels,
														&out_of_memory) &&
									 found.texels.pages[EFFECT_TEXELS_LAYER] &&
									 (!emissive || found.texels.pages[EFFECT_TEXELS_EMISSIVE]);
				if (out_of_memory)
					return 0;
				if (!present) {
					frame_rows[i] = 0;
					++b->out->missing_frames;
					continue;
				}
				if (count == capacity)
					return 0;
				images[count++] = found;
			}
			frame_rows[i] = k;
		}
	}
	return count;
}

/* Sets the share of time that each image shows. It comes from the frames
 * of the material's first flipbook that always plays, emissive before
 * colour as in the shader. Without such a flipbook, the static emission
 * shows all the time. */
static void usual_light(const AeronGltfModel* render, const AeronGltfMaterial* m, const uint32_t* frame_rows,
						uint32_t image_count, float* usual) {
	for (uint32_t k = 0; k < image_count; ++k)
		usual[k] = 0.0f;
	const AeronGltfFlipbook* always = NULL;
	for (int layer = AERON_ANIM_LAYER_ILLUMINATION; layer >= AERON_ANIM_LAYER_COLOUR && !always; --layer)
		for (uint32_t f = m->flipbook_first; f < m->flipbook_first + m->flipbook_count && !always; ++f) {
			const AeronGltfFlipbook* book = &render->flipbooks[f];
			if (book->layer == (uint32_t)layer && book->state == AERON_ANIM_STATE_ALWAYS)
				always = book;
		}
	if (!always || !light_flipbook(always) || !always->frame_count) {
		usual[0] = 1.0f;
		return;
	}
	double total = 0.0;
	for (uint32_t i = always->frame_first; i < always->frame_first + always->frame_count; ++i)
		total += render->flipbook_frames[i].seconds > 0.0f ? render->flipbook_frames[i].seconds : 0.0f;
	for (uint32_t i = always->frame_first; i < always->frame_first + always->frame_count; ++i) {
		const float seconds =
			render->flipbook_frames[i].seconds > 0.0f ? render->flipbook_frames[i].seconds : 0.0f;
		usual[frame_rows[i]] += total > 0.0 ? (float)(seconds / total) : 1.0f / (float)always->frame_count;
	}
}

/* True when the static emission of an animated material can show: when no
 * light flipbook always plays, or when a frame is missing from its
 * library. */
static bool static_shows(const AeronGltfModel* render, const AeronGltfMaterial* m, const uint32_t* frame_rows,
						 const float* usual) {
	if (usual[0] > 0.0f)
		return true;
	for (uint32_t f = m->flipbook_first; f < m->flipbook_first + m->flipbook_count; ++f) {
		const AeronGltfFlipbook* book = &render->flipbooks[f];
		for (uint32_t i = book->frame_first;
			 light_flipbook(book) && i < book->frame_first + book->frame_count; ++i)
			if (frame_rows[i] == 0)
				return true;
	}
	return false;
}

/* An image's light at `uv`: radiance, but without the image radiance for
 * colour frames. */
static bool image_light(Builder* b, const AeronGltfMaterial* m, const Image* image, const float uv[2],
						float rgb[3]) {
	float rgba[4];
	switch (image->kind) {
		case IMAGE_STATIC:
			return static_light(b->texels, m, uv, rgb);
		case IMAGE_EMISSIVE:
			effect_texels_sample(&image->texels, EFFECT_TEXELS_EMISSIVE, uv, rgba);
			for (int c = 0; c < 3; ++c)
				rgb[c] = rgba[c] * image->value;
			return true;
		default: {
			float base[4];
			if (!base_colour(b->texels, m, uv, base))
				return false;
			effect_texels_sample(&image->texels, EFFECT_TEXELS_LAYER, uv, rgba);
			for (int c = 0; c < 3; ++c)
				rgb[c] = (base[c] + (rgba[c] - base[c]) * rgba[3]) * image->value;
			return true;
		}
	}
}

/* The size of an image's rect at the decoded level, in texels. */
static void image_texels(Builder* b, const AeronGltfMaterial* m, const Image* image, uint32_t size[2]) {
	const DecodedPages* pages = NULL;
	const float* rect = NULL;
	float own_rect[4];
	if (image->kind == IMAGE_STATIC) {
		pages = b->texels->pages[AERON_GLTF_CHANNEL_EMISSIVE];
		own_rect[2] = m->uv_xform[AERON_GLTF_CHANNEL_EMISSIVE][2];
		own_rect[3] = m->uv_xform[AERON_GLTF_CHANNEL_EMISSIVE][3];
		rect = own_rect;
	} else {
		const int part = image->kind == IMAGE_EMISSIVE ? EFFECT_TEXELS_EMISSIVE : EFFECT_TEXELS_LAYER;
		pages = image->texels.pages[part];
		rect = image->texels.rect[part];
	}
	size[0] = size[1] = 1;
	if (!pages)
		return;
	uint32_t width, height;
	decoded_pages_size(pages, &width, &height);
	size[0] = (uint32_t)ceilf(fabsf(rect[2]) * (float)width);
	size[1] = (uint32_t)ceilf(fabsf(rect[3]) * (float)height);
}

/* TEST ONLY (AERON_INTERIOR_EMISSION_DUMP=path): the light that each
 * emitting material gives per unit area, for a Cycles scene of the same
 * light. Records of u32 material, u32 kind (0 static, 1 lamp groups, 2
 * screen), u32 width, height, then f32 RGB per cell in rows, in the
 * material's own UV space: cell (x, y) covers u from x / width to
 * (x + 1) / width, and v likewise, with the UVs wrapped as the emitters
 * wrap them. The light is P times the material's emissiveLightScale times
 * the emitter's peak, so each emitter is at its brightest. */
static FILE* emission_dump;
/* TEST ONLY (AERON_INTERIOR_GROUP_DUMP=path, with AERON_INTERIOR_EMISSION_DUMP):
 * per lamp material, u32 material, grid width, height, groups kept, groups
 * found before the cap, images; i32 group per cell (as in the emission
 * dump: the nearest group for the lit cells that points don't use, -1 when
 * unlit); f32 RGB per cell, its own light in its brightest image that shows;
 * f32 [image][cell][3], each cell's light in each image, times its scale;
 * f32 [image][group][3], the frame table times the image's scale; u8 per
 * image, 1 when it shows. */
static FILE* group_dump;
/* Per material, the sum of its points' values times their emitter's peak,
 * RGB: written as records of kind 4 (1 x 1), to check the images against. */
static double* emission_totals;

static void emission_total(uint32_t material, const float rgb[3], float peak) {
	if (emission_totals)
		for (int c = 0; c < 3; ++c)
			emission_totals[3 * (size_t)material + c] += (double)rgb[c] * peak;
}

static void emission_record(uint32_t material, uint32_t kind, uint32_t width, uint32_t height,
							const float* rgb) {
	const uint32_t head[4] = { material, kind, width, height };
	fwrite(head, 4, 4, emission_dump);
	fwrite(rgb, sizeof *rgb, (size_t)width * height * 3, emission_dump);
}

/* TEST ONLY: a lamp material's record. The grid's cells that points use
 * take their texel's P and group. The others take the P that the groups
 * would give them, and the group of the nearest cell that points use. */
static void dump_lamp_emission(Builder* b, uint32_t material, const Image* images, uint32_t image_count,
							   const uint32_t grid[2], const uint32_t* texel_index, uint32_t texel_count,
							   const float* light, const float* scale, const float* usual, const uint8_t* shows,
							   const EmissiveLampGroups* groups) {
	const AeronGltfMaterial* m = &b->render->materials[material];
	const size_t cells = (size_t)grid[0] * grid[1];
	float* rgb = calloc(cells * 3 + 1, sizeof *rgb);
	float* power = calloc(cells + 1, sizeof *power);
	int32_t* group = malloc((cells + 1) * sizeof *group);
	int32_t* nearest = malloc((cells + 1) * sizeof *nearest);
	uint32_t* queue = malloc((cells + 1) * sizeof *queue);
	float* peak = calloc(groups->group_count + 1, sizeof *peak);
	float* cell_light = malloc(((size_t)image_count * 3 + 1) * sizeof *cell_light);
	if (rgb && power && group && nearest && queue && peak && cell_light) {
		for (uint32_t g = 0; g < groups->group_count; ++g)
			for (uint32_t i = 0; i < image_count; ++i)
				for (int c = 0; c < 3; ++c) {
					const float v = groups->table[3 * ((size_t)i * groups->group_count + g) + (size_t)c] * scale[i];
					peak[g] = v > peak[g] ? v : peak[g];
				}
		float material_brightest = 0.0f;
		for (uint32_t t = 0; t < texel_count; ++t)
			for (uint32_t i = 0; i < image_count; ++i) {
				const float v = emissive_luminance(&light[3 * ((size_t)t * image_count + i)]) * scale[i];
				if (shows[i])
					material_brightest = v > material_brightest ? v : material_brightest;
			}
		uint32_t head = 0, tail = 0;
		for (size_t cell = 0; cell < cells; ++cell) {
			nearest[cell] = -2;
			if (texel_index[cell] != UINT32_MAX) {
				const uint32_t t = texel_index[cell];
				group[cell] = groups->texel_group[t];
				power[cell] = groups->texel_power[t];
				if (group[cell] >= 0) {
					nearest[cell] = group[cell];
					queue[tail++] = (uint32_t)cell;
				}
				continue;
			}
			const float uv[2] = { ((float)(cell % grid[0]) + 0.5f) / (float)grid[0],
								  ((float)(cell / grid[0]) + 0.5f) / (float)grid[1] };
			float brightest = 0.0f, usual_light = 0.0f;
			for (uint32_t i = 0; i < image_count; ++i) {
				float v = 0.0f;
				if (image_light(b, m, &images[i], uv, &cell_light[3 * i]))
					v = emissive_luminance(&cell_light[3 * i]) * scale[i];
				usual_light += usual[i] * v;
				if (shows[i])
					brightest = v > brightest ? v : brightest;
			}
			const bool lit = material_brightest > 0.0f && brightest > LIT * material_brightest;
			group[cell] = lit ? -2 : -1;
			power[cell] = lit ? usual_light + POWER_FLOOR * brightest : 0.0f;
		}
		while (head < tail) {
			const uint32_t cell = queue[head++], x = cell % grid[0], y = cell / grid[0];
			const uint32_t next[4] = { x > 0 ? cell - 1 : UINT32_MAX, x + 1 < grid[0] ? cell + 1 : UINT32_MAX,
									   y > 0 ? cell - grid[0] : UINT32_MAX,
									   y + 1 < grid[1] ? cell + grid[0] : UINT32_MAX };
			for (int k = 0; k < 4; ++k)
				if (next[k] != UINT32_MAX && nearest[next[k]] == -2) {
					nearest[next[k]] = nearest[cell];
					queue[tail++] = next[k];
				}
		}
		const float material_light_scale = material_scale(b, material);
		for (size_t cell = 0; cell < cells; ++cell) {
			const int32_t g = group[cell] == -2 ? nearest[cell] : group[cell];
			const float v = g >= 0 ? power[cell] * material_light_scale * peak[g] : 0.0f;
			rgb[3 * cell] = rgb[3 * cell + 1] = rgb[3 * cell + 2] = v;
		}
		emission_record(material, 1, grid[0], grid[1], rgb);
		if (group_dump) { /* TEST ONLY */
			const uint32_t head[6] = { material,           grid[0],    grid[1], groups->group_count,
									   groups->test_found, image_count };
			fwrite(head, 4, 6, group_dump);
			for (size_t cell = 0; cell < cells; ++cell) {
				const int32_t g = group[cell] == -2 ? nearest[cell] : group[cell];
				fwrite(&g, 4, 1, group_dump);
			}
			for (size_t cell = 0; cell < cells; ++cell) {
				const float uv[2] = { ((float)(cell % grid[0]) + 0.5f) / (float)grid[0],
									  ((float)(cell / grid[0]) + 0.5f) / (float)grid[1] };
				float own[3] = { 0.0f, 0.0f, 0.0f }, best = -1.0f;
				for (uint32_t i = 0; i < image_count; ++i) {
					float c[3] = { 0.0f, 0.0f, 0.0f };
					if (texel_index[cell] != UINT32_MAX)
						memcpy(c, &light[3 * ((size_t)texel_index[cell] * image_count + i)], sizeof c);
					else if (!image_light(b, m, &images[i], uv, c))
						continue;
					for (int k = 0; k < 3; ++k)
						c[k] *= scale[i];
					const float v = emissive_luminance(c);
					if (shows[i] && v > best) {
						best = v;
						memcpy(own, c, sizeof own);
					}
				}
				fwrite(own, 4, 3, group_dump);
			}
			for (uint32_t i = 0; i < image_count; ++i)
				for (size_t cell = 0; cell < cells; ++cell) {
					const float uv[2] = { ((float)(cell % grid[0]) + 0.5f) / (float)grid[0],
										  ((float)(cell / grid[0]) + 0.5f) / (float)grid[1] };
					float c[3] = { 0.0f, 0.0f, 0.0f };
					if (texel_index[cell] != UINT32_MAX)
						memcpy(c, &light[3 * ((size_t)texel_index[cell] * image_count + i)], sizeof c);
					else
						image_light(b, m, &images[i], uv, c);
					for (int k = 0; k < 3; ++k)
						c[k] *= scale[i];
					fwrite(c, 4, 3, group_dump);
				}
			for (uint32_t i = 0; i < image_count; ++i)
				for (uint32_t g = 0; g < groups->group_count; ++g)
					for (int k = 0; k < 3; ++k) {
						const float v =
							groups->table[3 * ((size_t)i * groups->group_count + g) + (size_t)k] * scale[i];
						fwrite(&v, 4, 1, group_dump);
					}
			for (uint32_t i = 0; i < image_count; ++i) {
				const uint8_t s = shows[i] ? 1u : 0u;
				fwrite(&s, 1, 1, group_dump);
			}
		}
	}
	free(rgb);
	free(power);
	free(group);
	free(nearest);
	free(queue);
	free(peak);
	free(cell_light);
}

/* Builds the lamp groups of the animated material `material`. */
static bool build_animated(Builder* b, uint32_t material, Image* images, uint32_t image_capacity) {
	const AeronGltfModel* render = b->render;
	const AeronGltfMaterial* m = &render->materials[material];
	EmissiveEmitters* out = b->out;
	uint32_t* frame_rows = out->frame_rows;
	const uint32_t image_count = material_images(b, m, images, image_capacity, frame_rows);
	if (!image_count)
		return false;
	const uint32_t* triangles = &b->material_triangles[b->material_first[material]];
	const uint32_t triangle_count = b->material_first[material + 1] - b->material_first[material];
	if (!(b->input->even ? spread_even(b->input, b->texels, triangles, triangle_count, false,
									   0xA417u + material, &b->raw)
						 : spread_points(b->input, b->texels, triangles, triangle_count, false,
										 0xA417u + material, &b->raw)))
		return false;
	RawPoints* raw = &b->raw;

	/* The texture grid: as fine as the finest image, up to MAX_GRID. */
	uint32_t grid[2] = { 1, 1 };
	for (uint32_t i = 0; i < image_count; ++i) {
		uint32_t size[2];
		image_texels(b, m, &images[i], size);
		for (int a = 0; a < 2; ++a)
			grid[a] = size[a] > grid[a] ? size[a] : grid[a];
	}
	for (int a = 0; a < 2; ++a)
		grid[a] = grid[a] > MAX_GRID ? MAX_GRID : grid[a];

	/* The texels that the points use. */
	uint32_t* texel_index = malloc((size_t)grid[0] * grid[1] * sizeof *texel_index);
	uint32_t* sample_texel = malloc((raw->count + 1) * sizeof *sample_texel);
	float* sample_area = malloc((raw->count + 1) * sizeof *sample_area);
	uint32_t* texel_cell = malloc((raw->count + 1) * sizeof *texel_cell);
	float* light = NULL;
	float* scale = malloc(image_count * sizeof *scale);
	float* usual = malloc(image_count * sizeof *usual);
	uint8_t* shows = malloc(image_count);
	int32_t* point_group = malloc((raw->count + 1) * sizeof *point_group);
	EmissiveLampGroups groups = { 0 };
	bool ok =
		texel_index && sample_texel && sample_area && texel_cell && scale && usual && shows && point_group;
	uint32_t texel_count = 0;
	if (ok) {
		memset(texel_index, 0xFF, (size_t)grid[0] * grid[1] * sizeof *texel_index);
		for (uint32_t k = 0; k < raw->count; ++k) {
			const float* uv = raw->items[k].uv;
			uint32_t x = (uint32_t)((uv[0] - floorf(uv[0])) * (float)grid[0]);
			uint32_t y = (uint32_t)((uv[1] - floorf(uv[1])) * (float)grid[1]);
			x = x >= grid[0] ? grid[0] - 1 : x;
			y = y >= grid[1] ? grid[1] - 1 : y;
			const uint32_t cell = y * grid[0] + x;
			if (texel_index[cell] == UINT32_MAX) {
				texel_index[cell] = texel_count;
				texel_cell[texel_count++] = cell;
			}
			sample_texel[k] = texel_index[cell];
			sample_area[k] = raw->items[k].area;
		}
		light = malloc(((size_t)texel_count * image_count + 1) * 3 * sizeof *light);
		ok = light != NULL;
	}
	for (uint32_t t = 0; ok && t < texel_count; ++t) {
		const float uv[2] = { ((float)(texel_cell[t] % grid[0]) + 0.5f) / (float)grid[0],
							  ((float)(texel_cell[t] / grid[0]) + 0.5f) / (float)grid[1] };
		for (uint32_t i = 0; ok && i < image_count; ++i)
			ok = image_light(b, m, &images[i], uv, &light[3 * ((size_t)t * image_count + i)]);
	}
	if (ok) {
		for (uint32_t i = 0; i < image_count; ++i)
			scale[i] = images[i].kind == IMAGE_COLOUR ? EMISSIVE_IMAGE_RADIANCE : 1.0f;
		usual_light(render, m, frame_rows, image_count, usual);
		memset(shows, 1, image_count);
		shows[0] = static_shows(render, m, frame_rows, usual);
		float lo[3] = { INFINITY, INFINITY, INFINITY }, hi[3] = { -INFINITY, -INFINITY, -INFINITY };
		for (uint32_t k = 0; k < triangle_count; ++k)
			for (uint32_t c = 0; c < 3; ++c)
				for (int a = 0; a < 3; ++a) {
					const float v = emissive_corner(render, triangles[k], c)->pos[a];
					lo[a] = v < lo[a] ? v : lo[a];
					hi[a] = v > hi[a] ? v : hi[a];
				}
		const float diagonal = sqrtf((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) +
									 (hi[2] - lo[2]) * (hi[2] - lo[2]));
		const EmissiveLampInput input = {
			.texel_count = texel_count,
			.image_count = image_count,
			.light = light,
			.image_scale = scale,
			.usual = usual,
			.shows = shows,
			.sample_count = raw->count,
			.sample_texel = sample_texel,
			.sample_area = sample_area,
			.one_group = diagonal < ONE_GROUP_SIZE,
		};
		ok = emissive_lamp_groups(&input, &groups);
		if (ok && groups.group_count && emission_dump) /* TEST ONLY */
			dump_lamp_emission(b, material, images, image_count, grid, texel_index, texel_count, light, scale,
							   usual, shows, &groups);
	}
	if (ok && groups.group_count) {
		/* The frame table, its first row the static emission. */
		const uint32_t row_words = 1 + 3 * groups.group_count;
		uint32_t* table = realloc(
			out->table, ((size_t)out->table_word_count + (size_t)image_count * row_words) * sizeof *table);
		AeronFlightEmissiveAnimMaterial* anims =
			realloc(out->anim_materials, (out->anim_material_count + 1) * sizeof *anims);
		if (table)
			out->table = table;
		if (anims)
			out->anim_materials = anims;
		ok = table && anims;
		const uint32_t anim = out->anim_material_count;
		for (uint32_t i = 0; ok && i < image_count; ++i) {
			uint32_t* row = &out->table[out->table_word_count + i * row_words];
			row[0] = images[i].kind == IMAGE_COLOUR ? AERON_FLIGHT_EMISSIVE_LIGHT_ROW_COLOUR_FRAME : 0u;
			for (uint32_t v = 0; v < 3 * groups.group_count; ++v)
				memcpy(&row[1 + v], &groups.table[(size_t)i * groups.group_count * 3 + v], sizeof row[1 + v]);
		}
		if (ok) {
			out->anim_materials[anim] = (AeronFlightEmissiveAnimMaterial) { material, out->table_row_count,
																			image_count, groups.group_count };
			out->anim_material_count++;
			out->table_row_count += image_count;
			out->table_word_count += image_count * row_words;
		}

		/* An emitter per group and optional part. */
		for (uint32_t k = 0; k < raw->count; ++k)
			point_group[k] = groups.texel_group[sample_texel[k]];
		uint8_t parts[256];
		const uint32_t part_count = point_parts(raw, point_group, parts);
		const float material_light_scale = material_scale(b, material);
		for (uint32_t g = 0; ok && g < groups.group_count; ++g) {
			float peak = 0.0f;
			for (uint32_t i = 0; i < image_count; ++i)
				for (int c = 0; c < 3; ++c) {
					const float v =
						groups.table[3 * ((size_t)i * groups.group_count + g) + (size_t)c] * scale[i];
					peak = v > peak ? v : peak;
				}
			for (uint32_t p = 0; ok && p < part_count; ++p) {
				uint32_t n = 0;
				for (uint32_t k = 0; k < raw->count; ++k)
					n += point_group[k] == (int32_t)g && raw->items[k].part == parts[p];
				if (!n)
					continue;
				const AeronFlightEmissiveEmitter block = {
					.kind = AERON_FLIGHT_EMISSIVE_LAMP_GROUP,
					.channels = 1,
					.part = parts[p],
					.material = material,
					.tag_groups = m->tag_groups,
					.group = g,
					.anim_material = anim,
				};
				EmissivePoint* points = pending_add(b, &block, peak, n);
				ok = points != NULL;
				/* TEST ONLY: the group's brightest frame by luminance, in RGB. */
				for (uint32_t i = 0, best = 0; ok && i < image_count; ++i) {
					const float* t = &groups.table[3 * ((size_t)i * groups.group_count + g)];
					const float* bt = &groups.table[3 * ((size_t)best * groups.group_count + g)];
					if (i == 0 || (0.2126f * t[0] + 0.7152f * t[1] + 0.0722f * t[2]) * scale[i] >
									  (0.2126f * bt[0] + 0.7152f * bt[1] + 0.0722f * bt[2]) * scale[best])
						best = i;
					for (int c = 0; c < 3; ++c)
						b->pending[b->pending_count - 1].test_peak_rgb[c] =
							groups.table[3 * ((size_t)best * groups.group_count + g) + (size_t)c] * scale[best];
				}
				for (int c = 0; ok && c < 3; ++c) {
					float* average = &b->pending[b->pending_count - 1].average[c];
					*average = 0.0f;
					for (uint32_t i = 0; i < image_count; ++i)
						*average += usual[i] * scale[i] *
									groups.table[3 * ((size_t)i * groups.group_count + g) + (size_t)c];
				}
				for (uint32_t k = 0; ok && k < raw->count; ++k) {
					if (point_group[k] != (int32_t)g || raw->items[k].part != parts[p])
						continue;
					const float value =
						groups.texel_power[sample_texel[k]] * raw->items[k].area * material_light_scale;
					const float v[3] = { value, 0.0f, 0.0f };
					points[b->pending[b->pending_count - 1].point_count++] =
						emitter_point(&raw->items[k], v, value);
					const float grey[3] = { value, value, value };
					emission_total(material, grey, peak); /* TEST ONLY */
				}
				out->lamp_group_count += ok;
			}
		}
	}
	if (ok && !groups.group_count)
		for (uint32_t f = m->flipbook_first; f < m->flipbook_first + m->flipbook_count; ++f) {
			const AeronGltfFlipbook* book = &render->flipbooks[f];
			for (uint32_t i = book->frame_first; i < book->frame_first + book->frame_count; ++i)
				frame_rows[i] = AERON_FLIGHT_EMISSIVE_LIGHT_NONE;
		}
	emissive_lamp_groups_free(&groups);
	free(texel_index);
	free(sample_texel);
	free(sample_area);
	free(texel_cell);
	free(light);
	free(scale);
	free(usual);
	free(shows);
	free(point_group);
	return ok;
}

/* The brightest light that a screen material's rects can show, before the
 * image radiance and the display strength. */
static float screen_peak(const AeronGltfModel* render, const AeronGltfMaterial* m) {
	float peak = 0.0f;
	for (uint32_t r = m->screen_first; r < m->screen_first + m->screen_count && r < render->screen_rect_count;
		 ++r) {
		const AeronGltfScreenRect* rect = &render->screen_rects[r];
		const float values[5] = { rect->gain, max3(rect->bg), max3(rect->highlight), max3(rect->lock),
								  max3(rect->bar) * rect->gain };
		for (int k = 0; k < 5; ++k)
			peak = values[k] > peak ? values[k] : peak;
	}
	return peak > 0.0f ? peak : 1.0f;
}

/* Builds the emitters of a screen material, one per optional part, with
 * their colour points. */
static bool build_screen(Builder* b, uint32_t material) {
	const AeronGltfModel* render = b->render;
	const AeronGltfMaterial* m = &render->materials[material];
	EmissiveEmitters* out = b->out;
	const uint32_t* triangles = &b->material_triangles[b->material_first[material]];
	const uint32_t triangle_count = b->material_first[material + 1] - b->material_first[material];
	if (!(b->input->even ? spread_even(b->input, b->texels, triangles, triangle_count, false,
									   0x5C4Eu + material, &b->raw)
						 : spread_points(b->input, b->texels, triangles, triangle_count, false,
										 0x5C4Eu + material, &b->raw)))
		return false;
	const RawPoints* raw = &b->raw;
	uint8_t parts[256];
	const uint32_t part_count = point_parts(raw, NULL, parts);
	const float scale = material_scale(b, material);
	const float peak = EMISSIVE_IMAGE_RADIANCE * DISPLAY_STRENGTH * screen_peak(render, m);
	for (uint32_t p = 0; p < part_count; ++p) {
		uint32_t n = 0;
		for (uint32_t k = 0; k < raw->count; ++k)
			n += raw->items[k].part == parts[p];
		AeronFlightEmissivePoint* colour =
			realloc(out->colour_points, (out->colour_point_count + COLOUR_POINTS) * sizeof *colour);
		if (!colour)
			return false;
		out->colour_points = colour;
		const AeronFlightEmissiveEmitter block = {
			.kind = AERON_FLIGHT_EMISSIVE_SCREEN,
			.channels = 1,
			.part = parts[p],
			.material = material,
			.tag_groups = 0,
			.point_first = out->colour_point_count,
			.point_count = COLOUR_POINTS,
			.point_power = (float)COLOUR_POINTS,
			.group = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
			.anim_material = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
		};
		EmissivePoint* points = pending_add(b, &block, peak, n);
		if (!points)
			return false;
		for (int c = 0; c < 3; ++c)
			b->pending[b->pending_count - 1].average[c] = EMISSIVE_IMAGE_RADIANCE * DISPLAY_STRENGTH;
		/* The colour points: evenly spread over the screen's area, as its
		 * points are. */
		uint32_t picked = 0, seen = 0;
		/* TEST ONLY (AERON_INTERIOR_COLOUR_POINT_DUMP=path): appends per
		 * screen u32 material, then per colour point f32 uv[2], pos[3]. */
		const char* test_colour_path = getenv("AERON_INTERIOR_COLOUR_POINT_DUMP");
		FILE* test_colour = test_colour_path ? fopen(test_colour_path, "ab") : NULL;
		if (test_colour)
			fwrite(&material, 4, 1, test_colour);
		for (uint32_t k = 0; k < raw->count; ++k) {
			const RawPoint* r = &raw->items[k];
			if (r->part != parts[p])
				continue;
			const float v[3] = { r->area * scale, 0.0f, 0.0f };
			points[b->pending[b->pending_count - 1].point_count++] = emitter_point(r, v, v[0]);
			const float grey[3] = { v[0], v[0], v[0] };
			emission_total(material, grey, peak); /* TEST ONLY */
			while (picked < COLOUR_POINTS &&
				   (picked + 0.5f) * (float)n / (float)COLOUR_POINTS < (float)(seen + 1)) {
				out->colour_points[out->colour_point_count + picked] =
					(AeronFlightEmissivePoint) { r->uv[0], r->uv[1], 1.0f, 0u };
				if (test_colour) {
					fwrite(r->uv, 4, 2, test_colour);
					fwrite(r->pos, 4, 3, test_colour);
				}
				++picked;
			}
			++seen;
		}
		if (test_colour)
			fclose(test_colour);
		out->colour_point_count += COLOUR_POINTS;
		++out->screen_count;
	}
	return true;
}

/* ---- Cells --------------------------------------------------------------- */

typedef struct CellKey {
	int32_t x, y, z;
	uint32_t index;
} CellKey;

static int compare_cell_keys(const void* a, const void* b) {
	const CellKey* p = a;
	const CellKey* q = b;
	if (p->x != q->x)
		return p->x < q->x ? -1 : 1;
	if (p->y != q->y)
		return p->y < q->y ? -1 : 1;
	if (p->z != q->z)
		return p->z < q->z ? -1 : 1;
	return p->index < q->index ? -1 : p->index > q->index;
}

static bool same_cell(const CellKey* a, const CellKey* b) {
	return a->x == b->x && a->y == b->y && a->z == b->z;
}

/* Moves the emitters' points into out->points, sorted into cells. */
static bool make_cells(Builder* b) {
	EmissiveEmitters* out = b->out;
	uint32_t total = 0, largest = 0;
	for (uint32_t e = 0; e < b->pending_count; ++e) {
		total += b->pending[e].point_count;
		largest = b->pending[e].point_count > largest ? b->pending[e].point_count : largest;
	}
	out->count = b->pending_count;
	out->emitters = calloc(out->count + 1, sizeof *out->emitters);
	out->block = calloc(out->count + 1, sizeof *out->block);
	out->points = malloc(((size_t)total + 1) * sizeof *out->points);
	CellKey* keys = malloc(((size_t)largest + 1) * sizeof *keys);
	if (!out->emitters || !out->block || !out->points || !keys) {
		free(keys);
		return false;
	}
	for (int a = 0; a < 3; ++a) {
		out->min[a] = INFINITY;
		out->max[a] = -INFINITY;
	}
	uint32_t cell_capacity = 0;
	for (uint32_t e = 0; e < b->pending_count; ++e) {
		const Pending* pending = &b->pending[e];
		EmissiveEmitter* emitter = &out->emitters[e];
		out->block[e] = pending->block;
		emitter->peak = pending->peak;
		memcpy(emitter->test_peak_rgb, pending->test_peak_rgb, sizeof emitter->test_peak_rgb); /* TEST ONLY */
		emitter->cell_first = out->cell_count;
		for (uint32_t k = 0; k < pending->point_count; ++k) {
			const float* p = pending->points[k].pos;
			keys[k] = (CellKey) { (int32_t)floorf(p[0] / EMISSIVE_CELL_SIZE),
								  (int32_t)floorf(p[1] / EMISSIVE_CELL_SIZE),
								  (int32_t)floorf(p[2] / EMISSIVE_CELL_SIZE), k };
		}
		qsort(keys, pending->point_count, sizeof *keys, compare_cell_keys);
		for (uint32_t k = 0; k < pending->point_count; ++k) {
			EmissivePoint* point = &out->points[out->point_count + k];
			*point = pending->points[keys[k].index];
			if (k == 0 || !same_cell(&keys[k], &keys[k - 1])) {
				if (out->cell_count == cell_capacity) {
					cell_capacity = cell_capacity ? 2 * cell_capacity : 256;
					EmissiveCell* grown = realloc(out->cells, cell_capacity * sizeof *grown);
					if (!grown) {
						free(keys);
						return false;
					}
					out->cells = grown;
				}
				EmissiveCell* cell = &out->cells[out->cell_count++];
				*cell = (EmissiveCell) { .point_first = out->point_count + k };
				for (int a = 0; a < 3; ++a) {
					cell->min[a] = INFINITY;
					cell->max[a] = -INFINITY;
				}
			}
			EmissiveCell* cell = &out->cells[out->cell_count - 1];
			cell->point_count++;
			cell->weight += point->weight;
			emitter->weight += point->weight;
			for (int a = 0; a < 3; ++a) {
				cell->min[a] = point->pos[a] < cell->min[a] ? point->pos[a] : cell->min[a];
				cell->max[a] = point->pos[a] > cell->max[a] ? point->pos[a] : cell->max[a];
				out->min[a] = point->pos[a] < out->min[a] ? point->pos[a] : out->min[a];
				out->max[a] = point->pos[a] > out->max[a] ? point->pos[a] : out->max[a];
			}
		}
		out->point_count += pending->point_count;
		emitter->cell_count = out->cell_count - emitter->cell_first;
	}
	free(keys);
	return true;
}

/* Keeps the AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS emitters that give the
 * most light, in their order. */
static void drop_weakest(Builder* b) {
	const uint32_t max = AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS;
	if (b->pending_count <= max)
		return;
	double* light = malloc(b->pending_count * sizeof *light);
	if (!light)
		return;
	for (uint32_t e = 0; e < b->pending_count; ++e) {
		double sum = 0.0;
		for (uint32_t k = 0; k < b->pending[e].point_count; ++k)
			sum += b->pending[e].points[k].weight;
		light[e] = sum * b->pending[e].peak;
	}
	const uint32_t dropped = b->pending_count - max;
	for (uint32_t d = 0; d < dropped; ++d) {
		uint32_t weakest = 0;
		for (uint32_t e = 1; e < b->pending_count; ++e)
			if (light[e] < light[weakest])
				weakest = e;
		free(b->pending[weakest].points);
		memmove(&b->pending[weakest], &b->pending[weakest + 1],
				(b->pending_count - weakest - 1) * sizeof *b->pending);
		memmove(&light[weakest], &light[weakest + 1], (b->pending_count - weakest - 1) * sizeof *light);
		--b->pending_count;
	}
	free(light);
	ToolLog_Write(TOOL_LOG_WARNING,
				  LOG_PREFIX "a model can have at most %u emitters, so the %u that give the least light "
							 "are left out",
				  max, dropped);
}

/* Merges all the emitters into one static emitter, at their average light
 * (EmissiveEmitterInput.average). Returns false when out of memory. */
static bool merge_average(Builder* b) {
	if (!b->pending_count)
		return true;
	size_t total = 0;
	for (uint32_t e = 0; e < b->pending_count; ++e)
		total += b->pending[e].point_count;
	EmissivePoint* points = malloc((total ? total : 1) * sizeof *points);
	if (!points)
		return false;
	uint32_t count = 0;
	for (uint32_t e = 0; e < b->pending_count; ++e) {
		const Pending* pending = &b->pending[e];
		const bool rgb = pending->block.channels == 3;
		for (uint32_t k = 0; k < pending->point_count; ++k) {
			EmissivePoint p = pending->points[k];
			for (int c = 0; c < 3; ++c)
				p.value[c] =
					(rgb ? pending->points[k].value[c] : pending->points[k].value[0]) * pending->average[c];
			p.weight = max3(p.value);
			if (p.weight > 0.0f)
				points[count++] = p;
		}
		free(pending->points);
	}
	const AeronFlightEmissiveEmitter block = {
		.kind = AERON_FLIGHT_EMISSIVE_STATIC,
		.channels = 3,
		.part = AERON_FLIGHT_EMISSIVE_LIGHT_NO_PART,
		.material = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
		.group = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
		.anim_material = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
	};
	b->pending[0] = (Pending) { block, 1.0f, { 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, points, count };
	b->pending_count = 1;
	return true;
}

/* TEST ONLY: the records of the static and screen materials. A static
 * material's grid is its emissive texture's rect; a screen gives 1. */
static void dump_other_emission(Builder* b) {
	const AeronGltfModel* render = b->render;
	for (uint32_t material = 0; material < render->material_count; ++material) {
		const AeronGltfMaterial* m = &render->materials[material];
		const float scale = material_scale(b, material);
		if (!(scale > 0.0f))
			continue;
		if (is_screen(m)) {
			const float v = scale * EMISSIVE_IMAGE_RADIANCE * DISPLAY_STRENGTH * screen_peak(render, m);
			const float rgb[3] = { v, v, v };
			emission_record(material, 2, 1, 1, rgb);
			continue;
		}
		if (!has_static_emission(m) || animated(render, m))
			continue;
		const Image image = { .kind = IMAGE_STATIC };
		uint32_t size[2];
		image_texels(b, m, &image, size);
		const char* finer = getenv("AERON_INTERIOR_EMISSION_FINER"); /* TEST ONLY: grid times this */
		for (int a = 0; a < 2; ++a) {
			size[a] *= finer ? (uint32_t)atoi(finer) : 1u;
			size[a] = size[a] < 1u ? 1u : size[a] > 4096u ? 4096u : size[a];
		}
		float* rgb = malloc((size_t)size[0] * size[1] * 3 * sizeof *rgb);
		if (!rgb)
			return;
		for (uint32_t y = 0; y < size[1]; ++y)
			for (uint32_t x = 0; x < size[0]; ++x) {
				const float uv[2] = { ((float)x + 0.5f) / (float)size[0], ((float)y + 0.5f) / (float)size[1] };
				float* v = &rgb[3 * ((size_t)y * size[0] + x)];
				if (!static_light(b->texels, m, uv, v))
					v[0] = v[1] = v[2] = 0.0f;
				for (int c = 0; c < 3; ++c)
					v[c] *= scale;
			}
		emission_record(material, 0, size[0], size[1], rgb);
		free(rgb);
	}
}

bool emissive_emitters_build(const EmissiveEmitterInput* input, EmissiveEmitters* out) {
	memset(out, 0, sizeof *out);
	const AeronGltfModel* render = &input->model->render;
	const uint32_t triangle_count = render->index_count / 3;
	Builder b = { .input = input, .render = render, .texels = input->texels, .out = out };
	const uint32_t image_capacity = render->flipbook_frame_count + 1;
	Image* images = malloc(image_capacity * sizeof *images);
	b.library = effect_texels_open(input->effects_dir);
	b.material_first = calloc((size_t)render->material_count + 2, sizeof *b.material_first);
	b.material_triangles = malloc(((size_t)triangle_count + 1) * sizeof *b.material_triangles);
	out->frame_rows = malloc(((size_t)render->flipbook_frame_count + 1) * sizeof *out->frame_rows);
	bool ok = images && b.library && b.material_first && b.material_triangles && out->frame_rows;
	if (ok) {
		for (uint32_t f = 0; f < render->flipbook_frame_count; ++f)
			out->frame_rows[f] = AERON_FLIGHT_EMISSIVE_LIGHT_NONE;
		/* Each material's triangles, in order. */
		for (uint32_t t = 0; t < triangle_count; ++t) {
			const uint32_t m = emissive_triangle_material(render, t);
			if (m != AERON_GLTF_NO_MATERIAL)
				b.material_first[m + 2]++;
		}
		for (uint32_t m = 0; m < render->material_count; ++m)
			b.material_first[m + 2] += b.material_first[m + 1];
		for (uint32_t t = 0; t < triangle_count; ++t) {
			const uint32_t m = emissive_triangle_material(render, t);
			if (m != AERON_GLTF_NO_MATERIAL)
				b.material_triangles[b.material_first[m + 1]++] = t;
		}
	}
	const char* emission_path = getenv("AERON_INTERIOR_EMISSION_DUMP"); /* TEST ONLY */
	emission_dump = ok && emission_path ? fopen(emission_path, "wb") : NULL;
	const char* group_path = getenv("AERON_INTERIOR_GROUP_DUMP"); /* TEST ONLY */
	group_dump = emission_dump && group_path ? fopen(group_path, "wb") : NULL;
	if (emission_dump) {
		dump_other_emission(&b);
		emission_totals = calloc(3 * (size_t)render->material_count + 1, sizeof *emission_totals);
	}
	ok = ok && build_static(&b);
	for (uint32_t m = 0; ok && m < render->material_count; ++m)
		if (material_scale(&b, m) > 0.0f && animated(render, &render->materials[m]))
			ok = build_animated(&b, m, images, image_capacity);
	for (uint32_t m = 0; ok && m < render->material_count; ++m)
		if (material_scale(&b, m) > 0.0f && is_screen(&render->materials[m]))
			ok = build_screen(&b, m);
	if (group_dump) { /* TEST ONLY */
		fclose(group_dump);
		group_dump = NULL;
	}
	if (emission_dump) { /* TEST ONLY */
		for (uint32_t m = 0; emission_totals && m < render->material_count; ++m) {
			const float total[3] = { (float)emission_totals[3 * m], (float)emission_totals[3 * m + 1],
									 (float)emission_totals[3 * m + 2] };
			if (total[0] > 0.0f || total[1] > 0.0f || total[2] > 0.0f)
				emission_record(m, 4, 1, 1, total);
		}
		free(emission_totals);
		emission_totals = NULL;
		fclose(emission_dump);
		emission_dump = NULL;
		if (b.pending_count > AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS)
			ToolLog_Write(TOOL_LOG_WARNING, LOG_PREFIX "TEST: the emission dump has the %u emitters that get dropped",
						  b.pending_count - AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS);
	}
	if (ok && input->average)
		ok = merge_average(&b);
	else if (ok)
		drop_weakest(&b);
	if (ok)
		ok = make_cells(&b) && emissive_tree_build(out);
	if (!ok)
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
	/* TEST ONLY (AERON_INTERIOR_EMITTER_POINT_DUMP=path): u32 emitter count;
	 * per emitter u32 kind, material, point count, then per point f32
	 * pos[3], value[3]. */
	const char* point_path = getenv("AERON_INTERIOR_EMITTER_POINT_DUMP");
	FILE* point_file = ok && point_path ? fopen(point_path, "wb") : NULL;
	if (point_file) {
		fwrite(&out->count, 4, 1, point_file);
		for (uint32_t e = 0; e < out->count; ++e) {
			const EmissiveEmitter* em = &out->emitters[e];
			uint32_t count = 0;
			for (uint32_t c = em->cell_first; c < em->cell_first + em->cell_count; ++c)
				count += out->cells[c].point_count;
			const uint32_t head[3] = { out->block[e].kind, out->block[e].material, count };
			fwrite(head, 4, 3, point_file);
			for (uint32_t c = em->cell_first; c < em->cell_first + em->cell_count; ++c)
				for (uint32_t i = 0; i < out->cells[c].point_count; ++i) {
					const EmissivePoint* pt = &out->points[out->cells[c].point_first + i];
					fwrite(pt->pos, 4, 3, point_file);
					fwrite(pt->value, 4, 3, point_file);
				}
		}
		fclose(point_file);
	}
	for (uint32_t e = 0; e < b.pending_count; ++e)
		free(b.pending[e].points);
	free(b.pending);
	free(b.raw.items);
	free(b.material_first);
	free(b.material_triangles);
	effect_texels_close(b.library);
	free(images);
	if (!ok)
		emissive_emitters_free(out);
	return ok;
}

void emissive_emitters_free(EmissiveEmitters* emitters) {
	free(emitters->emitters);
	free(emitters->block);
	free(emitters->cells);
	free(emitters->points);
	free(emitters->tree_nodes);
	free(emitters->tree_points);
	free(emitters->colour_points);
	free(emitters->anim_materials);
	free(emitters->table);
	free(emitters->frame_rows);
	memset(emitters, 0, sizeof *emitters);
}

/* ---- Queries ------------------------------------------------------------- */

static float box_distance_squared(const float a_min[3], const float a_max[3], const float b_min[3],
								  const float b_max[3]) {
	float sum = 0.0f;
	for (int i = 0; i < 3; ++i) {
		const float gap = a_min[i] > b_max[i]   ? a_min[i] - b_max[i]
						  : b_min[i] > a_max[i] ? b_min[i] - a_max[i]
												: 0.0f;
		sum += gap * gap;
	}
	return sum;
}

float emissive_emitter_bound(const EmissiveEmitters* emitters, uint32_t e, const float min[3],
							 const float max[3], float min_distance) {
	const EmissiveEmitter* emitter = &emitters->emitters[e];
	const float floor_squared = min_distance * min_distance;
	double sum = 0.0;
	for (uint32_t c = emitter->cell_first; c < emitter->cell_first + emitter->cell_count; ++c) {
		const EmissiveCell* cell = &emitters->cells[c];
		const float d2 = box_distance_squared(cell->min, cell->max, min, max);
		sum += cell->weight / (d2 > floor_squared ? d2 : floor_squared);
	}
	return (float)(emitter->peak * sum / 3.14159265358979323846);
}
