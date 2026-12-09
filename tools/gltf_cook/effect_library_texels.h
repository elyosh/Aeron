#ifndef AERON_GLTF_COOK_EFFECT_LIBRARY_TEXELS_H
#define AERON_GLTF_COOK_EFFECT_LIBRARY_TEXELS_H

/* Texels of KTX2 page arrays, decoded on the CPU for the emissive light
 * bake: a model's own atlases, and the images of the effect libraries that
 * its flipbooks name (effect_library.h).
 *
 * An array is read at its first mip level that is at most
 * DECODED_PAGES_WIDTH texels wide. Opening and decoding aren't thread-safe.
 * Once decoded, a page can be read by any number of threads. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aeron/scene/gltf_mesh.h"

#define DECODED_PAGES_WIDTH 1024u

typedef struct DecodedPages DecodedPages;

/* Opens a KTX2 array of BC7 or RGBA8 pages. `data` must stay in memory
 * until the array is closed. Returns NULL when the array can't be read. */
DecodedPages* decoded_pages_open(const uint8_t* data, size_t size, const char* label);
void decoded_pages_close(DecodedPages* pages);

/* Decodes a page, unless it is already decoded. Returns 1 when the page is
 * decoded, 0 when it doesn't exist or can't be read, and -1 when out of
 * memory. */
int decoded_pages_decode(DecodedPages* pages, uint32_t page);

/* The width and height of the decoded level, in texels. */
void decoded_pages_size(const DecodedPages* pages, uint32_t* width, uint32_t* height);

/* Returns the texel of a decoded page nearest to (x, y), as linear RGB and
 * alpha. x and y are fractions of the page size. Returns zero when the page
 * isn't decoded. */
void decoded_pages_texel(const DecodedPages* pages, uint32_t page, float x, float y, float rgba[4]);

/* ---- A model's atlases --------------------------------------------------- */

/* The pages of one of a model's variant groups (AeronGltfModel.groups). */
typedef struct ModelTexelsGroup {
	DecodedPages* pages;
	uint32_t channel;
	uint32_t first; /* its first page in its channel's atlas */
} ModelTexelsGroup;

/* The decoded pages of a model's base colour, metallic-roughness and
 * emissive atlases. A channel's atlas has its core pages, then the pages of
 * its variant groups, which only the materials of some variants use. A
 * channel whose core pages can't be read has no pages. */
typedef struct ModelTexels {
	DecodedPages* pages[AERON_GLTF_CHANNEL_COUNT]; /* the core pages */
	ModelTexelsGroup* groups;
	uint32_t group_count;
	bool warned[AERON_GLTF_CHANNEL_COUNT];
} ModelTexels;

/* Opens the atlases of `model`, which must stay in memory until they are
 * closed. */
void model_texels_open(ModelTexels* texels, const AeronGltfModel* model);
void model_texels_close(ModelTexels* texels);

/* Reads into `rgba` the texel that material `m` shows at `uv` in `channel`,
 * sampled the way the shader samples its atlas (offset + frac(uv) * scale).
 * Gives white when the material has no texture there or its page can't be
 * read, with a warning the first time. It decodes each page on first use,
 * so it isn't thread-safe. Once a page has been sampled, several threads can
 * sample it at the same time. Returns false when out of memory. */
bool model_texels_sample(ModelTexels* texels, const AeronGltfMaterial* m, uint32_t channel, const float uv[2],
						 float rgba[4]);

/* ---- Effect libraries ---------------------------------------------------- */

/* The two parts of a library image. */
enum { EFFECT_TEXELS_LAYER, EFFECT_TEXELS_EMISSIVE, EFFECT_TEXELS_PARTS };

/* One image of a library: for each part, its decoded pages (NULL when the
 * image has no such part), its page and its rect in fractions of the page
 * (x, y, width, height). */
typedef struct EffectTexelsImage {
	const DecodedPages* pages[EFFECT_TEXELS_PARTS];
	uint32_t page[EFFECT_TEXELS_PARTS];
	float rect[EFFECT_TEXELS_PARTS][4];
} EffectTexelsImage;

typedef struct EffectTexels EffectTexels;

/* Numbers of the library files that effect_texels_find reads: each part's
 * pages use the part's number, then comes the index file. */
enum { EFFECT_TEXELS_INDEX_FILE = EFFECT_TEXELS_PARTS, EFFECT_TEXELS_FILES };

/* Writes to `out` the path in `effects_dir` of file number `file` of
 * `library`. Returns false when the path doesn't fit. */
bool effect_texels_library_file(const char* effects_dir, const char* library, int file, char* out,
								size_t cap);

/* Opens the effect libraries in `effects_dir`. Each library is read the
 * first time one of its images is needed. With a NULL folder, every image
 * is missing. Returns NULL when out of memory. */
EffectTexels* effect_texels_open(const char* effects_dir);
void effect_texels_close(EffectTexels* texels);

/* Finds image `key` of library `library` and decodes its pages. The first
 * time, it reads the library's index and opens its pages, and logs a
 * warning when they can't be read. Returns false when the image isn't found
 * or when out of memory; *out_of_memory tells which. */
bool effect_texels_find(EffectTexels* texels, const char* library, const char* key, EffectTexelsImage* out,
						bool* out_of_memory);

/* Samples a part of the image at `uv`, as the shader samples a flipbook
 * frame: at rect.xy + frac(uv) * rect.zw. Returns linear RGB and alpha, or
 * zero when the image doesn't have that part. */
void effect_texels_sample(const EffectTexelsImage* image, int part, const float uv[2], float rgba[4]);

#endif
