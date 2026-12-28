#include "light_inputs.h"

#include "cooked_glb.h"
#include "effect_library_texels.h"
#include "emissive_light_bake.h"
#include "emissive_light_emitters.h"
#include "emissive_light_model.h"
#include "flight_data.h"
#include "interior.h"
#include "interior_light.h"
#include "light_block.h"
#include "ship_light_file.h"

#include "aeron/asset/flight_emissive_light.h"
#include "aeron/asset/flight_model.h"
#include "aeron/scene/ktx2_reader.h"
#include "tool_log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XXH_INLINE_ALL
#include "xxhash.h"

#define LOG_PREFIX "[aeron_gltf_cook] light inputs: "
#define COMPONENTS 256

/* The bakes don't read the normal maps. */
static const uint32_t k_channels[] = { AERON_GLTF_CHANNEL_BASE_COLOR, AERON_GLTF_CHANNEL_METALLIC_ROUGHNESS,
									   AERON_GLTF_CHANNEL_EMISSIVE };

enum { CHANNELS = sizeof k_channels / sizeof *k_channels };

/* These numbers are part of the keys, so don't reorder them. */
typedef enum LightBake { BAKE_EMISSIVE, BAKE_INTERIOR, BAKE_SHIP } LightBake;

/* An atlas holds the core pages of a channel, or the pages of a variant
 * group. */
typedef struct Atlas {
	/* This is NULL when the image can't be read. */
	Ktx2* pages;
	uint32_t channel;
	/* The materials number the pages of a channel across all its atlases.
	 * This atlas starts at page `first`. */
	uint32_t first;
} Atlas;

struct LightInputs {
	/* Only the JSON of this copy is used. */
	Glb glb;
	int root;
	int component_count;
	AeronFlightModel model;
	/* This is true when another tool, such as Blender, made the probes. */
	bool other_probes;
	EffectTexels* effects;
	/* open_atlases fills this when a material needs it. */
	Atlas* atlases;
	uint32_t atlas_count;
	LightInputsPart part;
	void* user;
};

typedef struct LookMaterials {
	/* The bake uses the materials of this column of prim_variant_material. */
	uint32_t column;
	/* The bake multiplies the light of each material by its scale. When this
	 * is NULL, all the scales are 1. */
	const float* scales;
	/* This is true when the bake writes tag group numbers in its light block. */
	bool tag_groups;
} LookMaterials;

/* A key is the hash of the hashes of its parts. */
typedef struct Key {
	XXH3_state_t state;
	XXH3_state_t part;
	LightInputs* inputs;
} Key;

static void put(Key* key, const void* bytes, size_t size) { XXH3_128bits_update(&key->part, bytes, size); }

static void put_u32(Key* key, uint32_t value) { put(key, &value, sizeof value); }

static void put_text(Key* key, const char* text) { put(key, text, strlen(text) + 1); }

/* All the values that are added between begin_part and end_part form one
 * part. */
static void begin_part(Key* key) { XXH3_128bits_reset(&key->part); }

static void end_part(Key* key, const char* name) {
	const XXH128_hash_t digest = XXH3_128bits_digest(&key->part);
	const uint64_t hash[2] = { digest.low64, digest.high64 };
	XXH3_128bits_update(&key->state, hash, sizeof hash);
	if (key->inputs->part)
		key->inputs->part(key->inputs->user, name, hash);
}

/* Starts a key and adds the settings that all the bakes have. The caller then
 * adds the settings of its own bake, and calls end_part. */
static void begin_key(Key* key, LightInputs* inputs, LightBake bake, uint32_t bake_version,
					  const uint64_t denoiser_hash[2], const AeronEmissiveLightSamples* samples) {
	XXH3_128bits_reset(&key->state);
	key->inputs = inputs;
	begin_part(key);
	put_u32(key, LIGHT_KEY_VERSION);
	put_u32(key, (uint32_t)bake);
	put_u32(key, bake_version);
	put_u32(key, AERON_FLIGHT_EMISSIVE_LIGHT_VERSION);
	put(key, denoiser_hash, 2 * sizeof *denoiser_hash);
	/* Hash the real counts instead of 0, so that a new default changes the
	 * key. */
	put_u32(key, samples && samples->samples ? samples->samples : EMISSIVE_LIGHT_SAMPLES);
	put_u32(key, samples && samples->hot_samples ? samples->hot_samples : EMISSIVE_LIGHT_HOT_SAMPLES);
}

static void end_key(Key* key, uint64_t hash[2]) {
	const XXH128_hash_t digest = XXH3_128bits_digest(&key->state);
	hash[0] = digest.low64;
	hash[1] = digest.high64;
}

/* Returns the material of a level-0 triangle in column `column` of
 * prim_variant_material, or AERON_GLTF_NO_MATERIAL. */
static uint32_t triangle_material(const AeronGltfModel* render, uint32_t triangle, uint32_t column) {
	const uint32_t prim = emissive_corner(render, triangle, 0)->prim_id;
	if (prim >= render->total_prim_count || !render->prim_variant_material)
		return AERON_GLTF_NO_MATERIAL;
	const uint32_t material = render->prim_variant_material[(size_t)prim * render->variant_columns + column];
	return material < render->material_count ? material : AERON_GLTF_NO_MATERIAL;
}

/* Hashes the triangles of level 0, and marks their materials in `used`. It
 * hashes the values of each corner instead of the index buffer, so the key
 * doesn't change when equal vertices are merged differently. */
static void hash_geometry(Key* key, const AeronFlightModel* model, uint32_t column, uint8_t* used) {
	typedef struct Triangle {
		/* A corner has a position, a normal and a UV. */
		float corners[3][8];
		/* `row` and `component` are different for the mesh of a control. */
		uint32_t row, component, material;
	} Triangle;

	const AeronGltfModel* render = &model->render;
	const uint32_t ranges[] = { render->index_count,
								render->opaque_index_count,
								render->mask_index_offset,
								render->mask_index_count,
								render->blend_index_offset,
								render->blend_index_count,
								render->opaque_screen_index_count,
								render->mask_screen_index_count,
								render->blend_screen_index_count,
								model->has_lod_data };
	begin_part(key);
	put(key, ranges, sizeof ranges);
	for (uint32_t t = 0; t < render->index_count / 3; ++t) {
		Triangle triangle;
		for (uint32_t c = 0; c < 3; ++c) {
			const AeronGltfVertex* corner = emissive_corner(render, t, c);
			memcpy(&triangle.corners[c][0], corner->pos, sizeof corner->pos);
			memcpy(&triangle.corners[c][3], corner->normal, sizeof corner->normal);
			memcpy(&triangle.corners[c][6], corner->uv, sizeof corner->uv);
		}
		triangle.row = (uint32_t)emissive_corner(render, t, 0)->component;
		triangle.component = emissive_triangle_component(model, t);
		triangle.material = triangle_material(render, t, column);
		if (triangle.material != AERON_GLTF_NO_MATERIAL)
			used[triangle.material] = 1;
		put(key, &triangle, sizeof triangle);
	}
	end_part(key, "geometry");
}

/* The texture encoders and the texture restoration give different results on
 * different computers, so the keys can't contain the converted textures.
 * Instead, the converter computes a `lightSource` for each material from the
 * original texture (texture_light_source in xwau_gltf_material.c).
 *
 * A material has no `lightSource` when it has no texture, or when a player may
 * have edited it. Its key then contains the converted textures. The light of
 * an edited model is only baked and used on the player's computer. */

/* Opens the atlases on the first call. Returns false when out of memory. */
static bool open_atlases(LightInputs* in) {
	if (in->atlases)
		return true;
	const AeronGltfModel* render = &in->model.render;
	uint32_t next[AERON_GLTF_CHANNEL_COUNT] = { 0 };
	in->atlases = calloc((size_t)CHANNELS + render->group_count, sizeof *in->atlases);
	if (!in->atlases)
		return false;
	for (uint32_t i = 0; i < CHANNELS; ++i) {
		const uint32_t channel = k_channels[i];
		const AeronGltfChannelKtx2* image = &render->channels[channel];
		Ktx2* pages = image->size ? ktx2_open_mem(image->data, image->size, "atlas") : NULL;
		in->atlases[in->atlas_count++] = (Atlas) { pages, channel, 0 };
		if (pages)
			next[channel] = ktx2_layer_count(pages) > 0 ? (uint32_t)ktx2_layer_count(pages) : 1u;
	}
	/* The pages of a group come after the core pages and the pages of the
	 * earlier groups, as in model_texels_open. */
	for (uint32_t g = 0; g < render->group_count; ++g) {
		const AeronGltfVariantGroup* group = &render->groups[g];
		if (group->channel == AERON_GLTF_CHANNEL_NORMAL)
			continue;
		in->atlases[in->atlas_count++] =
			(Atlas) { ktx2_open_mem(group->ktx2.data, group->ktx2.size, "variant atlas"), group->channel,
					  next[group->channel] };
		next[group->channel] += group->layers;
	}
	return true;
}

/* Hashes the largest mip level of the material's texture in `channel`. It only
 * reads the material's rectangle, so the key doesn't change when the texture
 * moves in the atlas. */
static void hash_texture(Key* key, const LightInputs* in, const AeronGltfMaterial* m, uint32_t channel) {
	const float* transform = m->uv_xform[channel];
	const bool textured = transform[2] != 0.0f && transform[3] != 0.0f;
	const Atlas* atlas = NULL;
	for (uint32_t a = 0; textured && a < in->atlas_count; ++a)
		if (in->atlases[a].channel == channel && in->atlases[a].first <= m->atlas_page[channel])
			atlas = &in->atlases[a];
	const Ktx2Level level =
		atlas && atlas->pages ? ktx2_level_face(atlas->pages, 0, (int)(m->atlas_page[channel] - atlas->first))
							  : (Ktx2Level) { 0 };
	put_u32(key, textured);
	put_u32(key, level.data != NULL);
	if (!level.data)
		return;
	/* Treat an uncompressed texel as a block of 4 bytes. */
	int block[2] = { 1, 1 }, block_bytes = 4;
	if (ktx2_is_block_compressed(atlas->pages))
		ktx2_block_info(atlas->pages, &block[0], &block[1], &block_bytes);
	const int size[2] = { level.width, level.height };
	int first[2], end[2];
	for (int a = 0; a < 2; ++a) {
		const float from = fminf(transform[a], transform[a] + transform[2 + a]) * (float)size[a];
		const float to = fmaxf(transform[a], transform[a] + transform[2 + a]) * (float)size[a];
		const int blocks = (size[a] + block[a] - 1) / block[a];
		put_u32(key, (uint32_t)lroundf(to - from));
		first[a] = (int)lroundf(from) / block[a];
		end[a] = ((int)lroundf(to) + block[a] - 1) / block[a];
		first[a] = first[a] < 0 ? 0 : first[a];
		end[a] = end[a] > blocks ? blocks : end[a];
	}
	const size_t row = (size_t)((size[0] + block[0] - 1) / block[0]) * (size_t)block_bytes;
	for (int y = first[1]; y < end[1] && first[0] < end[0]; ++y)
		put(key, level.data + (size_t)y * row + (size_t)first[0] * (size_t)block_bytes,
			(size_t)(end[0] - first[0]) * (size_t)block_bytes);
}

/* Hashes the material's `lightSource`, or its converted textures when it has
 * none. `flight` is its AERON_flight_model object, or NULL. Returns false when
 * out of memory. */
static bool hash_emission(Key* key, LightInputs* in, const AeronGltfMaterial* m, const cJSON* flight,
						  const char* name) {
	const AeronFlightTagGroups* tags = &in->model.render.tag_groups;
	const cJSON* source = cJSON_GetObjectItemCaseSensitive(flight, "lightSource");
	begin_part(key);
	/* The bakes group emissive materials by tag. Materials with a
	 * `lightSource` don't need their tags in the key, because emissive
	 * materials with the same `lightSource` have the same tags. Screens do
	 * need them: their `lightSource` comes from the cover, but their tags come
	 * from the texture. Don't hash the tags of the other materials. A skin can
	 * add a tag to a material without emission, and this doesn't change the
	 * light. */
	for (uint32_t g = 0; g < tags->count && (!cJSON_IsString(source) || emissive_is_screen(m)); ++g)
		if (m->tag_groups & (1u << g))
			put_text(key, tags->names[g].name);
	if (cJSON_IsString(source)) {
		put_text(key, source->valuestring);
		end_part(key, name);
		return true;
	}
	const bool textured = m->uv_xform[AERON_GLTF_CHANNEL_BASE_COLOR][2] != 0.0f ||
						  m->uv_xform[AERON_GLTF_CHANNEL_METALLIC_ROUGHNESS][2] != 0.0f ||
						  m->uv_xform[AERON_GLTF_CHANNEL_EMISSIVE][2] != 0.0f;
	if (textured && !open_atlases(in))
		return false;
	put(key, m->emissive_factor, sizeof m->emissive_factor);
	put(key, &m->emissive_strength, sizeof m->emissive_strength);
	put(key, &m->metallic_factor, sizeof m->metallic_factor);
	put(key, &m->roughness_factor, sizeof m->roughness_factor);
	for (uint32_t i = 0; i < CHANNELS; ++i)
		hash_texture(key, in, m, k_channels[i]);
	end_part(key, name);
	return true;
}

/* Hashes the `lightSource` of a flipbook frame's image. When a player may have
 * changed the library, the image has no `lightSource`, and its texels are
 * hashed instead. Returns false when out of memory. */
static bool hash_frame_image(Key* key, const LightInputs* in, const AeronGltfFlipbook* book,
							 const char* frame) {
	const int part =
		book->layer == AERON_ANIM_LAYER_ILLUMINATION ? EFFECT_TEXELS_EMISSIVE : EFFECT_TEXELS_LAYER;
	const char* source = NULL;
	if (!effect_texels_light_source(in->effects, book->library, frame, &source))
		return false;
	put_text(key, source ? source : "");
	if (source)
		return true;
	EffectTexelsImage image;
	bool out_of_memory = false;
	/* The bakes ignore an emissive frame that has no layer part. */
	const bool present = effect_texels_find(in->effects, book->library, frame, &image, &out_of_memory) &&
						 image.pages[EFFECT_TEXELS_LAYER] && image.pages[part];
	put_u32(key, present);
	if (!present)
		return !out_of_memory;
	uint32_t page_size[2];
	decoded_pages_size(image.pages[part], &page_size[0], &page_size[1]);
	const float* rect = image.rect[part];
	const uint32_t width = (uint32_t)lroundf(rect[2] * (float)page_size[0]);
	const uint32_t height = (uint32_t)lroundf(rect[3] * (float)page_size[1]);
	put_u32(key, width);
	put_u32(key, height);
	for (uint32_t y = 0; y < height; ++y)
		for (uint32_t x = 0; x < width; ++x) {
			float texel[4];
			decoded_pages_texel(image.pages[part], image.page[part],
								rect[0] + ((float)x + 0.5f) / (float)page_size[0],
								rect[1] + ((float)y + 0.5f) / (float)page_size[1], texel);
			put(key, texel, sizeof texel);
		}
	return true;
}

static void hash_material(Key* key, const AeronGltfModel* render, uint32_t material,
						  const LookMaterials* look, const char* name) {
	const AeronGltfMaterial* m = &render->materials[material];
	const float scale = look->scales ? look->scales[material] : 1.0f;
	/* The screen's colours come from powf, which gives slightly different
	 * results on different computers. Round them so that the key is the same. */
	const float screen = emissive_is_screen(m) ? roundf(emissive_screen_peak(render, m) * 4096.0f) : 0.0f;
	begin_part(key);
	put_u32(key, material);
	put_u32(key, m->alpha_mode);
	put(key, &m->alpha_cutoff, sizeof m->alpha_cutoff);
	put_u32(key, m->double_sided != 0);
	put(key, m->base_color_factor, sizeof m->base_color_factor);
	put(key, &scale, sizeof scale);
	put(key, &screen, sizeof screen);
	end_part(key, name);
}

/* The bakes don't read the `mode` and `blendFrames` of a flipbook, so they
 * aren't hashed. Returns false when out of memory. */
static bool hash_flipbooks(Key* key, const LightInputs* in, const AeronGltfMaterial* m, const char* name) {
	const AeronGltfModel* render = &in->model.render;
	begin_part(key);
	for (uint32_t b = m->flipbook_first; b < m->flipbook_first + m->flipbook_count; ++b) {
		const AeronGltfFlipbook* book = &render->flipbooks[b];
		put_u32(key, book->layer);
		put_u32(key, book->state);
		put_u32(key, book->frame_count);
		put(key, &book->emissive_strength, sizeof book->emissive_strength);
		put(key, &book->unlit, sizeof book->unlit);
		put_text(key, book->library ? book->library : "");
		for (uint32_t f = book->frame_first; f < book->frame_first + book->frame_count; ++f) {
			const AeronGltfFlipbookFrame* frame = &render->flipbook_frames[f];
			put_text(key, frame->key ? frame->key : "");
			put(key, &frame->seconds, sizeof frame->seconds);
			put(key, &frame->strength, sizeof frame->strength);
			if (emissive_light_flipbook(book) && !hash_frame_image(key, in, book, frame->key))
				return false;
		}
	}
	end_part(key, name);
	return true;
}

/* Hashes the triangles, the materials that they use and the names of the
 * model's flipbook frames. Returns false when out of memory. */
static bool hash_surfaces(Key* key, const LookMaterials* look) {
	LightInputs* in = key->inputs;
	const AeronGltfModel* render = &in->model.render;
	const cJSON* materials = cJSON_GetObjectItemCaseSensitive(in->glb.json, "materials");
	uint8_t* used = calloc(render->material_count ? render->material_count : 1, 1);
	bool ok = used != NULL;
	if (ok)
		hash_geometry(key, &in->model, look->column, used);
	for (uint32_t m = 0; ok && m < render->material_count; ++m) {
		if (!used[m])
			continue;
		const AeronGltfMaterial* material = &render->materials[m];
		const cJSON* json = cJSON_GetArrayItem(materials, (int)m);
		const cJSON* flight = cJSON_GetObjectItemCaseSensitive(
			cJSON_GetObjectItemCaseSensitive(json, "extensions"), AERON_FLIGHT_MODEL_EXTENSION);
		const char* own_name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "name"));
		char name[160], title[128];
		snprintf(title, sizeof title, "material %u (%s)", m, own_name ? own_name : "no name");
		hash_material(key, render, m, look, title);
		snprintf(name, sizeof name, "%s: textures and emission", title);
		ok = hash_emission(key, in, material, flight, name);
		if (ok && material->flipbook_count) {
			snprintf(name, sizeof name, "%s: flipbooks", title);
			ok = hash_flipbooks(key, in, material, name);
		}
	}
	free(used);
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		return false;
	}
	/* The names of the frames don't change the light. But the light block
	 * contains a hash of the names of all the model's frames, and the game
	 * rejects a block with another hash than the model's. */
	begin_part(key);
	put_u32(key, render->flipbook_frame_count);
	put_u32(key, Aeron_FlightEmissiveLightFrameKeysHash(render));
	end_part(key, "names of all flipbook frames");
	if (look->tag_groups) {
		/* The light block contains tag group numbers, and the game looks them
		 * up in the model that gets the light. */
		begin_part(key);
		for (uint32_t g = 0; g < render->tag_groups.count; ++g)
			put_text(key, render->tag_groups.names[g].name);
		end_part(key, "tag groups");
	}
	return true;
}

LightInputs* light_inputs_open(const uint8_t* glb, size_t size, const char* effects_dir, LightInputsPart part,
							   void* user) {
	int* components = NULL;
	const char* problem = NULL;
	LightInputs* in = calloc(1, sizeof *in);
	if (!in) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		return NULL;
	}
	in->part = part;
	in->user = user;
	if (!glb_parse(glb, size, &in->glb) || !glb_uses_flight_extension(in->glb.json) ||
		!glb_flight_hierarchy(in->glb.json, &in->root, &components, &in->component_count))
		problem = "the file isn't a cooked AERON_flight_model GLB";
	free(components);
	if (!problem && !glb_load_uncooked(glb, size, &in->model))
		problem = "the model can't be loaded";
	if (!problem) {
		in->other_probes = aeron_gltf_cook_probe_source(glb, size) == AERON_COOKED_PROBES_OTHER;
		in->effects = effect_texels_open(effects_dir);
		if (!in->effects)
			problem = "out of memory";
	}
	if (problem) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s", problem);
		light_inputs_close(in);
		return NULL;
	}
	return in;
}

void light_inputs_close(LightInputs* in) {
	if (!in)
		return;
	for (uint32_t a = 0; a < in->atlas_count; ++a)
		if (in->atlases[a].pages)
			ktx2_close(in->atlases[a].pages);
	free(in->atlases);
	effect_texels_close(in->effects);
	Aeron_FlightModelFree(&in->model);
	glb_free(&in->glb);
	free(in);
}

/* Copies the optional parts of `hints` to `parts`. It skips the parts that have
 * no triangles in the model, because the bake ignores them. */
static void optional_parts(const AeronFlightModel* model, const AeronEmissiveLightHints* hints,
						   uint32_t parts[COMPONENTS / 32]) {
	memset(parts, 0, COMPONENTS / 32 * sizeof *parts);
	for (uint32_t t = 0; t < model->render.index_count / 3; ++t) {
		const uint32_t component = emissive_triangle_component(model, t);
		if (component < COMPONENTS)
			parts[component / 32] |= hints->optional_parts[component / 32] & (1u << (component % 32));
	}
}

bool light_inputs_emissive_key(LightInputs* in, const uint64_t denoiser_hash[2],
							   const AeronEmissiveLightHints* hints, const AeronEmissiveLightSamples* samples,
							   bool force, uint64_t hash[2]) {
	const cJSON* extension = glb_root_extension(in->glb.json, in->root, AERON_FLIGHT_MODEL_EXTENSION);
	EmissiveBakeSettings settings = { 0 };
	float* scales = NULL;
	if (!emissive_light_read_settings(cJSON_GetObjectItemCaseSensitive(extension, "emissiveLight"),
									  &settings) ||
		!emissive_light_read_scales(in->glb.json, &scales))
		return false;
	const float no_eye[3] = { 0.0f, 0.0f, 0.0f };
	uint32_t parts[COMPONENTS / 32];
	optional_parts(&in->model, hints, parts);
	Key key;
	begin_key(&key, in, BAKE_EMISSIVE, EMISSIVE_LIGHT_BAKE_VERSION, denoiser_hash, samples);
	put_u32(&key, force);
	put_u32(&key, hints->has_eye);
	put(&key, hints->has_eye ? hints->eye : no_eye, sizeof hints->eye);
	put(&key, parts, sizeof parts);
	put_u32(&key, settings.has_box);
	put(&key, settings.box_min, sizeof settings.box_min);
	put(&key, settings.box_max, sizeof settings.box_max);
	put(&key, &settings.texel, sizeof settings.texel);
	end_part(&key, "settings");
	const bool ok = hash_surfaces(&key, &(LookMaterials) { .scales = scales, .tag_groups = true });
	end_key(&key, hash);
	free(scales);
	return ok;
}

bool light_inputs_interior_key(LightInputs* in, const uint64_t denoiser_hash[2], const InteriorEntry* entry,
							   const AeronEmissiveLightSamples* samples, uint64_t hash[2]) {
	const cJSON* cooked = glb_root_extension(in->glb.json, in->root, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	float box[6] = { 0 }, floor[3] = { 0 };
	if (entry->has_box) {
		memcpy(box, entry->box_min, sizeof entry->box_min);
		memcpy(box + 3, entry->box_max, sizeof entry->box_max);
	}
	const bool has_floor = !entry->tunnel && interior_hangar_floor(&in->model, floor);
	Key key;
	begin_key(&key, in, BAKE_INTERIOR, INTERIOR_LIGHT_BAKE_VERSION, denoiser_hash, samples);
	put_u32(&key, entry->bake);
	put_u32(&key, entry->has_box);
	put(&key, box, sizeof box);
	/* A tunnel has no floor reflection, so that setting isn't hashed for a
	 * tunnel. The light strength is never hashed, because it is applied after
	 * the bake. */
	put_u32(&key, entry->tunnel ? INTERIOR_LIGHT_TUNNEL_VERSION : 0);
	put_u32(&key, entry->tunnel ? INTERIOR_FLOOR_REFLECTION_AUTO : entry->floor_reflection);
	put_u32(&key, has_floor);
	put(&key, floor, sizeof floor);
	/* The bake doesn't replace probes from another tool. It writes no lightmap
	 * into a model that has the light block of another bake. */
	put_u32(&key, in->other_probes);
	put_u32(&key, light_block_from_other_bake(cooked, LIGHT_BLOCK_INTERIOR_MARKER));
	end_part(&key, "settings");
	const bool ok = hash_surfaces(&key, &(LookMaterials) { 0 });
	end_key(&key, hash);
	return ok;
}

bool light_inputs_ship_key(LightInputs* in, const uint64_t denoiser_hash[2], const AeronFlightLook* look,
						   const ShipLightSkippedTags* skipped, const AeronEmissiveLightSamples* samples,
						   uint64_t hash[2]) {
	const AeronGltfModel* render = &in->model.render;
	AeronFlightLook baked = { 0 };
	if (look)
		baked = *look;
	else
		ship_light_own_hidden(in->glb.json, in->root, in->component_count, baked.hidden);
	ship_light_clip_hidden(baked.hidden, in->component_count);
	/* The bake uses the materials of the look's first variant, or the model's
	 * own materials (use_materials in ship_light.c). */
	uint32_t column = 0;
	for (uint32_t v = 0; v < 256 && !column; ++v)
		if (baked.variants[v / 32] & (1u << (v % 32)))
			column = v + 1;
	if (column && column >= render->variant_columns) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the model doesn't have skin number %u", column - 1);
		return false;
	}
	float* scales = NULL;
	uint32_t skipped_count = 0;
	if (!ship_light_material_scales(render, skipped, &scales, &skipped_count)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		return false;
	}
	Key key;
	begin_key(&key, in, BAKE_SHIP, SHIP_LIGHT_BAKE_VERSION, denoiser_hash, samples);
	put(&key, baked.hidden, sizeof baked.hidden);
	/* The pack contains this list, and the game reads it to know which skins
	 * use the light. */
	put(&key, baked.variants, sizeof baked.variants);
	end_part(&key, "settings");
	const bool ok = hash_surfaces(&key, &(LookMaterials) { .column = column, .scales = scales });
	end_key(&key, hash);
	free(scales);
	return ok;
}
