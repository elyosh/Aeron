#include "effect_library_texels.h"

#include "aeron/scene/ktx2_reader.h"
#include "srgb8.h"
#include "tool_log.h"
#include "yaml_json.h"

#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "bcdec.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] emissive light: "

/* ---- Decoded pages ------------------------------------------------------- */

struct DecodedPages {
	Ktx2* ktx2;
	int level;
	bool srgb;
	uint32_t width, height;
	uint32_t page_count;
	uint8_t** rgba; /* per page: RGBA8 texels, NULL until decoded */
};

DecodedPages* decoded_pages_open(const uint8_t* data, size_t size, const char* label) {
	if (!data || !size)
		return NULL;
	DecodedPages* pages = calloc(1, sizeof *pages);
	if (!pages)
		return NULL;
	pages->ktx2 = ktx2_open_mem(data, size, label);
	const AeronTextureFormat format = pages->ktx2 ? ktx2_format(pages->ktx2) : AERON_TEXTURE_FORMAT_UNKNOWN;
	if (format != AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB && format != AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM &&
		format != AERON_TEXTURE_FORMAT_RGBA8_SRGB && format != AERON_TEXTURE_FORMAT_RGBA8_UNORM) {
		decoded_pages_close(pages);
		return NULL;
	}
	pages->srgb = format == AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB || format == AERON_TEXTURE_FORMAT_RGBA8_SRGB;
	const int levels = ktx2_level_count(pages->ktx2);
	while (pages->level + 1 < levels &&
		   (uint32_t)ktx2_level(pages->ktx2, pages->level).width > DECODED_PAGES_WIDTH)
		++pages->level;
	const Ktx2Level level = ktx2_level(pages->ktx2, pages->level);
	pages->width = level.width > 0 ? (uint32_t)level.width : 0;
	pages->height = level.height > 0 ? (uint32_t)level.height : 0;
	pages->page_count = ktx2_layer_count(pages->ktx2) > 0 ? (uint32_t)ktx2_layer_count(pages->ktx2) : 1u;
	pages->rgba = calloc(pages->page_count, sizeof *pages->rgba);
	if (!pages->rgba || !pages->width || !pages->height) {
		decoded_pages_close(pages);
		return NULL;
	}
	return pages;
}

void decoded_pages_close(DecodedPages* pages) {
	if (!pages)
		return;
	for (uint32_t p = 0; pages->rgba && p < pages->page_count; ++p)
		free(pages->rgba[p]);
	free(pages->rgba);
	if (pages->ktx2)
		ktx2_close(pages->ktx2);
	free(pages);
}

int decoded_pages_decode(DecodedPages* pages, uint32_t page) {
	if (page >= pages->page_count)
		return 0;
	if (pages->rgba[page])
		return 1;
	const Ktx2Level level = ktx2_level_face(pages->ktx2, pages->level, (int)page);
	const uint32_t w = pages->width, h = pages->height;
	const AeronTextureFormat format = ktx2_format(pages->ktx2);
	const bool bc7 =
		format == AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB || format == AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM;
	const size_t blocks_x = (w + 3) / 4, blocks_y = (h + 3) / 4;
	const size_t needed = bc7 ? blocks_x * blocks_y * 16 : (size_t)w * h * 4;
	if (!level.data || level.size < needed)
		return 0;
	uint8_t* rgba = malloc((size_t)w * h * 4);
	if (!rgba)
		return -1;
	if (!bc7) {
		memcpy(rgba, level.data, (size_t)w * h * 4);
	} else {
		for (size_t by = 0; by < blocks_y; ++by)
			for (size_t bx = 0; bx < blocks_x; ++bx) {
				uint8_t block[4 * 4 * 4];
				bcdec_bc7(level.data + 16 * (by * blocks_x + bx), block, 16);
				for (size_t y = 0; y < 4 && 4 * by + y < h; ++y)
					for (size_t x = 0; x < 4 && 4 * bx + x < w; ++x)
						memcpy(rgba + 4 * ((4 * by + y) * w + 4 * bx + x), block + 16 * y + 4 * x, 4);
			}
	}
	pages->rgba[page] = rgba;
	return 1;
}

void decoded_pages_size(const DecodedPages* pages, uint32_t* width, uint32_t* height) {
	*width = pages->width;
	*height = pages->height;
}

void decoded_pages_texel(const DecodedPages* pages, uint32_t page, float x, float y, float rgba[4]) {
	rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0.0f;
	if (page >= pages->page_count || !pages->rgba[page])
		return;
	long tx = (long)floorf(x * (float)pages->width), ty = (long)floorf(y * (float)pages->height);
	tx = tx < 0 ? 0 : tx >= (long)pages->width ? (long)pages->width - 1 : tx;
	ty = ty < 0 ? 0 : ty >= (long)pages->height ? (long)pages->height - 1 : ty;
	const uint8_t* code = pages->rgba[page] + 4 * ((size_t)ty * pages->width + (size_t)tx);
	for (int k = 0; k < 3; ++k)
		rgba[k] = pages->srgb ? srgb8_to_linear(code[k]) : (float)code[k] / 255.0f;
	rgba[3] = (float)code[3] / 255.0f;
}

/* ---- A model's atlases --------------------------------------------------- */

/* The atlases that the bake reads, and their names in warnings. */
static const char* const k_channel_names[AERON_GLTF_CHANNEL_COUNT] = {
	[AERON_GLTF_CHANNEL_BASE_COLOR] = "base colour",
	[AERON_GLTF_CHANNEL_METALLIC_ROUGHNESS] = "metallic-roughness",
	[AERON_GLTF_CHANNEL_EMISSIVE] = "emissive",
};

void model_texels_open(ModelTexels* texels, const AeronGltfModel* model) {
	memset(texels, 0, sizeof *texels);
	/* Each channel's next page: a group's pages follow the core pages and
	   the channel's earlier groups, as the loader numbers them. */
	uint32_t next[AERON_GLTF_CHANNEL_COUNT] = { 0 };
	for (uint32_t c = 0; c < AERON_GLTF_CHANNEL_COUNT; ++c) {
		if (!k_channel_names[c])
			continue;
		texels->pages[c] =
			decoded_pages_open(model->channels[c].data, model->channels[c].size, k_channel_names[c]);
		next[c] = texels->pages[c] ? texels->pages[c]->page_count : 0;
	}
	texels->groups = model->group_count ? calloc(model->group_count, sizeof *texels->groups) : NULL;
	for (uint32_t g = 0; texels->groups && g < model->group_count; ++g) {
		const AeronGltfVariantGroup* group = &model->groups[g];
		ModelTexelsGroup* out = &texels->groups[texels->group_count];
		/* Without the core pages, the group's place isn't known. */
		if (group->channel >= AERON_GLTF_CHANNEL_COUNT || !texels->pages[group->channel])
			continue;
		out->pages = decoded_pages_open(group->ktx2.data, group->ktx2.size, k_channel_names[group->channel]);
		out->channel = group->channel;
		out->first = next[group->channel];
		next[group->channel] += group->layers;
		texels->group_count++;
	}
}

void model_texels_close(ModelTexels* texels) {
	for (uint32_t c = 0; c < AERON_GLTF_CHANNEL_COUNT; ++c)
		decoded_pages_close(texels->pages[c]);
	for (uint32_t g = 0; g < texels->group_count; ++g)
		decoded_pages_close(texels->groups[g].pages);
	free(texels->groups);
	memset(texels, 0, sizeof *texels);
}

/* Returns the pages that hold page *page of `channel`'s atlas, and makes
 * *page a page of those. */
static DecodedPages* atlas_page(const ModelTexels* texels, uint32_t channel, uint32_t* page) {
	const ModelTexelsGroup* found = NULL;
	for (uint32_t g = 0; g < texels->group_count; ++g)
		if (texels->groups[g].channel == channel && texels->groups[g].first <= *page)
			found = &texels->groups[g];
	if (!found)
		return texels->pages[channel];
	*page -= found->first;
	return found->pages;
}

bool model_texels_sample(ModelTexels* texels, const AeronGltfMaterial* m, uint32_t channel, const float uv[2],
						 float rgba[4]) {
	rgba[0] = rgba[1] = rgba[2] = rgba[3] = 1.0f;
	const float* x = m->uv_xform[channel];
	if (x[2] == 0.0f || x[3] == 0.0f)
		return true;
	uint32_t page = m->atlas_page[channel];
	DecodedPages* pages = atlas_page(texels, channel, &page);
	const int decoded = pages ? decoded_pages_decode(pages, page) : 0;
	if (decoded < 0)
		return false;
	if (decoded == 0) {
		if (!texels->warned[channel]) {
			ToolLog_Write(TOOL_LOG_WARNING,
						  LOG_PREFIX "can't read the model's %s textures, so the bake counts them as white",
						  k_channel_names[channel] ? k_channel_names[channel] : "other");
			texels->warned[channel] = true;
		}
		return true;
	}
	decoded_pages_texel(pages, page, x[0] + (uv[0] - floorf(uv[0])) * x[2],
						x[1] + (uv[1] - floorf(uv[1])) * x[3], rgba);
	return true;
}

/* ---- Effect libraries ---------------------------------------------------- */

typedef struct Library {
	char* name;
	bool readable;
	/* open_library_pages sets this, so that it opens the pages only once. */
	bool opened;
	cJSON* index;
	double page_size;
	uint8_t* files[EFFECT_TEXELS_PARTS];
	DecodedPages* pages[EFFECT_TEXELS_PARTS];
} Library;

struct EffectTexels {
	char* dir;
	Library* libraries;
	uint32_t library_count;
};

static const char* const k_part_suffix[EFFECT_TEXELS_PARTS] = { "layer", "emissive" };

EffectTexels* effect_texels_open(const char* effects_dir) {
	EffectTexels* texels = calloc(1, sizeof *texels);
	if (!texels)
		return NULL;
	if (effects_dir) {
		texels->dir = malloc(strlen(effects_dir) + 1);
		if (!texels->dir) {
			free(texels);
			return NULL;
		}
		strcpy(texels->dir, effects_dir);
	}
	return texels;
}

void effect_texels_close(EffectTexels* texels) {
	if (!texels)
		return;
	for (uint32_t k = 0; k < texels->library_count; ++k) {
		Library* l = &texels->libraries[k];
		for (int part = 0; part < EFFECT_TEXELS_PARTS; ++part) {
			decoded_pages_close(l->pages[part]);
			free(l->files[part]);
		}
		cJSON_Delete(l->index);
		free(l->name);
	}
	free(texels->libraries);
	free(texels->dir);
	free(texels);
}

static bool read_file(const char* path, uint8_t** out, size_t* size) {
	*out = NULL;
	*size = 0;
	FILE* f = fopen(path, "rb");
	if (!f)
		return false;
	bool ok = fseek(f, 0, SEEK_END) == 0;
	const long length = ok ? ftell(f) : -1;
	ok = ok && length > 0 && fseek(f, 0, SEEK_SET) == 0;
	uint8_t* bytes = ok ? malloc((size_t)length) : NULL;
	ok = bytes && fread(bytes, 1, (size_t)length, f) == (size_t)length;
	fclose(f);
	if (!ok) {
		free(bytes);
		return false;
	}
	*out = bytes;
	*size = (size_t)length;
	return true;
}

/* `error` is the reason, or an empty string when it isn't known. */
static void warn_unreadable(const EffectTexels* texels, const Library* l, const char* error) {
	ToolLog_Write(TOOL_LOG_WARNING,
				  LOG_PREFIX "can't read effect library \"%s\" in %s%s%s, so the bake uses the materials' "
							 "static emission for its flipbook frames",
				  l->name, texels->dir, error[0] ? ": " : "", error);
}

/* Finds a library, and reads its index the first time. A library that can't
 * be read is still kept, so that its warning is logged only once. Returns
 * false when out of memory. */
static bool load_library(EffectTexels* texels, const char* name, Library** out) {
	for (uint32_t k = 0; k < texels->library_count; ++k)
		if (strcmp(texels->libraries[k].name, name) == 0) {
			*out = &texels->libraries[k];
			return true;
		}
	Library* grown = realloc(texels->libraries, (texels->library_count + 1) * sizeof *grown);
	if (!grown)
		return false;
	texels->libraries = grown;
	Library* l = &texels->libraries[texels->library_count];
	memset(l, 0, sizeof *l);
	l->name = malloc(strlen(name) + 1);
	if (!l->name)
		return false;
	strcpy(l->name, name);
	++texels->library_count;
	*out = l;
	if (!texels->dir)
		return true;

	const size_t path_size = strlen(texels->dir) + strlen(name) + 32;
	char* path = malloc(path_size);
	if (!path)
		return false;
	char error[256] = "";
	snprintf(path, path_size, "%s/%s.yaml", texels->dir, name);
	l->index = YamlJson_Load(path, error, sizeof error);
	free(path);
	const cJSON* page_size = cJSON_GetObjectItemCaseSensitive(l->index, "page_size");
	l->page_size = cJSON_IsNumber(page_size) ? page_size->valuedouble : 0.0;
	l->readable = l->index && l->page_size > 0.0;
	if (!l->readable)
		warn_unreadable(texels, l, error);
	return true;
}

/* Opens the pages of a library that load_library returned. Returns false when
 * out of memory. */
static bool open_library_pages(const EffectTexels* texels, Library* l) {
	if (!l->readable || l->opened)
		return true;
	const size_t path_size = strlen(texels->dir) + strlen(l->name) + 32;
	char* path = malloc(path_size);
	if (!path)
		return false;
	l->opened = true;
	for (int part = 0; l->readable && part < EFFECT_TEXELS_PARTS; ++part) {
		snprintf(path, path_size, "%s/%s.%s.ktx2", texels->dir, l->name, k_part_suffix[part]);
		size_t size = 0;
		/* A library with no image that has this part has no file for it. */
		if (!read_file(path, &l->files[part], &size))
			continue;
		l->pages[part] = decoded_pages_open(l->files[part], size, path);
		l->readable = l->pages[part] != NULL;
	}
	free(path);
	if (!l->readable)
		warn_unreadable(texels, l, "");
	return true;
}

/* Returns the index entry of image `key`, or NULL. */
static const cJSON* library_image(const Library* l, const char* key) {
	const cJSON* image =
		cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(l->index, "images"), key);
	return cJSON_IsObject(image) ? image : NULL;
}

/* Reads `{ page, rect: [x, y, w, h] }` into the image's part. */
static bool read_part(const Library* l, const cJSON* node, int part, EffectTexelsImage* out) {
	const cJSON* page = cJSON_GetObjectItemCaseSensitive(node, "page");
	const cJSON* rect = cJSON_GetObjectItemCaseSensitive(node, "rect");
	if (!l->pages[part] || !cJSON_IsNumber(page) || page->valuedouble < 0.0 || !cJSON_IsArray(rect) ||
		cJSON_GetArraySize(rect) != 4)
		return false;
	for (int k = 0; k < 4; ++k) {
		const cJSON* v = cJSON_GetArrayItem(rect, k);
		if (!cJSON_IsNumber(v))
			return false;
		out->rect[part][k] = (float)(v->valuedouble / l->page_size);
	}
	out->pages[part] = l->pages[part];
	out->page[part] = (uint32_t)page->valuedouble;
	return true;
}

bool effect_texels_find(EffectTexels* texels, const char* library, const char* key, EffectTexelsImage* out,
						bool* out_of_memory) {
	memset(out, 0, sizeof *out);
	*out_of_memory = false;
	Library* l = NULL;
	if (!library || !key)
		return false;
	if (!load_library(texels, library, &l) || !open_library_pages(texels, l)) {
		*out_of_memory = true;
		return false;
	}
	const cJSON* image = l->readable ? library_image(l, key) : NULL;
	if (!image)
		return false;
	bool any = false;
	for (int part = 0; part < EFFECT_TEXELS_PARTS; ++part) {
		const cJSON* node = cJSON_GetObjectItemCaseSensitive(image, k_part_suffix[part]);
		if (!node)
			continue;
		if (!read_part(l, node, part, out))
			return false;
		const int decoded = decoded_pages_decode(l->pages[part], out->page[part]);
		if (decoded <= 0) {
			*out_of_memory = decoded < 0;
			return false;
		}
		any = true;
	}
	return any;
}

bool effect_texels_light_source(EffectTexels* texels, const char* library, const char* key,
								const char** source) {
	*source = NULL;
	Library* l = NULL;
	if (!library || !key)
		return true;
	if (!load_library(texels, library, &l))
		return false;
	if (l->readable)
		*source =
			cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(library_image(l, key), "lightSource"));
	return true;
}

void effect_texels_sample(const EffectTexelsImage* image, int part, const float uv[2], float rgba[4]) {
	if (!image->pages[part]) {
		rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0.0f;
		return;
	}
	const float* r = image->rect[part];
	decoded_pages_texel(image->pages[part], image->page[part], r[0] + (uv[0] - floorf(uv[0])) * r[2],
						r[1] + (uv[1] - floorf(uv[1])) * r[3], rgba);
}
