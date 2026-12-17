/*
 * AeronSceneMesh — GPU-resident model upload. See
 * aeron/scene/mesh.h.
 */

#include "aeron/scene/mesh.h"

#include "aeron/asset/flight_light_look.h"
#include "aeron/log.h"
#include "aeron/scene/emissive_light.h"
#include "aeron/scene/image_cache.h"
#include "aeron/scene/ktx2_reader.h"
#include "aeron/scene/probe_set.h"
#include "meshoptimizer.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef char AeronPbrMaterialEntrySizeCheck[sizeof(AeronPbrMaterialEntry) == 176 ? 1 : -1];
typedef char AeronPbrScreenRectSizeCheck[sizeof(AeronPbrScreenRect) == 96 ? 1 : -1];
/* The shadow vertex map reads a vertex's component and primitive as one
 * stream. */
typedef char AeronGltfVertexShadowKeyCheck
	[offsetof(AeronGltfVertex, prim_id) == offsetof(AeronGltfVertex, component) + sizeof(float) ? 1 : -1];

static const char* channel_name(int c) {
	static const char* names[AERON_GLTF_CHANNEL_COUNT] = { "base_color", "normal", "metallic_rough",
														   "emissive" };
	return (c >= 0 && c < AERON_GLTF_CHANNEL_COUNT) ? names[c] : "?";
}

static void close_channel_payloads(Ktx2* channels[AERON_GLTF_CHANNEL_COUNT]) {
	for (int c = 0; c < AERON_GLTF_CHANNEL_COUNT; ++c) {
		if (channels[c]) {
			ktx2_close(channels[c]);
			channels[c] = NULL;
		}
	}
}

/* Destroys the mesh's levels of detail. A level shares everything but its
 * index buffers with the mesh. */
static void destroy_lods(AeronSceneMesh* m) {
	for (uint32_t level = 0; level < m->lod_count; level++) {
		Aeron_DestroyBuffer(m->lods[level]->ibo);
		Aeron_DestroyBuffer(m->lods[level]->shadow_ibo);
		free(m->lods[level]);
	}
}

void AeronScene_MeshDestroy(AeronSceneMesh* m) {
	if (!m) {
		return;
	}
	/* The looks share everything else with this mesh. */
	for (uint32_t look = 1; look < m->look_count; look++) {
		destroy_lods(m->looks[look]);
		Aeron_DestroyBuffer(m->looks[look]->ibo);
		AeronEmissiveLightSet_Destroy(m->looks[look]->emissive_light);
		free(m->looks[look]);
	}
	free(m->looks);
	free(m->look_targets);
	free(m->component_areas);
	free(m->look_variants);
	destroy_lods(m);
	if (m->vbo) {
		Aeron_DestroyBuffer(m->vbo);
	}
	if (m->ibo) {
		Aeron_DestroyBuffer(m->ibo);
	}
	Aeron_DestroyBuffer(m->shadow_ibo);
	Aeron_DestroyBuffer(m->material_buffer);
	Aeron_DestroyBuffer(m->variant_buffer);
	Aeron_DestroyBuffer(m->tag_group_buffer);
	Aeron_DestroyBuffer(m->screen_rect_buffer);
	Aeron_DestroyBuffer(m->anim_buffer);
	for (uint32_t i = 0; i < m->effect_library_count; i++)
		AeronEffectAtlas_Release(m->effect_atlas, m->effect_libraries[i]);
	free(m->effect_libraries);
	for (int c = 0; c < AERON_GLTF_CHANNEL_COUNT; c++) {
		if (m->atlas[c]) {
			Aeron_DestroyTexture(m->atlas[c]);
		}
	}
	free(m->engine_glows);
	free(m->lights);
	free(m->controls);
	free(m->light_variant_masks);
	AeronProbeSet_Destroy(m->probes);
	AeronEmissiveLightSet_Destroy(m->emissive_light);
	free(m->cpu_vertices);
	free(m->cpu_indices);
	free(m->cpu_uvs);
	free(m->cpu_prims);
	free(m->cpu_prim_materials);
	free(m->cpu_materials);
	free(m->buttons);
	AeronFaceBvh_Free(m->render_bvh);
	free(m);
}

/* ===== Variant choice ================================================
 *
 * Variant index i shows variant set->variants[i] (the own materials for
 * AERON_GLTF_NO_VARIANT), and the groups those variants use are loaded.
 * Without a choice the model's markings list is the choice; without one,
 * the single variant index shows the own materials. A loaded group's
 * layers follow the core layers in group order, skipping groups not
 * loaded. */
static uint32_t variant_index_count(const AeronGltfModel* model, const AeronSceneMeshVariants* set) {
	(void)model;
	return set ? set->count : 1u;
}

/* The prim_variant_material column variant index `index` shows. */
static uint32_t variant_column(const AeronGltfModel* model, const AeronSceneMeshVariants* set,
							   uint32_t index) {
	(void)model;
	return set && set->variants[index] != AERON_GLTF_NO_VARIANT ? set->variants[index] + 1u : 0u;
}

/* Keeps what AeronSceneMesh_Pick needs of a model that has buttons. */
static bool retain_pick_data(AeronSceneMesh* s, const AeronGltfModel* model,
							 const AeronSceneMeshVariants* set) {
	const uint32_t rows = variant_index_count(model, set);
	const uint32_t primitives = model->total_prim_count;
	s->cpu_uvs = (float (*)[2])malloc((size_t)model->vertex_count * sizeof *s->cpu_uvs);
	s->cpu_prims = (uint32_t*)malloc((size_t)model->vertex_count * sizeof *s->cpu_prims);
	s->cpu_prim_materials =
		(uint32_t*)malloc((size_t)rows * (primitives ? primitives : 1u) * sizeof *s->cpu_prim_materials);
	s->cpu_materials = (AeronSceneMeshPickMaterial*)calloc(model->material_count ? model->material_count : 1u,
														   sizeof *s->cpu_materials);
	s->buttons = (AeronGltfButton*)malloc((size_t)model->button_count * sizeof *s->buttons);
	if (!s->cpu_uvs || !s->cpu_prims || !s->cpu_prim_materials || !s->cpu_materials || !s->buttons)
		return false;
	for (uint32_t v = 0; v < model->vertex_count; v++) {
		memcpy(s->cpu_uvs[v], model->vertices[v].uv, sizeof s->cpu_uvs[v]);
		s->cpu_prims[v] = model->vertices[v].prim_id;
	}
	for (uint32_t row = 0; row < rows; row++) {
		const uint32_t column = variant_column(model, set, row);
		for (uint32_t primitive = 0; primitive < primitives; primitive++)
			s->cpu_prim_materials[(size_t)row * primitives + primitive] =
				model->prim_variant_material && column < model->variant_columns
					? model->prim_variant_material[(size_t)primitive * model->variant_columns + column]
					: AERON_GLTF_NO_MATERIAL;
	}
	for (uint32_t m = 0; m < model->material_count; m++) {
		const AeronGltfMaterial* material = &model->materials[m];
		s->cpu_materials[m] = (AeronSceneMeshPickMaterial) {
			.button_first = material->button_first,
			.button_count = material->button_count,
			.tag_groups = material->tag_groups,
			.see_through = material->alpha_mode == AERON_GLTF_ALPHA_BLEND && material->button_count == 0,
		};
	}
	memcpy(s->buttons, model->buttons, (size_t)model->button_count * sizeof *s->buttons);
	s->button_count = model->button_count;
	return true;
}

static bool group_loaded(const AeronGltfModel* model, const AeronSceneMeshVariants* set, uint32_t group) {
	if (!set)
		return false;
	const AeronGltfVariantGroup* g = &model->groups[group];
	for (uint32_t index = 0; index < set->count; ++index)
		for (uint32_t v = 0; v < g->variant_count; ++v)
			if (g->variants[v] == set->variants[index])
				return true;
	return false;
}

/* The uploaded layer of channel `channel`'s page `page`: a core page is
 * kept, a loaded group's page moves to its compacted layer, a page of a group
 * not loaded becomes 0 (no variant index shows its materials); UINT32_MAX
 * past the channel's groups. */
static uint32_t channel_layer(const AeronGltfModel* model, const AeronSceneMeshVariants* set, int channel,
							  uint32_t core_layers, uint32_t page) {
	if (page < core_layers)
		return page;
	uint32_t first = core_layers, compacted = core_layers;
	for (uint32_t g = 0; g < model->group_count; ++g) {
		if (model->groups[g].channel != (uint32_t)channel)
			continue;
		const bool loaded = group_loaded(model, set, g);
		if (page < first + model->groups[g].layers)
			return loaded ? compacted + (page - first) : 0u;
		first += model->groups[g].layers;
		compacted += loaded ? model->groups[g].layers : 0u;
	}
	return UINT32_MAX;
}

/* The material primitives without one use (pbr_default_material's values):
 * white base colour factor, no emission, metallic 0, roughness 1, no
 * channel textures. */
static void populate_default_material_entry(AeronPbrMaterialEntry* e) {
	memset(e, 0, sizeof *e);
	for (int c = 0; c < 4; c++) {
		e->base_color_factor[c] = 1.0f;
		e->specular[c] = 1.0f;
		e->atlas[c] = 15u << 12;
	}
	e->emissive_factor[3] = 1.0f;
	e->metal_rough[1] = 1.0f;
	e->metal_rough[2] = 0.5f;
}

/* Fills the mesh's materials, then the default one after them (index
 * material_count), so shaders read any primitive's material from the
 * buffer. Returns the material count. */
static uint32_t populate_material_entries(AeronPbrMaterialEntry* entries, const AeronGltfModel* src,
										  const AeronSceneMeshVariants* set,
										  const uint32_t core_layers[AERON_GLTF_CHANNEL_COUNT],
										  const uint32_t (*anim)[4]) {
	uint32_t n = src->material_count;
	if (n > AERON_GLTF_MAX_MATERIALS) {
		n = AERON_GLTF_MAX_MATERIALS;
	}
	memset(entries, 0, (size_t)n * sizeof *entries);
	populate_default_material_entry(&entries[n]);
	for (uint32_t i = 0; i < n; i++) {
		const AeronGltfMaterial* m = &src->materials[i];
		AeronPbrMaterialEntry* e = &entries[i];

		memcpy(e->base_rect, m->uv_xform[AERON_GLTF_CHANNEL_BASE_COLOR], sizeof e->base_rect);
		memcpy(e->normal_rect, m->uv_xform[AERON_GLTF_CHANNEL_NORMAL], sizeof e->normal_rect);
		memcpy(e->mr_rect, m->uv_xform[AERON_GLTF_CHANNEL_METALLIC_ROUGHNESS], sizeof e->mr_rect);
		memcpy(e->emissive_rect, m->uv_xform[AERON_GLTF_CHANNEL_EMISSIVE], sizeof e->emissive_rect);

		memcpy(e->base_color_factor, m->base_color_factor, sizeof e->base_color_factor);
		e->emissive_factor[0] = m->emissive_factor[0];
		e->emissive_factor[1] = m->emissive_factor[1];
		e->emissive_factor[2] = m->emissive_factor[2];
		e->emissive_factor[3] = m->emissive_strength;
		e->metal_rough[0] = m->metallic_factor;
		e->metal_rough[1] = m->roughness_factor;
		e->metal_rough[2] = m->alpha_cutoff;
		e->metal_rough[3] = m->transmission_factor;
		e->specular[0] = m->specular_color_factor[0];
		e->specular[1] = m->specular_color_factor[1];
		e->specular[2] = m->specular_color_factor[2];
		e->specular[3] = m->specular_factor;
		for (int c = 0; c < AERON_GLTF_CHANNEL_COUNT; c++) {
			const uint32_t page = src->group_count
									  ? channel_layer(src, set, c, core_layers[c], m->atlas_page[c])
									  : m->atlas_page[c];
			e->atlas[c] = (page & 0xFFFu) | (m->atlas_max_lod[c] & 0xFu) << 12;
		}

		/* flags mirror UV-xform scale presence (scale.xy > 0), matching
		 * the FS sentinel: scale==0 means channel absent. */
		uint32_t flags = 0;
		if (e->normal_rect[2] > 0.0f || e->normal_rect[3] > 0.0f) {
			flags |= 0x1u;
		}
		if (e->mr_rect[2] > 0.0f || e->mr_rect[3] > 0.0f) {
			flags |= 0x2u;
		}
		if (e->emissive_rect[2] > 0.0f || e->emissive_rect[3] > 0.0f) {
			flags |= 0x4u;
		}
		if (m->alpha_mode == AERON_GLTF_ALPHA_BLEND) {
			flags |= 0x8u; /* FS: alpha = tex.a * factor.a (blend prims) */
		}
		if (m->alpha_mode == AERON_GLTF_ALPHA_MASK) {
			flags |= 0x20u; /* FS: discard base alpha below metal_rough.z */
		}
		if (m->transmission_factor > 0.0f) {
			flags |= 0x40u; /* FS: thin glass, transmission metal_rough.w x base alpha */
		}
		e->flags = flags;
		e->screen_first = m->screen_first;
		e->screen_count = m->screen_count;
		e->screen_flags = m->screen_flags;
		if (anim)
			memcpy(e->anim, anim[i], sizeof e->anim);
	}
	return n;
}

/* Usage flags of the mesh's material, screen and animation buffers. When
 * the mesh has the animated emissive light, its colour pass reads them
 * too. */
static uint32_t mesh_storage_usage(const AeronSceneMesh* s) {
	const int animated = s->emissive_light && !s->emissive_light->is_static;
	return AERON_BUFFER_USAGE_STORAGE | (animated ? AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ : 0u);
}

static int build_material_storage(AeronSceneMesh* s, const AeronGltfModel* model,
								  const AeronSceneMeshVariants* set,
								  const uint32_t core_layers[AERON_GLTF_CHANNEL_COUNT],
								  const uint32_t (*anim)[4], const char* name,
								  AeronPbrMaterialEntry** out_entries, uint32_t* out_bytes) {
	/* The mesh's materials, then the default one. */
	const uint32_t allocation_count =
		(model->material_count > AERON_GLTF_MAX_MATERIALS ? AERON_GLTF_MAX_MATERIALS
														  : model->material_count) +
		1u;
	if (!out_entries || !out_bytes) {
		return 0;
	}
	*out_entries = NULL;
	*out_bytes = 0;
	AeronPbrMaterialEntry* entries =
		(AeronPbrMaterialEntry*)malloc((size_t)allocation_count * sizeof *entries);
	if (!entries) {
		return 0;
	}
	s->material_count = populate_material_entries(entries, model, set, core_layers, anim);
	const uint32_t bytes = allocation_count * (uint32_t)sizeof *entries;
	s->material_buffer = Aeron_CreateBuffer(&(AeronBufferDesc) {
		.size = bytes,
		.usage = mesh_storage_usage(s),
		.debug_name = name,
	});
	if (!s->material_buffer) {
		free(entries);
		return 0;
	}
	*out_entries = entries;
	*out_bytes = bytes;
	return 1;
}

/* Screen rectangles in their shader record; NULL storage without any. */
static int build_screen_storage(AeronSceneMesh* s, const AeronGltfModel* model, const char* name,
								AeronPbrScreenRect** out_rects, uint32_t* out_bytes) {
	*out_rects = NULL;
	*out_bytes = 0;
	s->screen_hide_mask = model->screen_hide_mask;
	s->screen_source_mask = 0;
	if (model->screen_rect_count == 0) {
		return 1;
	}
	AeronPbrScreenRect* rects = (AeronPbrScreenRect*)calloc(model->screen_rect_count, sizeof *rects);
	if (!rects) {
		return 0;
	}
	for (uint32_t i = 0; i < model->screen_rect_count; ++i) {
		const AeronGltfScreenRect* src = &model->screen_rects[i];
		AeronPbrScreenRect* dst = &rects[i];
		memcpy(dst->dst, src->dst, sizeof dst->dst);
		memcpy(dst->bg_gain, src->bg, sizeof src->bg);
		dst->bg_gain[3] = src->gain;
		memcpy(dst->highlight, src->highlight, sizeof src->highlight);
		memcpy(dst->lock, src->lock, sizeof src->lock);
		memcpy(dst->bar, src->bar, sizeof src->bar);
		dst->info[0] = src->layers;
		dst->info[1] = src->source;
		if ((src->layers & AERON_GLTF_SCREEN_LAYER_BAR) == 0 && src->source < AERON_GLTF_SCREEN_MAX_SOURCES)
			s->screen_source_mask |= (uint64_t)1 << src->source;
	}
	const uint32_t bytes = model->screen_rect_count * (uint32_t)sizeof *rects;
	s->screen_rect_buffer = Aeron_CreateBuffer(&(AeronBufferDesc) {
		.size = bytes,
		.usage = mesh_storage_usage(s),
		.debug_name = name,
	});
	if (!s->screen_rect_buffer) {
		free(rects);
		return 0;
	}
	s->screen_rect_count = model->screen_rect_count;
	*out_rects = rects;
	*out_bytes = bytes;
	return 1;
}

/* ===== Material animation ============================================
 *
 * The records of material_anim_layout.hlsli: the header, then per animated
 * material its flipbooks (each followed by its uv record when it has one),
 * then their frames. */
typedef struct AnimRecords {
	uint32_t (*items)[4];
	uint32_t count, capacity;
} AnimRecords;

static uint32_t* anim_record(AnimRecords* r) {
	if (r->count == r->capacity) {
		const uint32_t capacity = r->capacity ? r->capacity * 2u : 64u;
		uint32_t (*grown)[4] = (uint32_t (*)[4])realloc(r->items, capacity * sizeof *r->items);
		if (!grown)
			return NULL;
		r->items = grown;
		r->capacity = capacity;
	}
	uint32_t* record = r->items[r->count++];
	memset(record, 0, sizeof *r->items);
	return record;
}

static uint32_t float_bits(float f) {
	uint32_t u;
	memcpy(&u, &f, sizeof u);
	return u;
}

/* The mesh's effect library index of `name`, acquiring it once; UINT32_MAX
 * when it cannot be loaded (its frames show the static material). `names`
 * are the acquired libraries' names, `failed` those that failed. */
static uint32_t anim_library(AeronSceneMesh* s, AeronCommandBuffer* cmd, const char* name, const char** names,
							 const char** failed, uint32_t* failed_count) {
	for (uint32_t i = 0; i < s->effect_library_count; i++)
		if (strcmp(names[i], name) == 0)
			return s->effect_libraries[i];
	for (uint32_t i = 0; i < *failed_count; i++)
		if (strcmp(failed[i], name) == 0)
			return UINT32_MAX;
	uint32_t library;
	if (!AeronEffectAtlas_Acquire(s->effect_atlas, cmd, name, &library)) {
		failed[(*failed_count)++] = name;
		return UINT32_MAX;
	}
	names[s->effect_library_count] = name;
	s->effect_libraries[s->effect_library_count++] = library;
	return library;
}

/* A frame record (two for illumination, the second with the emission
 * strength) of image `key`; the layer AERON_ANIM_NO_LAYER when the library
 * lacks it. Returns false on OOM. */
static bool anim_frame(AnimRecords* r, const AeronEffectAtlas* atlas, uint32_t library, uint32_t layer,
					   const char* key, float end, float emissive_strength, uint32_t* missing) {
	AeronEffectImage image;
	const bool found = library != UINT32_MAX && AeronEffectAtlas_Find(atlas, library, key, &image) &&
					   image.present[AERON_EFFECT_LAYER] &&
					   (layer != AERON_ANIM_LAYER_ILLUMINATION || image.present[AERON_EFFECT_EMISSIVE]);
	*missing += !found;
	for (uint32_t t = 0; t < AERON_ANIM_FRAME_RECORDS(layer); t++) {
		uint32_t* record = anim_record(r);
		if (!record)
			return false;
		record[0] = AERON_ANIM_NO_LAYER;
		record[3] = float_bits(t == 0 ? end : emissive_strength);
		if (found) {
			record[0] = (image.layer[t] & 0xFFFu) | (image.lod[t] & 0xFu) << 12;
			record[1] = image.rect[t][0] | image.rect[t][1] << 16;
			record[2] = image.rect[t][2] | image.rect[t][3] << 16;
		}
	}
	return true;
}

/* A damage alternative's records: its three stage frames (layer
 * AERON_ANIM_NO_LAYER for none or a missing image), then its placement.
 * Returns false on OOM. */
static bool anim_damage(AnimRecords* r, const AeronEffectAtlas* atlas, uint32_t library,
						const AeronGltfDamage* damage, uint32_t* missing) {
	for (uint32_t stage = 0; stage < AERON_ANIM_DAMAGE_STAGES; stage++) {
		uint32_t* record = anim_record(r);
		if (!record)
			return false;
		record[0] = AERON_ANIM_NO_LAYER;
		AeronEffectImage image;
		if (!damage->stages[stage])
			continue;
		if (library == UINT32_MAX || !AeronEffectAtlas_Find(atlas, library, damage->stages[stage], &image) ||
			!image.present[AERON_EFFECT_LAYER]) {
			(*missing)++;
			continue;
		}
		record[0] = (image.layer[0] & 0xFFFu) | (image.lod[0] & 0xFu) << 12;
		record[1] = image.rect[0][0] | image.rect[0][1] << 16;
		record[2] = image.rect[0][2] | image.rect[0][3] << 16;
	}
	uint32_t* placement = anim_record(r);
	if (!placement)
		return false;
	placement[0] = float_bits(damage->scale[0]);
	placement[1] = float_bits(damage->scale[1]);
	placement[2] = damage->has_scale ? 1u : 0u;
	placement[3] = damage->offset_mode;
	uint32_t* range = anim_record(r);
	if (!range)
		return false;
	for (int k = 0; k < 4; k++)
		range[k] = float_bits(damage->offset[k]);
	return true;
}

/* Writes the records of a detail layer: its image (layer
 * AERON_ANIM_NO_LAYER when the library doesn't have it) with its blend and
 * strength, then its UV scale and fade. Returns false when out of memory. */
static bool anim_detail(AnimRecords* r, const AeronEffectAtlas* atlas, uint32_t library,
						const AeronGltfDetail* detail, uint32_t* missing) {
	uint32_t* record = anim_record(r);
	if (!record)
		return false;
	AeronEffectImage image;
	const bool found = library != UINT32_MAX &&
					   AeronEffectAtlas_Find(atlas, library, detail->image, &image) &&
					   image.present[AERON_EFFECT_LAYER];
	*missing += !found;
	record[0] = AERON_ANIM_NO_LAYER | detail->blend << AERON_ANIM_DETAIL_BLEND_SHIFT;
	record[3] = float_bits(detail->strength);
	if (found) {
		record[0] = (image.layer[0] & 0xFFFu) | (image.lod[0] & 0xFu) << 12 |
					detail->blend << AERON_ANIM_DETAIL_BLEND_SHIFT;
		record[1] = image.rect[0][0] | image.rect[0][1] << 16;
		record[2] = image.rect[0][2] | image.rect[0][3] << 16;
	}
	uint32_t* params = anim_record(r);
	if (!params)
		return false;
	params[0] = float_bits(detail->uv_scale);
	params[1] = float_bits(detail->fade_distance > 0.0f ? 1.0f / detail->fade_distance : 0.0f);
	return true;
}

/* The energy effects' records, from header record 0.x: per effect a
 * flipbook record (mode, first frame, frame count, total seconds), then
 * asuint(strength), asuint(tile size in metres), then its frames, one
 * record each (the emissive image). Returns false on OOM. */
static bool anim_energy(AnimRecords* r, const AeronEffectData* data, float extent, uint32_t* missing) {
	r->items[0][0] = r->count;
	uint32_t book[AERON_EFFECT_ENERGY_COUNT];
	for (int e = 0; e < AERON_EFFECT_ENERGY_COUNT; e++) {
		AeronEffectEnergy energy = { 0 };
		AeronEffectData_Energy(data, e, &energy);
		book[e] = r->count;
		if (!anim_record(r) || !anim_record(r))
			return false;
		uint32_t* record = r->items[book[e]];
		uint32_t* params = r->items[book[e] + 1];
		record[0] = (energy.once ? AERON_ANIM_MODE_ONCE : AERON_ANIM_MODE_LOOP)
					<< AERON_ANIM_FLIPBOOK_MODE_SHIFT;
		record[2] = energy.frame_count;
		params[0] = float_bits(energy.strength);
		params[1] = float_bits(energy.tile * extent);
	}
	for (int e = 0; e < AERON_EFFECT_ENERGY_COUNT; e++) {
		r->items[book[e]][1] = r->count;
		double end = 0.0;
		for (uint32_t f = 0; f < r->items[book[e]][2]; f++) {
			AeronEffectImage image;
			const int found = AeronEffectData_EnergyFrame(data, e, f, &image, &end);
			if (!anim_record(r))
				return false;
			uint32_t* record = r->items[r->count - 1];
			record[0] = AERON_ANIM_NO_LAYER;
			record[3] = float_bits((float)end);
			*missing += !found;
			if (found) {
				record[0] = (image.layer[AERON_EFFECT_EMISSIVE] & 0xFFFu) |
							(image.lod[AERON_EFFECT_EMISSIVE] & 0xFu) << 12;
				record[1] = image.rect[AERON_EFFECT_EMISSIVE][0] | image.rect[AERON_EFFECT_EMISSIVE][1] << 16;
				record[2] = image.rect[AERON_EFFECT_EMISSIVE][2] | image.rect[AERON_EFFECT_EMISSIVE][3] << 16;
			}
		}
		r->items[book[e]][3] = float_bits((float)end);
	}
	return true;
}

/* Builds the records of the model's flipbooks, damage alternatives and
 * detail layers, and writes each material's anim into `out_anim` (all 0
 * without animation). Builds no records when nothing animates. Returns 0
 * when out of memory. */
static int build_anim_records(AeronSceneMesh* s, AeronCommandBuffer* cmd, const AeronGltfModel* model,
							  const AeronEffectData* effect_data, float extent, const char* name,
							  AnimRecords* r, uint32_t (**out_anim)[4], uint32_t* frame_records) {
	*out_anim = NULL;
	uint32_t energy_mask = 0;
	for (uint32_t m = 0; effect_data && m < model->material_count; m++)
		energy_mask |= model->materials[m].energy_mask;
	if (!s->effect_atlas ||
		(!model->flipbook_count && !model->damage_count && !model->detail_count && !energy_mask))
		return 1;
	const uint32_t library_capacity = model->flipbook_count + model->damage_count + model->detail_count;
	uint32_t (*anim)[4] = (uint32_t (*)[4])calloc(model->material_count, sizeof *anim);
	const char** names = (const char**)calloc(library_capacity, sizeof *names);
	const char** failed = (const char**)calloc(library_capacity, sizeof *failed);
	s->effect_libraries = (uint32_t*)calloc(library_capacity, sizeof *s->effect_libraries);
	int ok = anim && names && failed && s->effect_libraries && anim_record(r);
	uint32_t failed_count = 0, missing = 0, frames = 0;
	if (ok && energy_mask)
		ok = anim_energy(r, effect_data, extent, &missing);
	for (uint32_t m = 0; ok && m < model->material_count; m++) {
		const AeronGltfMaterial* material = &model->materials[m];
		const uint32_t energy = effect_data ? material->energy_mask & 0x7u : 0u;
		if (!material->flipbook_count && !material->damage_count && !material->detail_count && !energy)
			continue;
		/* The flipbooks, then their frames, then the damage alternatives,
		 * then the detail layers. */
		const uint32_t first = r->count;
		for (uint32_t b = 0; ok && b < material->flipbook_count; b++) {
			const AeronGltfFlipbook* fb = &model->flipbooks[material->flipbook_first + b];
			uint32_t* record = anim_record(r);
			ok = record != NULL;
			if (ok) {
				s->anim_states |= 1u << (fb->state & 0x1Fu);
				record[0] = fb->state | fb->layer << AERON_ANIM_FLIPBOOK_LAYER_SHIFT |
							fb->mode << AERON_ANIM_FLIPBOOK_MODE_SHIFT |
							(uint32_t)fb->blend_frames << AERON_ANIM_FLIPBOOK_BLEND_SHIFT |
							(uint32_t)(fb->unlit * 255.0f + 0.5f) << AERON_ANIM_FLIPBOOK_UNLIT_SHIFT;
				record[2] = fb->frame_count;
			}
		}
		for (uint32_t b = 0, book = first; ok && b < material->flipbook_count; b++) {
			const AeronGltfFlipbook* fb = &model->flipbooks[material->flipbook_first + b];
			const uint32_t library = fb->frame_count
										 ? anim_library(s, cmd, fb->library, names, failed, &failed_count)
										 : UINT32_MAX;
			float end = 0.0f;
			r->items[book][1] = r->count;
			for (uint32_t f = 0; ok && f < fb->frame_count; f++) {
				const AeronGltfFlipbookFrame* frame = &model->flipbook_frames[fb->frame_first + f];
				if (frame_records)
					frame_records[fb->frame_first + f] = r->count;
				end += frame->seconds;
				ok = anim_frame(r, s->effect_atlas, library, fb->layer, frame->key, end,
								fb->emissive_strength * frame->strength, &missing);
			}
			r->items[book][3] = float_bits(end);
			frames += fb->frame_count;
			book++;
		}
		const uint32_t damage_first = r->count;
		for (uint32_t d = 0; ok && d < material->damage_count; d++) {
			const AeronGltfDamage* damage = &model->damages[material->damage_first + d];
			const uint32_t library = anim_library(s, cmd, damage->library, names, failed, &failed_count);
			ok = anim_damage(r, s->effect_atlas, library, damage, &missing);
			frames += AERON_ANIM_DAMAGE_STAGES;
		}
		const uint32_t detail_first = r->count;
		for (uint32_t d = 0; ok && d < material->detail_count; d++) {
			const AeronGltfDetail* detail = &model->details[material->detail_first + d];
			const uint32_t library = anim_library(s, cmd, detail->library, names, failed, &failed_count);
			ok = anim_detail(r, s->effect_atlas, library, detail, &missing);
			frames++;
		}
		if (detail_first > 0xFFFFu) {
			Aeron_LogError("aeron.scene", "%s: too many animation records; material %u stays static", name,
						   m);
			continue;
		}
		if (material->detail_count) {
			anim[m][0] = detail_first | material->detail_count << 16;
			s->has_details = true;
		}
		if (material->flipbook_count)
			anim[m][1] = first | material->flipbook_count << 16;
		if (material->damage_count) {
			s->anim_damage = true;
			anim[m][2] = damage_first | material->damage_count << 16;
			anim[m][3] = (material->damage_choice & 0xFFFu) << 8 | (material->damage_placement & 0xFFFu)
																	   << 20;
		}
		anim[m][3] |= energy;
		s->anim_energy |= energy;
	}
	free((void*)names);
	free((void*)failed);
	if (!ok) {
		free(anim);
		return 0;
	}
	if (missing)
		Aeron_LogWarn("aeron.scene", "%s: %u of %u animation images are not in their libraries", name,
					  missing, frames);
	*out_anim = anim;
	return 1;
}

/* The variant buffer, which gives each primitive's material per variant
 * index, and the tag group buffer, which gives that material's tag groups in
 * the same layout. Both use `*out_bytes` bytes. */
static int build_variant_storage(AeronSceneMesh* s, const AeronGltfModel* model,
								 const AeronSceneMeshVariants* set, const char* name, const char* tag_name,
								 uint32_t** out_values, uint32_t** out_tag_values, uint32_t* out_bytes) {
	const uint32_t primitive_count = model->total_prim_count;
	if (!out_values || !out_tag_values || !out_bytes) {
		return 0;
	}
	*out_values = NULL;
	*out_tag_values = NULL;
	*out_bytes = 0;
	const uint32_t groups = primitive_count > 0 ? (primitive_count + 3u) / 4u : 1u;
	const uint32_t rows = variant_index_count(model, set);
	const size_t value_count = (size_t)groups * rows * 4u;
	if (value_count > UINT32_MAX / sizeof(uint32_t)) {
		return 0;
	}
	uint32_t* values = (uint32_t*)malloc(value_count * sizeof *values);
	uint32_t* tag_values = (uint32_t*)calloc(value_count, sizeof *tag_values);
	if (!values || !tag_values) {
		free(values);
		free(tag_values);
		return 0;
	}
	for (size_t i = 0; i < value_count; ++i) {
		values[i] = AERON_GLTF_NO_MATERIAL;
	}
	if (model->prim_variant_material && model->variant_columns > 0) {
		for (uint32_t row = 0; row < rows; ++row) {
			/* Storage row `row` holds variant index `row`. */
			const uint32_t column = variant_column(model, set, row);
			for (uint32_t primitive = 0; primitive < primitive_count; ++primitive) {
				const size_t slot = ((size_t)row * groups + primitive / 4u) * 4u + primitive % 4u;
				const uint32_t material =
					model->prim_variant_material[(size_t)primitive * model->variant_columns + column];
				values[slot] = material;
				if (material < model->material_count)
					tag_values[slot] = model->materials[material].tag_groups;
			}
		}
	}
	const uint32_t bytes = (uint32_t)(value_count * sizeof *values);
	s->variant_buffer = Aeron_CreateBuffer(&(AeronBufferDesc) {
		.size = bytes,
		.usage = AERON_BUFFER_USAGE_STORAGE,
		.debug_name = name,
	});
	s->tag_group_buffer = Aeron_CreateBuffer(&(AeronBufferDesc) {
		.size = bytes,
		.usage = AERON_BUFFER_USAGE_STORAGE,
		.debug_name = tag_name,
	});
	if (!s->variant_buffer || !s->tag_group_buffer) {
		free(values);
		free(tag_values);
		return 0;
	}
	s->variant_groups_per_row = groups;
	s->tag_groups = model->tag_groups;
	*out_values = values;
	*out_tag_values = tag_values;
	*out_bytes = bytes;
	return 1;
}

/* Channel `channel`'s atlas: the core layers, then those of the channel's
 * variant groups `set` uses. Returns NULL on failure (logged). */
static AeronTexture* upload_channel_groups(AeronCommandBuffer* cmd, const AeronGltfModel* model,
										   const AeronSceneMeshVariants* set, int channel, const Ktx2* core,
										   const char* label) {
	const Ktx2** parts = (const Ktx2**)calloc((size_t)model->group_count + 1u, sizeof *parts);
	if (!parts) {
		return NULL;
	}
	uint32_t count = 0, layers = 0, channel_groups = 0;
	size_t bytes = 0;
	bool ok = true;
	parts[count++] = core;
	for (uint32_t g = 0; ok && g < model->group_count; ++g) {
		if (model->groups[g].channel != (uint32_t)channel) {
			continue;
		}
		channel_groups++;
		if (!group_loaded(model, set, g)) {
			continue;
		}
		const AeronGltfVariantGroup* group = &model->groups[g];
		Ktx2* part = ktx2_open_mem(group->ktx2.data, group->ktx2.size, label);
		ok = part && ktx2_layer_count(part) == (int)group->layers;
		if (part) {
			parts[count++] = part;
		}
		layers += group->layers;
		bytes += group->ktx2.size;
		if (!ok) {
			Aeron_LogError("aeron.scene", "%s: variant group %u is not a %u-layer KTX2", label, g,
						   group->layers);
		}
	}
	AeronTexture* texture = ok ? Aeron_ImageUploadKtx2Layers(cmd, parts, count, label) : NULL;
	Aeron_LogVerbose("aeron.scene", "%s: %u variant indices, %u of %u variant groups (%u layers, %zu bytes)",
					 label, set->count, count - 1u, channel_groups, layers, bytes);
	for (uint32_t i = 1; i < count; ++i) {
		ktx2_close((Ktx2*)parts[i]);
	}
	free(parts);
	return texture;
}

/* Works out which variant indices each light of `s` shines with, from the
 * variants that the light names (AeronFlightLight.variant_mask) and the
 * variant each index shows. Without lights that name variants, every light
 * shines with every index. Returns false when out of memory. */
static bool mesh_light_variants(AeronSceneMesh* s, const AeronSceneMeshVariants* set) {
	bool any = false;
	for (uint32_t i = 0; i < s->light_count; ++i)
		any = any || s->lights[i].has_variants;
	if (!any)
		return true;
	uint32_t count = set ? set->count : 1u;
	if (count > AERON_SCENE_MESH_LIGHT_VARIANT_INDICES)
		count = AERON_SCENE_MESH_LIGHT_VARIANT_INDICES;
	s->light_variant_masks =
		(uint32_t*)calloc((size_t)s->light_count * AERON_SCENE_MESH_LIGHT_VARIANT_WORDS, sizeof(uint32_t));
	if (!s->light_variant_masks)
		return false;
	s->light_variant_index_count = count;
	for (uint32_t i = 0; i < s->light_count; ++i) {
		const AeronFlightLight* light = &s->lights[i];
		uint32_t* mask = &s->light_variant_masks[(size_t)i * AERON_SCENE_MESH_LIGHT_VARIANT_WORDS];
		for (uint32_t index = 0; index < count; ++index) {
			const uint32_t variant = set ? set->variants[index] : AERON_GLTF_NO_VARIANT;
			const uint32_t bit =
				variant == AERON_GLTF_NO_VARIANT ? AERON_FLIGHT_LIGHT_OWN_MATERIALS : variant;
			if (!light->has_variants || (bit <= AERON_FLIGHT_LIGHT_OWN_MATERIALS &&
										 (light->variant_mask[bit / 32] & (1u << (bit % 32)))))
				mask[index / 32] |= 1u << (index % 32);
		}
	}
	return true;
}

/* ---- Shadow index buffers ---- */

/* For each of the model's vertices, level 0's and the levels' added ones,
 * the first vertex with the same position, component and primitive: the
 * vertices that the shadow pass can't tell apart. NULL when out of memory or
 * without vertices. */
static uint32_t* shadow_vertex_map(const AeronGltfModel* model) {
	const size_t count = (size_t)model->vertex_count + model->lod_vertex_count;
	if (count == 0 || !model->vertices) {
		return NULL;
	}
	uint32_t* remap = malloc(sizeof(uint32_t) * count);
	uint32_t* first = malloc(sizeof(uint32_t) * count);
	if (!remap || !first) {
		free(remap);
		free(first);
		return NULL;
	}
	const struct meshopt_Stream streams[2] = {
		{ model->vertices[0].pos, sizeof model->vertices[0].pos, sizeof(AeronGltfVertex) },
		{ &model->vertices[0].component, sizeof(float) + sizeof(uint32_t), sizeof(AeronGltfVertex) },
	};
	/* remap numbers the distinct vertices; `first` first holds, for each
	 * number, the first vertex that has it. */
	const size_t distinct = meshopt_generateVertexRemapMulti(remap, NULL, count, count, streams, 2);
	for (size_t k = 0; k < distinct; k++) {
		first[k] = UINT32_MAX;
	}
	for (size_t v = 0; v < count; v++) {
		if (first[remap[v]] == UINT32_MAX) {
			first[remap[v]] = (uint32_t)v;
		}
	}
	for (size_t v = 0; v < count; v++) {
		remap[v] = first[remap[v]];
	}
	free(first);
	return remap;
}

/* Uploads the shadow pass's copy of `count` indices: each one replaced
 * through `map` (shadow_vertex_map), then the triangles reordered for the
 * vertex cache. The order doesn't matter in a depth-only pass. NULL when
 * there is no map or it can't be built; the shadow pass then draws from the
 * mesh's own indices. */
static AeronBuffer* shadow_indices(AeronCommandBuffer* cmd, const uint32_t* map, size_t vertex_count,
								   const uint32_t* indices, uint32_t count, const char* buffer_name) {
	if (!map || count == 0) {
		return NULL;
	}
	uint32_t* mapped = malloc(sizeof(uint32_t) * count);
	uint32_t* ordered = malloc(sizeof(uint32_t) * count);
	AeronBuffer* ibo = NULL;
	if (mapped && ordered) {
		for (uint32_t i = 0; i < count; i++) {
			mapped[i] = map[indices[i]];
		}
		meshopt_optimizeVertexCache(ordered, mapped, count, vertex_count);
		const uint32_t bytes = count * (uint32_t)sizeof(uint32_t);
		ibo = Aeron_CreateBuffer(&(AeronBufferDesc) { .usage = AERON_BUFFER_USAGE_INDEX, .size = bytes });
		const AeronBufferUploadDesc upload = { .buffer = ibo, .data = ordered, .size = bytes };
		if (ibo && Aeron_UploadBufferBatchCmd(cmd, &upload, 1)) {
			Aeron_GpuDebugNameBuffer(ibo, buffer_name);
		} else {
			Aeron_DestroyBuffer(ibo);
			ibo = NULL;
		}
	}
	if (!ibo) {
		Aeron_LogWarn("aeron.scene", "%s failed to load; shadows use the full indices", buffer_name);
	}
	free(mapped);
	free(ordered);
	return ibo;
}

/* Builds a mesh for each of the model's levels of detail. It shares this
 * mesh's buffers, textures and materials, and has its own index buffers and
 * ranges. If a level fails, it and the coarser ones are left out with a
 * warning, and the model keeps more detail than it needs. `shadow_map` is
 * the model's shadow_vertex_map, or NULL. The first levels are the emissive
 * light's own when it has some (AeronEmissiveLightSet.level_count): they
 * draw with its indices and keep the mesh's light. */
static void build_lods(AeronCommandBuffer* cmd, AeronSceneMesh* s, const AeronGltfModel* model,
					   const char* name, const uint32_t* shadow_map) {
	const uint32_t* lit_indices = s->emissive_light ? s->emissive_light->level_indices : NULL;
	const uint32_t lit_count = lit_indices ? s->emissive_light->level_count : 0;
	for (uint32_t level = 0; level < model->lod_count && level < AERON_GLTF_MAX_LODS; level++) {
		const AeronGltfLod* lod = &model->lods[level];
		const bool lit = level < lit_count;
		const uint32_t bytes = lod->index_count * (uint32_t)sizeof(uint32_t);
		const AeronBufferDesc desc = { .usage = AERON_BUFFER_USAGE_INDEX, .size = bytes };
		AeronBuffer* ibo = lod->index_count ? Aeron_CreateBuffer(&desc) : NULL;
		AeronSceneMesh* copy = ibo ? malloc(sizeof *copy) : NULL;
		AeronBufferUploadDesc upload = {
			.buffer = ibo,
			.data = (lit ? lit_indices : model->lod_indices) + lod->index_offset,
			.size = bytes,
		};
		if (!copy || !Aeron_UploadBufferBatchCmd(cmd, &upload, 1)) {
			Aeron_LogWarn("aeron.scene",
						  "%s: level of detail %u failed to load; the model stays more detailed", name,
						  level + 1);
			Aeron_DestroyBuffer(ibo);
			free(copy);
			return;
		}
		char buffer_name[512];
		snprintf(buffer_name, sizeof buffer_name, "%s.lod%u.indices", name, level + 1);
		Aeron_GpuDebugNameBuffer(ibo, buffer_name);
		*copy = *s;
		copy->ibo = ibo;
		snprintf(buffer_name, sizeof buffer_name, "%s.lod%u.shadow_indices", name, level + 1);
		copy->shadow_ibo =
			shadow_indices(cmd, shadow_map, (size_t)model->vertex_count + model->lod_vertex_count,
						   model->lod_indices + lod->index_offset, lod->ranges[0], buffer_name);
		copy->index_count = lod->index_count;
		copy->opaque_index_count = lod->ranges[0];
		copy->opaque_screen_index_count = lod->ranges[1];
		copy->mask_index_offset = lod->ranges[0];
		copy->mask_index_count = lod->ranges[2];
		copy->mask_screen_index_count = lod->ranges[3];
		copy->blend_index_offset = lod->ranges[0] + lod->ranges[2];
		copy->blend_index_count = lod->ranges[4];
		copy->blend_screen_index_count = lod->ranges[5];
		copy->lod_count = 0;
		memset(copy->lods, 0, sizeof copy->lods);
		/* The light's UVs are only for level 0's triangles and for the
		 * triangles of its own levels. The level doesn't own the light:
		 * AeronScene_MeshDestroy destroys it with level 0. */
		if (!lit)
			copy->emissive_light = NULL;
		copy->lod_base = s;
		copy->lod_level = level + 1;
		s->lods[level] = copy;
		s->lod_error[level] = lod->error;
		s->lod_count = level + 1;
	}
}

typedef struct LoadedLook {
	const AeronFlightLightLook* source;
	AeronEmissiveLightSet* light;
	/* This is the model's render data with the look's levels of detail. Only
	 * lod_indices belongs to the look. */
	AeronGltfModel render;
} LoadedLook;

typedef struct LoadedLooks {
	LoadedLook* items;
	uint32_t count;
} LoadedLooks;

/* Reads the lightmaps of the looks in `info`, and adds the vertices that
 * they need to `geometry`. A look that can't be loaded is left out, with a
 * warning. */
static void load_looks(AeronCommandBuffer* cmd, const AeronSceneMeshCreateInfo* info, const char* name,
					   AeronEmissiveLightGeometry* geometry, LoadedLooks* looks) {
	const AeronFlightModel* model = info->model;
	looks->items = info->light_look_count ? calloc(info->light_look_count, sizeof *looks->items) : NULL;
	for (uint32_t i = 0; looks->items && i < info->light_look_count; i++) {
		const uint32_t number = info->light_looks[i];
		if (number == 0 || number >= model->light_look_count) {
			continue;
		}
		const AeronFlightLightLook* source = &model->light_looks[number];
		LoadedLook* look = &looks->items[looks->count];
		AeronFlightEmissiveLight light;
		char label[256], detail[192];
		snprintf(label, sizeof label, "%s.look%u", name, number);
		if (Aeron_FlightEmissiveLightRead(source->block, source->block_size, &model->render,
										  model->component_count, &light, detail,
										  sizeof detail) != AERON_FLIGHT_EMISSIVE_LIGHT_OK) {
			Aeron_LogWarn("aeron.scene", "%s: the lightmap can't be read (%s); another one is used", label,
						  detail);
			continue;
		}
		if (!(light.flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC)) {
			Aeron_LogWarn("aeron.scene", "%s: the lightmap isn't a ship's; another one is used", label);
		} else if (!Aeron_FlightModelLightLevels(&model->render, &light, &look->render)) {
			Aeron_LogWarn("aeron.scene", "%s: out of memory for the lightmap; another one is used", label);
		} else {
			look->source = source;
			look->light = AeronEmissiveLightSet_Create(cmd, &look->render, &light, label, geometry);
			if (look->light) {
				looks->count++;
			} else {
				free(look->render.lod_indices);
			}
		}
		Aeron_FlightEmissiveLightFree(&light);
	}
}

static void free_loaded_looks(LoadedLooks* looks) {
	for (uint32_t i = 0; i < looks->count; i++) {
		AeronEmissiveLightSet_Destroy(looks->items[i].light);
		free(looks->items[i].render.lod_indices);
	}
	free(looks->items);
}

/* Call this once the mesh has uploaded the indices. */
static void free_light_indices(AeronEmissiveLightSet* light) {
	free(light->indices);
	free(light->level_indices);
	light->indices = NULL;
	light->level_indices = NULL;
}

/* Builds the mesh of each loaded look, once `s` is finished. Each mesh takes
 * its look's light. A look that fails is left out, with a warning. */
static void build_looks(AeronCommandBuffer* cmd, AeronSceneMesh* s, const AeronFlightModel* model,
						const AeronSceneMeshVariants* set, LoadedLooks* loaded, const char* name,
						const uint32_t* shadow_map) {
	const uint32_t capacity = loaded->count + 1;
	const uint32_t components = s->component_count;
	const uint32_t rows = s->variant_rows;
	if (!loaded->count) {
		return;
	}
	s->looks = malloc(capacity * sizeof *s->looks);
	s->look_targets = malloc(capacity * sizeof *s->look_targets);
	s->component_areas = malloc(components * sizeof *s->component_areas);
	s->look_variants = malloc((rows ? rows : 1) * sizeof *s->look_variants);
	if (!s->looks || !s->look_targets || !s->component_areas || !s->look_variants) {
		Aeron_LogWarn("aeron.scene", "%s: out of memory for its looks; it uses its default lightmap", name);
		return;
	}
	Aeron_FlightComponentAreas(&model->render, s->component_areas, components);
	s->looks[0] = s;
	s->look_targets[0] = model->light_looks[0].look;
	for (uint32_t row = 0; row < rows; row++) {
		s->look_variants[row] = set && row < set->count ? set->variants[row] : AERON_GLTF_NO_VARIANT;
	}
	s->look_count = 1;
	for (uint32_t i = 0; i < loaded->count; i++) {
		LoadedLook* look = &loaded->items[i];
		char label[256], buffer_name[512];
		snprintf(label, sizeof label, "%s.look%u", name, (uint32_t)(look->source - model->light_looks));
		snprintf(buffer_name, sizeof buffer_name, "%s.indices", label);
		const uint32_t bytes = s->index_count * (uint32_t)sizeof(uint32_t);
		AeronBuffer* ibo =
			Aeron_CreateBuffer(&(AeronBufferDesc) { .usage = AERON_BUFFER_USAGE_INDEX, .size = bytes });
		const AeronBufferUploadDesc upload = { .buffer = ibo, .data = look->light->indices, .size = bytes };
		AeronSceneMesh* mesh = ibo ? malloc(sizeof *mesh) : NULL;
		if (!mesh || !Aeron_UploadBufferBatchCmd(cmd, &upload, 1)) {
			Aeron_LogWarn("aeron.scene", "%s: the lightmap failed to load; another one is used", label);
			Aeron_DestroyBuffer(ibo);
			free(mesh);
			continue;
		}
		Aeron_GpuDebugNameBuffer(ibo, buffer_name);
		*mesh = *s;
		mesh->ibo = ibo;
		mesh->emissive_light = look->light;
		look->light = NULL;
		mesh->lod_count = 0;
		memset(mesh->lods, 0, sizeof mesh->lods);
		mesh->look_count = 0;
		mesh->looks = NULL;
		mesh->look_targets = NULL;
		mesh->component_areas = NULL;
		mesh->look_variants = NULL;
		build_lods(cmd, mesh, &look->render, label, shadow_map);
		free_light_indices(mesh->emissive_light);
		s->look_targets[s->look_count] = look->source->look;
		s->looks[s->look_count++] = mesh;
	}
}

const AeronSceneMesh* AeronScene_MeshForLook(const AeronSceneMesh* mesh, const uint32_t hidden[8],
											 uint32_t variant) {
	if (!mesh || mesh->look_count < 2) {
		return mesh;
	}
	/* The shaders also use the last row for a variant past the end. */
	const uint32_t rows = mesh->variant_rows;
	const uint32_t shown =
		rows ? mesh->look_variants[variant < rows ? variant : rows - 1u] : AERON_GLTF_NO_VARIANT;
	return mesh->looks[Aeron_FlightNearestLook(mesh->look_targets, mesh->look_count, mesh->component_areas,
											   mesh->component_count, hidden, shown)];
}

static AeronSceneMesh* mesh_create(AeronCommandBuffer* cmd, const AeronSceneMeshCreateInfo* info,
								   LoadedLooks* looks, AeronSceneMeshCreateStatus* status) {
	const AeronFlightModel* flight_model = info->model;
	const AeronSceneMeshVariants* set = info->variants;
	if (status) {
		*status = AERON_SCENE_MESH_CREATE_RESOURCE_FAILURE;
	}
	if (!cmd || !flight_model) {
		return NULL;
	}
	const AeronGltfModel* model = &flight_model->render;
	const char* name = info->debug_name ? info->debug_name : "<mesh>";
	const AeronSceneMeshVariants own_markings = { model->markings, model->markings_count };
	if (!set && model->markings_count)
		set = &own_markings;
	if (set) {
		bool valid = set->variants && set->count > 0;
		for (uint32_t index = 0; valid && index < set->count; ++index)
			valid =
				set->variants[index] == AERON_GLTF_NO_VARIANT || set->variants[index] < model->variant_count;
		if (!valid) {
			Aeron_LogError("aeron.scene", "%s: invalid variant choice", name);
			if (status) {
				*status = AERON_SCENE_MESH_CREATE_INVALID_SOURCE;
			}
			return NULL;
		}
	}
	/* Base-colour core layers, known once that atlas is open. */
	/* Core layers of each channel, known once its atlas is open. */
	uint32_t core_layers[AERON_GLTF_CHANNEL_COUNT] = { 0 };
	if (model->mask_index_offset != model->opaque_index_count ||
		model->mask_index_offset > model->index_count ||
		model->mask_index_count > model->index_count - model->mask_index_offset ||
		model->blend_index_offset != model->mask_index_offset + model->mask_index_count ||
		model->blend_index_offset > model->index_count ||
		model->blend_index_count != model->index_count - model->blend_index_offset ||
		model->opaque_index_count % 3u != 0u || model->mask_index_offset % 3u != 0u ||
		model->mask_index_count % 3u != 0u || model->blend_index_offset % 3u != 0u ||
		model->blend_index_count % 3u != 0u || model->opaque_screen_index_count > model->opaque_index_count ||
		model->mask_screen_index_count > model->mask_index_count ||
		model->blend_screen_index_count > model->blend_index_count ||
		model->opaque_screen_index_count % 3u != 0u || model->mask_screen_index_count % 3u != 0u ||
		model->blend_screen_index_count % 3u != 0u) {
		Aeron_LogError("aeron.scene", "%s: invalid opaque/mask/blend index ranges", name);
		if (status) {
			*status = AERON_SCENE_MESH_CREATE_INVALID_SOURCE;
		}
		return NULL;
	}
	Ktx2* channel_payloads[AERON_GLTF_CHANNEL_COUNT] = { 0 };
	for (int c = 0; c < AERON_GLTF_CHANNEL_COUNT; ++c) {
		const AeronGltfChannelKtx2* blob = &model->channels[c];
		/* A channel no material samples has no atlas; the renderer binds a
		 * white texture in its place. */
		if (!blob->data || blob->size == 0) {
			continue;
		}
		char label[96];
		snprintf(label, sizeof label, "%s.%s", name, channel_name(c));
		Ktx2OpenStatus open_status;
		channel_payloads[c] = ktx2_open_mem_status(blob->data, blob->size, label, &open_status);
		if (!channel_payloads[c]) {
			if (status) {
				*status = open_status == KTX2_OPEN_RESOURCE_FAILURE ? AERON_SCENE_MESH_CREATE_RESOURCE_FAILURE
																	: AERON_SCENE_MESH_CREATE_INVALID_SOURCE;
			}
			close_channel_payloads(channel_payloads);
			return NULL;
		}
		/* Every binding must name an existing layer of its atlas, after the
		 * variant groups' remapping. */
		uint32_t layers =
			ktx2_layer_count(channel_payloads[c]) > 0 ? (uint32_t)ktx2_layer_count(channel_payloads[c]) : 1u;
		core_layers[c] = layers;
		for (uint32_t g = 0; g < model->group_count; ++g)
			layers += model->groups[g].channel == (uint32_t)c && group_loaded(model, set, g)
						  ? model->groups[g].layers
						  : 0u;
		for (uint32_t index = 0; index < model->material_count; ++index) {
			const uint32_t page = model->group_count ? channel_layer(model, set, c, core_layers[c],
																	 model->materials[index].atlas_page[c])
													 : model->materials[index].atlas_page[c];
			if (page >= layers) {
				Aeron_LogError("aeron.scene", "%s: material %u samples %s atlas page %u of %u", name, index,
							   channel_name(c), model->materials[index].atlas_page[c], layers);
				if (status) {
					*status = AERON_SCENE_MESH_CREATE_INVALID_SOURCE;
				}
				close_channel_payloads(channel_payloads);
				return NULL;
			}
		}
	}

	AeronSceneMesh* s = (AeronSceneMesh*)calloc(1, sizeof *s);
	AeronPbrMaterialEntry* material_entries = NULL;
	uint32_t* variant_values = NULL;
	uint32_t* tag_group_values = NULL;
	uint32_t material_bytes = 0;
	uint32_t variant_bytes = 0;
	uint32_t vbo_bytes = 0;
	uint32_t ibo_bytes = 0;
	if (!s) {
		close_channel_payloads(channel_payloads);
		return NULL;
	}

	/* ---- Merged VBO / IBO upload ---- */
	/* With an emissive light, the GPU's vertices and indices come from its
	 * set, and are uploaded here. Otherwise they are the model's, uploaded
	 * with the materials below. */
	bool geometry_uploaded = false;
	if (model->vertex_count > 0 && model->index_count > 0) {
		AeronEmissiveLightGeometry lit = { 0 };
		if (flight_model->emissive_light) {
			s->emissive_light =
				AeronEmissiveLightSet_Create(cmd, model, flight_model->emissive_light, name, &lit);
			if (s->emissive_light) {
				load_looks(cmd, info, name, &lit, looks);
			} else {
				AeronEmissiveLightGeometry_Free(&lit);
			}
		}
		/* The levels' added vertices follow level 0's in the same buffer,
		 * then the emissive light's copies. */
		const uint64_t gpu_vertices =
			lit.vertices ? lit.vertex_count : (uint64_t)model->vertex_count + model->lod_vertex_count;
		if (gpu_vertices > UINT32_MAX / (uint32_t)sizeof(AeronGltfVertex) ||
			model->index_count > UINT32_MAX / (uint32_t)sizeof(uint32_t)) {
			Aeron_LogError("aeron.scene", "%s: geometry exceeds 4 GiB buffer limits", name);
			AeronEmissiveLightGeometry_Free(&lit);
			close_channel_payloads(channel_payloads);
			AeronScene_MeshDestroy(s);
			return NULL;
		}
		vbo_bytes = (uint32_t)gpu_vertices * (uint32_t)sizeof(AeronGltfVertex);
		ibo_bytes = model->index_count * (uint32_t)sizeof(uint32_t);
		s->vbo =
			Aeron_CreateBuffer(&(AeronBufferDesc) { .usage = AERON_BUFFER_USAGE_VERTEX, .size = vbo_bytes });
		s->ibo =
			Aeron_CreateBuffer(&(AeronBufferDesc) { .usage = AERON_BUFFER_USAGE_INDEX, .size = ibo_bytes });
		if (s->vbo && s->ibo) {
			char buffer_name[512];
			snprintf(buffer_name, sizeof buffer_name, "%s.vertices", name);
			Aeron_GpuDebugNameBuffer(s->vbo, buffer_name);
			snprintf(buffer_name, sizeof buffer_name, "%s.indices", name);
			Aeron_GpuDebugNameBuffer(s->ibo, buffer_name);
		}
		if (s->vbo && s->ibo && lit.vertices) {
			const AeronBufferUploadDesc uploads[2] = {
				{ .buffer = s->vbo, .data = lit.vertices, .size = vbo_bytes },
				{ .buffer = s->ibo, .data = s->emissive_light->indices, .size = ibo_bytes },
			};
			geometry_uploaded = Aeron_UploadBufferBatchCmd(cmd, uploads, 2) != 0;
			if (!geometry_uploaded) {
				Aeron_LogError("aeron.scene", "%s: geometry upload failed", name);
				AeronEmissiveLightGeometry_Free(&lit);
				close_channel_payloads(channel_payloads);
				AeronScene_MeshDestroy(s);
				return NULL;
			}
		}
		AeronEmissiveLightGeometry_Free(&lit);
		if (!s->vbo || !s->ibo) {
			Aeron_LogError("aeron.scene", "%s: geometry buffer creation failed", name);
			close_channel_payloads(channel_payloads);
			AeronScene_MeshDestroy(s);
			return NULL;
		}
		s->vertex_count = model->vertex_count;
		s->index_count = model->index_count;
		s->opaque_index_count = model->opaque_index_count;
		s->mask_index_offset = model->mask_index_offset;
		s->mask_index_count = model->mask_index_count;
		s->blend_index_offset = model->blend_index_offset;
		s->blend_index_count = model->blend_index_count;
		s->opaque_screen_index_count = model->opaque_screen_index_count;
		s->mask_screen_index_count = model->mask_screen_index_count;
		s->blend_screen_index_count = model->blend_screen_index_count;

		s->cpu_vertices =
			(AeronSceneMeshCpuVertex*)malloc((size_t)model->vertex_count * sizeof *s->cpu_vertices);
		s->cpu_indices = (uint32_t*)malloc((size_t)model->index_count * sizeof *s->cpu_indices);
		if (!s->cpu_vertices || !s->cpu_indices) {
			Aeron_LogError("aeron.scene", "%s: retained geometry allocation failed", name);
			close_channel_payloads(channel_payloads);
			AeronScene_MeshDestroy(s);
			return NULL;
		}
		for (uint32_t vertex_index = 0; vertex_index < model->vertex_count; vertex_index++) {
			const AeronGltfVertex* source_vertex = &model->vertices[vertex_index];
			AeronSceneMeshCpuVertex* retained_vertex = &s->cpu_vertices[vertex_index];
			memcpy(retained_vertex->pos, source_vertex->pos, sizeof retained_vertex->pos);
			memcpy(retained_vertex->normal, source_vertex->normal, sizeof retained_vertex->normal);
			retained_vertex->component = source_vertex->component;
		}
		memcpy(s->cpu_indices, model->indices, (size_t)model->index_count * sizeof *s->cpu_indices);
		if (model->button_count > 0 && !retain_pick_data(s, model, set)) {
			Aeron_LogError("aeron.scene", "%s: retained button data allocation failed", name);
			close_channel_payloads(channel_payloads);
			AeronScene_MeshDestroy(s);
			return NULL;
		}
		if (flight_model->render_bvh) {
			s->render_bvh = AeronFaceBvh_Clone(flight_model->render_bvh);
			if (!s->render_bvh) {
				Aeron_LogError("aeron.scene", "%s: render BVH copy failed", name);
				close_channel_payloads(channel_payloads);
				AeronScene_MeshDestroy(s);
				return NULL;
			}
		}
	}

	/* ---- Engine glows (owned copy; XWA OPTs) ---- */
	if (flight_model->engine_glow_count > 0 && flight_model->engine_glows) {
		s->engine_glows =
			(AeronFlightEngineGlow*)malloc(flight_model->engine_glow_count * sizeof *s->engine_glows);
		if (!s->engine_glows) {
			Aeron_LogError("aeron.scene", "%s: engine-glow allocation failed", name);
			close_channel_payloads(channel_payloads);
			AeronScene_MeshDestroy(s);
			return NULL;
		}
		memcpy(s->engine_glows, flight_model->engine_glows,
			   flight_model->engine_glow_count * sizeof *s->engine_glows);
		s->engine_glow_count = flight_model->engine_glow_count;
	}

	/* ---- Point lights (owned copy) ---- */
	if (flight_model->light_count > 0 && flight_model->lights) {
		s->lights = (AeronFlightLight*)malloc(flight_model->light_count * sizeof *s->lights);
		if (!s->lights) {
			Aeron_LogError("aeron.scene", "%s: light allocation failed", name);
			close_channel_payloads(channel_payloads);
			AeronScene_MeshDestroy(s);
			return NULL;
		}
		memcpy(s->lights, flight_model->lights, flight_model->light_count * sizeof *s->lights);
		s->light_count = flight_model->light_count;
		if (!mesh_light_variants(s, set)) {
			Aeron_LogError("aeron.scene", "%s: light allocation failed", name);
			close_channel_payloads(channel_payloads);
			AeronScene_MeshDestroy(s);
			return NULL;
		}
	}

	/* ---- Controls (owned copy) ---- */
	if (flight_model->control_count > 0 && flight_model->controls) {
		s->controls = (AeronFlightControl*)malloc(flight_model->control_count * sizeof *s->controls);
		if (!s->controls) {
			Aeron_LogError("aeron.scene", "%s: control allocation failed", name);
			close_channel_payloads(channel_payloads);
			AeronScene_MeshDestroy(s);
			return NULL;
		}
		memcpy(s->controls, flight_model->controls, flight_model->control_count * sizeof *s->controls);
		s->control_count = flight_model->control_count;
	}

	/* ---- Probes ----
	 * Without a probe set (for example when the device cannot sample it),
	 * the scene's environment lights the model. */
	s->has_reflection_plane = flight_model->has_reflection_plane;
	s->reflection_plane = flight_model->reflection_plane;
	if (flight_model->probes) {
		s->probes = AeronProbeSet_Create(
			cmd, flight_model->probes,
			flight_model->has_reflection_plane ? &flight_model->reflection_plane : NULL, name);
	}

	/* ---- Channel atlases (KTX2 blobs from the GLB BIN chunk) ----
	 * A channel without one is sampled by no material. A malformed atlas
	 * was rejected before GPU work began. */
	for (int c = 0; c < AERON_GLTF_CHANNEL_COUNT; c++) {
		if (!channel_payloads[c]) {
			continue;
		}
		char label[96];
		snprintf(label, sizeof label, "%s.%s", name, channel_name(c));
		bool channel_grouped = false;
		for (uint32_t g = 0; set && g < model->group_count; ++g)
			channel_grouped |= model->groups[g].channel == (uint32_t)c;
		if (channel_grouped) {
			s->atlas[c] = upload_channel_groups(cmd, model, set, c, channel_payloads[c], label);
		} else {
			s->atlas[c] = Aeron_ImageUploadKtx2Array(cmd, channel_payloads[c], label);
		}
		ktx2_close(channel_payloads[c]);
		channel_payloads[c] = NULL;
		if (!s->atlas[c]) {
			Aeron_LogError("aeron.scene", "%s: %s atlas upload failed", name, channel_name(c));
			close_channel_payloads(channel_payloads);
			AeronScene_MeshDestroy(s);
			return NULL;
		}
	}

	/* ---- Immutable material and variant storage ---- */
	s->variant_rows = variant_index_count(model, set);
	s->variant_count = model->variant_count > 0 ? s->variant_rows : 0u;
	s->total_prim_count = model->total_prim_count;
	s->all_materials_single_sided = true;
	for (uint32_t index = 0; index < model->material_count; ++index) {
		if (model->materials[index].double_sided) {
			s->all_materials_single_sided = false;
			break;
		}
	}
	char material_name[512];
	char variant_name[512];
	char tag_group_name[512];
	char screen_name[512];
	char anim_name[512];
	AeronPbrScreenRect* screen_rects = NULL;
	uint32_t screen_bytes = 0;
	AnimRecords anim_records = { 0 };
	uint32_t (*anim)[4] = NULL;
	snprintf(material_name, sizeof material_name, "%s.materials", name);
	snprintf(variant_name, sizeof variant_name, "%s.material_variants", name);
	snprintf(tag_group_name, sizeof tag_group_name, "%s.tag_groups", name);
	snprintf(screen_name, sizeof screen_name, "%s.screen_rects", name);
	snprintf(anim_name, sizeof anim_name, "%s.material_anim", name);
	s->effect_atlas = info->effect_atlas;
	/* Energy effects tile by the model's largest extent. */
	const float extent = fmaxf(flight_model->bounds.max.x - flight_model->bounds.min.x,
							   fmaxf(flight_model->bounds.max.y - flight_model->bounds.min.y,
									 flight_model->bounds.max.z - flight_model->bounds.min.z));
	/* The emissive light needs the animation record of each flipbook
	 * frame. */
	uint32_t* frame_records = NULL;
	if (s->emissive_light) {
		frame_records = (uint32_t*)malloc((model->flipbook_frame_count + 1u) * sizeof *frame_records);
		for (uint32_t f = 0; frame_records && f < model->flipbook_frame_count; ++f)
			frame_records[f] = AERON_FLIGHT_EMISSIVE_LIGHT_NONE;
	}
	int built = (!s->emissive_light || frame_records) &&
				build_anim_records(s, cmd, model, info->effect_data, extent > 0.0f ? extent : 1.0f, name,
								   &anim_records, &anim, frame_records);
	if (built && anim_records.count > 1) {
		s->anim_buffer = Aeron_CreateBuffer(&(AeronBufferDesc) {
			.size = anim_records.count * (uint32_t)sizeof *anim_records.items,
			.usage = mesh_storage_usage(s),
			.debug_name = anim_name,
		});
		built = s->anim_buffer != NULL;
	}
	if (!built ||
		!build_material_storage(s, model, set, core_layers, (const uint32_t (*)[4])anim, material_name,
								&material_entries, &material_bytes) ||
		!build_variant_storage(s, model, set, variant_name, tag_group_name, &variant_values,
							   &tag_group_values, &variant_bytes) ||
		!build_screen_storage(s, model, screen_name, &screen_rects, &screen_bytes)) {
		free(material_entries);
		free(variant_values);
		free(tag_group_values);
		free(screen_rects);
		free(anim_records.items);
		free(anim);
		free(frame_records);
		Aeron_LogError("aeron.scene", "%s: material storage build failed", name);
		AeronScene_MeshDestroy(s);
		return NULL;
	}
	free(anim);
	AeronBufferUploadDesc buffer_uploads[7];
	uint32_t buffer_upload_count = 0;
	if (s->vbo && !geometry_uploaded) {
		buffer_uploads[buffer_upload_count++] =
			(AeronBufferUploadDesc) { .buffer = s->vbo, .data = model->vertices, .size = vbo_bytes };
		buffer_uploads[buffer_upload_count++] =
			(AeronBufferUploadDesc) { .buffer = s->ibo, .data = model->indices, .size = ibo_bytes };
	}
	buffer_uploads[buffer_upload_count++] = (AeronBufferUploadDesc) { .buffer = s->material_buffer,
																	  .data = material_entries,
																	  .size = material_bytes };
	buffer_uploads[buffer_upload_count++] = (AeronBufferUploadDesc) { .buffer = s->variant_buffer,
																	  .data = variant_values,
																	  .size = variant_bytes };
	buffer_uploads[buffer_upload_count++] = (AeronBufferUploadDesc) { .buffer = s->tag_group_buffer,
																	  .data = tag_group_values,
																	  .size = variant_bytes };
	if (s->screen_rect_buffer) {
		buffer_uploads[buffer_upload_count++] = (AeronBufferUploadDesc) { .buffer = s->screen_rect_buffer,
																		  .data = screen_rects,
																		  .size = screen_bytes };
	}
	if (s->anim_buffer) {
		buffer_uploads[buffer_upload_count++] =
			(AeronBufferUploadDesc) { .buffer = s->anim_buffer,
									  .data = anim_records.items,
									  .size = anim_records.count * (uint32_t)sizeof *anim_records.items };
	}
	const int buffers_uploaded = Aeron_UploadBufferBatchCmd(cmd, buffer_uploads, buffer_upload_count);
	free(material_entries);
	free(variant_values);
	free(tag_group_values);
	free(screen_rects);
	free(anim_records.items);
	if (!buffers_uploaded) {
		Aeron_LogError("aeron.scene", "%s: geometry/material batch upload failed", name);
		free(frame_records);
		AeronScene_MeshDestroy(s);
		return NULL;
	}
	/* Without its tables, the set can't give light. The GPU vertices keep
	 * their copies, which draw the same without the set. */
	if (s->emissive_light && !AeronEmissiveLightSet_SetFrameRecords(
								 s->emissive_light, cmd, flight_model->emissive_light, frame_records,
								 s->anim_buffer ? anim_records.count : 0u, name)) {
		AeronEmissiveLightSet_Destroy(s->emissive_light);
		s->emissive_light = NULL;
	}
	free(frame_records);

	/* ---- Articulation + bounds ---- */
	s->component_count = flight_model->component_count < AERON_MAX_MESH_COMPONENTS
							 ? flight_model->component_count
							 : AERON_MAX_MESH_COMPONENTS;
	/* A model without components is one component that covers the whole
	 * model and doesn't rotate. */
	AeronFlightComponent whole_model = { .bounds = flight_model->bounds };
	if (s->component_count == 0) {
		s->component_count = 1;
	}
	for (uint32_t i = 0; i < s->component_count; ++i) {
		const AeronFlightComponent* component =
			flight_model->component_count ? &flight_model->components[i] : &whole_model;
		AeronMeshRot* rotation = &s->component_rot[i];
		rotation->mesh_type = (uint8_t)component->mesh_type;
		if (component->has_rotation) {
			rotation->has_rotation = 1;
			rotation->pivot[0] = component->rotation.pivot.x;
			rotation->pivot[1] = component->rotation.pivot.y;
			rotation->pivot[2] = component->rotation.pivot.z;
			rotation->axis[0] = component->rotation.rotation_axis.x;
			rotation->axis[1] = component->rotation.rotation_axis.y;
			rotation->axis[2] = component->rotation.rotation_axis.z;
		}
		s->component_bound_min[i][0] = component->bounds.min.x;
		s->component_bound_min[i][1] = component->bounds.min.y;
		s->component_bound_min[i][2] = component->bounds.min.z;
		s->component_bound_max[i][0] = component->bounds.max.x;
		s->component_bound_max[i][1] = component->bounds.max.y;
		s->component_bound_max[i][2] = component->bounds.max.z;
		for (int k = 0; k < 3; k++) {
			s->component_bound_center[i][k] =
				0.5f * (s->component_bound_min[i][k] + s->component_bound_max[i][k]);
			s->component_bound_half[i][k] =
				0.5f * (s->component_bound_max[i][k] - s->component_bound_min[i][k]);
		}
	}
	for (uint32_t i = 0; i < s->component_count; i++) {
		if (s->component_rot[i].has_rotation) {
			s->has_any_rotation = true;
			break;
		}
	}
	/* The loader keeps the components and controls within the table. */
	s->row_count = s->component_count + s->control_count;
	for (uint32_t k = 0; k < s->control_count; ++k) {
		const AeronFlightControl* control = &s->controls[k];
		const uint32_t row = s->component_count + k;
		const AeronFlightBounds point = { control->pivot, control->pivot };
		const AeronFlightBounds* box = control->has_bounds ? &control->bounds : &point;
		const float lo[3] = { box->min.x, box->min.y, box->min.z };
		const float hi[3] = { box->max.x, box->max.y, box->max.z };
		for (int axis = 0; axis < 3; axis++) {
			s->component_bound_min[row][axis] = lo[axis];
			s->component_bound_max[row][axis] = hi[axis];
			s->component_bound_center[row][axis] = 0.5f * (lo[axis] + hi[axis]);
			s->component_bound_half[row][axis] = 0.5f * (hi[axis] - lo[axis]);
		}
	}
	s->bound_min[0] = flight_model->bounds.min.x;
	s->bound_min[1] = flight_model->bounds.min.y;
	s->bound_min[2] = flight_model->bounds.min.z;
	s->bound_max[0] = flight_model->bounds.max.x;
	s->bound_max[1] = flight_model->bounds.max.y;
	s->bound_max[2] = flight_model->bounds.max.z;
	/* Last, so that the levels copy the finished mesh. */
	uint32_t* shadow_map = s->vbo ? shadow_vertex_map(model) : NULL;
	if (s->vbo) {
		char buffer_name[512];
		snprintf(buffer_name, sizeof buffer_name, "%s.shadow_indices", name);
		s->shadow_ibo = shadow_indices(cmd, shadow_map, (size_t)model->vertex_count + model->lod_vertex_count,
									   model->indices, s->opaque_index_count, buffer_name);
	}
	build_lods(cmd, s, model, name, shadow_map);
	if (s->emissive_light) {
		build_looks(cmd, s, flight_model, set, looks, name, shadow_map);
		free_light_indices(s->emissive_light);
	}
	free(shadow_map);
	if (status) {
		*status = AERON_SCENE_MESH_CREATE_SUCCESS;
	}
	return s;
}

AeronSceneMesh* AeronScene_MeshCreateEx(AeronCommandBuffer* cmd, const AeronSceneMeshCreateInfo* info,
										AeronSceneMeshCreateStatus* status) {
	if (!info) {
		if (status)
			*status = AERON_SCENE_MESH_CREATE_RESOURCE_FAILURE;
		return NULL;
	}
	LoadedLooks looks = { 0 };
	AeronSceneMesh* mesh = mesh_create(cmd, info, &looks, status);
	free_loaded_looks(&looks);
	return mesh;
}

AeronSceneMesh* AeronScene_MeshCreateWithVariants(AeronCommandBuffer* cmd, const AeronFlightModel* model,
												  const char* debug_name,
												  const AeronSceneMeshVariants* variants,
												  AeronSceneMeshCreateStatus* status) {
	return AeronScene_MeshCreateEx(
		cmd, &(AeronSceneMeshCreateInfo) { .model = model, .debug_name = debug_name, .variants = variants },
		status);
}

AeronSceneMesh* AeronScene_MeshCreate(AeronCommandBuffer* cmd, const AeronFlightModel* model,
									  const char* debug_name, AeronSceneMeshCreateStatus* status) {
	return AeronScene_MeshCreateWithVariants(cmd, model, debug_name, NULL, status);
}
