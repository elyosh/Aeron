/*
 * Groups the skins of a ship by the light that they give (ship_light.h).
 *
 * It reads what each skin emits at the same random points of the surface.
 * The random numbers always start from the same seed, so each computer finds
 * the same groups.
 */

#include "ship_light.h"

#include "cooked_glb.h"
#include "effect_library_texels.h"
#include "emissive_light_model.h"
#include "ship_light_file.h"
#include "tool_log.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] ship light: "

/* Two skins share a lightmap when the mean difference of their emission is
 * less than this share of the brighter skin's mean emission, or less than
 * this emission. An emission of 0.02 can't be seen on a hull. */
#define SAME_LIGHT_SHARE 0.1
#define SAME_LIGHT_LEAST 0.02

/* Each triangle gets at least one point. A large triangle gets fewer points
 * than its share, because the points past the first ones add little. */
#define SURFACE_POINTS 20000.0
#define TRIANGLE_POINTS 64

/* Returns the flipbook that always replaces the material's emission, or
 * NULL. */
static const AeronGltfFlipbook* emissive_flipbook(const AeronGltfModel* render, const AeronGltfMaterial* m) {
	for (uint32_t f = m->flipbook_first; f < m->flipbook_first + m->flipbook_count; ++f) {
		const AeronGltfFlipbook* book = &render->flipbooks[f];
		if (book->layer == AERON_ANIM_LAYER_ILLUMINATION && book->state == AERON_ANIM_STATE_ALWAYS &&
			book->frame_count)
			return book;
	}
	return NULL;
}

/* Returns whether the two materials clearly emit the same light at each
 * point. `scales` has 0 for a material that gives no light in the bake. */
static bool same_emission(const AeronGltfModel* render, const float* scales, uint32_t a, uint32_t b) {
	if (a == b)
		return true;
	if (a >= render->material_count || b >= render->material_count)
		return false;
	const AeronGltfMaterial *x = &render->materials[a], *y = &render->materials[b];
	if (scales && scales[a] == 0.0f && scales[b] == 0.0f)
		return true;
	if ((scales && scales[a] != scales[b]) || emissive_flipbook(render, x) || emissive_flipbook(render, y))
		return false;
	for (int c = 0; c < 3; ++c)
		if (x->emissive_factor[c] * x->emissive_strength != y->emissive_factor[c] * y->emissive_strength)
			return false;
	const uint32_t channel = AERON_GLTF_CHANNEL_EMISSIVE;
	const bool dark =
		x->emissive_strength == 0.0f ||
		(x->emissive_factor[0] == 0.0f && x->emissive_factor[1] == 0.0f && x->emissive_factor[2] == 0.0f);
	return dark || (x->atlas_page[channel] == y->atlas_page[channel] &&
					memcmp(x->uv_xform[channel], y->uv_xform[channel], sizeof x->uv_xform[channel]) == 0);
}

static bool any_difference(const AeronGltfModel* render, const float* scales) {
	const uint32_t columns = render->variant_columns;
	for (uint32_t prim = 0; prim < render->total_prim_count; ++prim) {
		const uint32_t* materials = &render->prim_variant_material[(size_t)prim * columns];
		for (uint32_t k = 1; k < columns; ++k)
			if (!same_emission(render, scales, materials[0], materials[k]))
				return true;
	}
	return false;
}

/* Reads what material `material` emits at `uv`. An animated material gives
 * the first image of its animation. Returns false when out of memory. */
static bool read_emission(const AeronGltfModel* render, ModelTexels* texels, EffectTexels* effects,
						  const float* scales, uint32_t material, const float uv[2], float rgb[3]) {
	rgb[0] = rgb[1] = rgb[2] = 0.0f;
	if (material >= render->material_count || (scales && scales[material] == 0.0f))
		return true;
	const AeronGltfMaterial* m = &render->materials[material];
	const AeronGltfFlipbook* book = emissive_flipbook(render, m);
	float texel[4];
	if (book) {
		const AeronGltfFlipbookFrame* frame = &render->flipbook_frames[book->frame_first];
		EffectTexelsImage image;
		bool out_of_memory = false;
		if (effect_texels_find(effects, book->library, frame->key, &image, &out_of_memory)) {
			effect_texels_sample(&image, EFFECT_TEXELS_EMISSIVE, uv, texel);
			for (int c = 0; c < 3; ++c)
				rgb[c] = texel[c] * book->emissive_strength * frame->strength;
			return true;
		}
		if (out_of_memory)
			return false;
	}
	if (!model_texels_sample(texels, m, AERON_GLTF_CHANNEL_EMISSIVE, uv, texel))
		return false;
	for (int c = 0; c < 3; ++c)
		rgb[c] = m->emissive_factor[c] * texel[c] * m->emissive_strength;
	return true;
}

/* Adds one triangle to the sums over the surface: the mean emission of each
 * column of the variant table in `mean`, and the mean difference between
 * columns a > b in difference[a * columns + b]. */
static bool add_triangle(const AeronGltfModel* render, ModelTexels* texels, EffectTexels* effects,
						 const float* scales, uint32_t triangle, double area, double total,
						 EmissiveRandom* random, float (*emission)[3], double* mean, double* difference) {
	const uint32_t columns = render->variant_columns;
	const uint32_t prim = emissive_corner(render, triangle, 0)->prim_id;
	if (prim >= render->total_prim_count)
		return true;
	const uint32_t* materials = &render->prim_variant_material[(size_t)prim * columns];
	int points = 1 + (int)(area / total * SURFACE_POINTS);
	if (points > TRIANGLE_POINTS)
		points = TRIANGLE_POINTS + (points - TRIANGLE_POINTS) / 4;
	const double weight = area / points / total;
	for (int point = 0; point < points; ++point) {
		float u = emissive_random_float(random), v = emissive_random_float(random);
		if (u + v > 1.0f) {
			u = 1.0f - u;
			v = 1.0f - v;
		}
		const float corner[3] = { 1.0f - u - v, u, v };
		float uv[2] = { 0.0f, 0.0f };
		for (uint32_t c = 0; c < 3; ++c)
			for (int i = 0; i < 2; ++i)
				uv[i] += corner[c] * emissive_corner(render, triangle, c)->uv[i];
		for (uint32_t k = 0; k < columns; ++k) {
			if (k && materials[k] == materials[0])
				memcpy(emission[k], emission[0], sizeof emission[k]);
			else if (!read_emission(render, texels, effects, scales, materials[k], uv, emission[k]))
				return false;
			const float* e = emission[k];
			mean[k] += weight * (e[0] + e[1] + e[2]) / 3.0;
			for (uint32_t j = 0; j < k; ++j)
				for (int i = 0; i < 3; ++i)
					difference[(size_t)k * columns + j] += weight * fabsf(e[i] - emission[j][i]) / 3.0;
		}
	}
	return true;
}

/* Puts each variant in the first group whose first member gives nearly the
 * same light, or in a new group. */
static void group_columns(const double* mean, const double* difference, uint32_t columns,
						  ShipLightSkins* skins) {
	uint32_t first[256] = { 0 }; /* the column of each group's first member */
	for (uint32_t k = 1; k < columns; ++k) {
		uint32_t group = 0;
		for (; group < skins->group_count; ++group) {
			const double most = fmax(mean[k], mean[first[group]]);
			const double apart = difference[(size_t)k * columns + first[group]];
			if (apart < SAME_LIGHT_LEAST || apart < SAME_LIGHT_SHARE * most)
				break;
		}
		if (group == skins->group_count)
			first[skins->group_count++] = k;
		skins->groups[k - 1] = (uint8_t)group;
	}
}

static bool compare_skins(const AeronGltfModel* render, const float* scales, const char* effects_dir,
						  ShipLightSkins* skins) {
	const uint32_t columns = render->variant_columns, triangles = render->index_count / 3;
	double* mean = calloc(columns, sizeof *mean);
	double* difference = calloc((size_t)columns * columns, sizeof *difference);
	float (*emission)[3] = malloc(columns * sizeof *emission);
	EffectTexels* effects = effect_texels_open(effects_dir);
	bool ok = mean && difference && emission && effects;
	ModelTexels texels;
	model_texels_open(&texels, render);
	double total = 0.0;
	float normal[3];
	for (uint32_t t = 0; t < triangles; ++t)
		total += emissive_triangle_front(render, t, normal);
	EmissiveRandom random = emissive_random_seed(1, 1);
	for (uint32_t t = 0; ok && total > 0.0 && t < triangles; ++t) {
		const double area = emissive_triangle_front(render, t, normal);
		ok = add_triangle(render, &texels, effects, scales, t, area, total, &random, emission, mean,
						  difference);
	}
	if (ok)
		group_columns(mean, difference, columns, skins);
	model_texels_close(&texels);
	effect_texels_close(effects);
	free(mean);
	free(difference);
	free(emission);
	return ok;
}

/* Takes the names of the variants and the markings list from the model. */
static bool take_lists(AeronGltfModel* render, ShipLightSkins* skins) {
	skins->names = render->variant_names;
	skins->count = render->variant_count;
	skins->markings = render->markings;
	skins->markings_count = render->markings_count;
	render->variant_names = NULL;
	render->variant_count = 0;
	render->markings = NULL;
	render->markings_count = 0;
	skins->groups = calloc(skins->count ? skins->count : 1, sizeof *skins->groups);
	return skins->groups != NULL;
}

static bool has_variants(const uint8_t* glb, size_t size, bool* has) {
	Glb g = { 0 };
	const bool ok = glb_parse(glb, size, &g);
	*has = ok && cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(g.json, "extensions"),
												  "KHR_materials_variants") != NULL;
	glb_free(&g);
	return ok;
}

bool ship_light_read_skins(const uint8_t* glb, size_t size, const char* name,
						   const ShipLightSkippedTags* skipped, const char* effects_dir,
						   ShipLightSkins* skins) {
	memset(skins, 0, sizeof *skins);
	skins->group_count = 1;
	bool has = false;
	AeronFlightModel model;
	if (!has_variants(glb, size, &has) || (has && !glb_load_uncooked(glb, size, &model))) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the model doesn't load", name);
		return false;
	}
	if (!has)
		return true;
	float* scales = NULL;
	uint32_t skipped_count = 0;
	const uint32_t columns = model.render.variant_columns;
	bool ok = ship_light_material_scales(&model.render, skipped, &scales, &skipped_count) &&
			  take_lists(&model.render, skins);
	/* A set of variants has 256 bits, so a model with more variants only has
	 * its default light. */
	if (ok && columns > 1 && columns <= 257 && any_difference(&model.render, scales))
		ok = compare_skins(&model.render, scales, effects_dir, skins);
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		ship_light_free_skins(skins);
	}
	free(scales);
	Aeron_FlightModelFree(&model);
	return ok;
}

void ship_light_free_skins(ShipLightSkins* skins) {
	for (uint32_t v = 0; skins->names && v < skins->count; ++v)
		free(skins->names[v]);
	free(skins->names);
	free(skins->groups);
	free(skins->markings);
	memset(skins, 0, sizeof *skins);
}

bool ship_light_find_skin(const ShipLightSkins* skins, const char* name, uint32_t* variant) {
	for (uint32_t v = 0; v < skins->count; ++v) {
		if (skins->names[v] && strcmp(skins->names[v], name) == 0) {
			*variant = v;
			return true;
		}
	}
	return false;
}

uint32_t ship_light_skin_group(const ShipLightSkins* skins, uint32_t variant) {
	return variant < skins->count ? skins->groups[variant] : 0;
}

void ship_light_group_variants(const ShipLightSkins* skins, uint32_t group, uint32_t variants[8]) {
	memset(variants, 0, 8 * sizeof *variants);
	for (uint32_t v = 0; group && v < skins->count && v < 256; ++v)
		if (skins->groups[v] == group)
			variants[v / 32] |= 1u << (v % 32);
}
