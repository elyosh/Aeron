/*
 * Effect image libraries (animated_materials.md, "Effect libraries"):
 * reading a library file, <library>.yaml, building it, and the writer,
 * which packs baked images into the layer and emissive page arrays and
 * writes the library's three files,
 *
 *   <out>/<name>.yaml           the index: key -> page, rect, mip limit
 *   <out>/<name>.layer.ktx2     when an image has a layer
 *   <out>/<name>.emissive.ktx2  when an image has an emissive part
 *
 * Pages are 2176² BC7 sRGB arrays with every mip level, alpha stored
 * independently (KTX2_ALPHA_INDEPENDENT). Images are packed in key order, so
 * the output does not depend on the order they are given in. A detail image
 * (detailColor, detailNormal) fills a page of its own, so that it can repeat
 * and use every mip level.
 */
#ifndef AERON_EFFECT_LIBRARY_H
#define AERON_EFFECT_LIBRARY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct cJSON;

/* Raise this version number with any change that alters the files built
 * from a library's inputs: baking the images by kind, packing them, or
 * encoding them, including in the encoder (imgbake). Each library's index
 * records an inputs hash that includes this number, so the tools then
 * rebuild every library once. If the colours or the emission of the images
 * change, also raise LIGHT_SOURCE_VERSION (xwau_gltf_material.h), because the
 * light bakes read them. */
#define EFFECT_LIBRARY_BAKE_VERSION 6

#define EFFECT_LIBRARY_PAGE_SIZE 2176
#define EFFECT_LIBRARY_IMAGE_MAX 1024  /* longest side; larger images are box-downscaled */
#define EFFECT_LIBRARY_DETAIL_MAX 2048 /* the same for detail images */

typedef enum EffectLibraryKind {
	EFFECT_LIBRARY_BASE_COLOR,
	EFFECT_LIBRARY_EMISSIVE,
	EFFECT_LIBRARY_DAMAGE,
	EFFECT_LIBRARY_MARK,
	EFFECT_LIBRARY_ENERGY,
	EFFECT_LIBRARY_DETAIL_COLOR,
	EFFECT_LIBRARY_DETAIL_NORMAL,
	EFFECT_LIBRARY_KIND_COUNT, /* not a kind */
} EffectLibraryKind;

/* One baked image. `layer` and `emissive` are tightly packed RGBA8 of
 * width × height, sRGB colour with linear alpha, NULL when absent (at least
 * one is set). They are read in place until EffectLibrary_Write returns. */
typedef struct EffectLibraryImage {
	const char* key;
	EffectLibraryKind kind; /* written to the index */
	int width, height;
	const uint8_t* layer;
	const uint8_t* emissive;
	int max_size;      /* longest side cap; 0: EFFECT_LIBRARY_IMAGE_MAX, or EFFECT_LIBRARY_DETAIL_MAX
						* for a detail image */
	const float* crop; /* [x0, y0, x1, y1] written to the index, or NULL */
	/* This is written to the index as `lightSource`, unless it is NULL. */
	const char* light_source;
} EffectLibraryImage;

typedef struct EffectLibraryResult {
	int layer_pages;
	int emissive_pages;
} EffectLibraryResult;

/* Checks library file content `library` (read from `label`, for messages)
 * for what can be checked without reading the images: its members, version
 * and name, and per image its kind, its inputs' presence (strings, paths
 * relative to the file), maxSize and crop. Messages go to stderr, prefixed
 * with `tool`. */
bool EffectLibrary_CheckLibrary(const char* tool, const char* label, const struct cJSON* library);

/* Reads library file `file` as a cJSON tree (owned by the caller) and checks
 * it (EffectLibrary_CheckLibrary). NULL on failure, with messages on stderr
 * prefixed with `tool`. */
struct cJSON* EffectLibrary_ReadLibrary(const char* tool, const char* file);

/* The kind of a checked image entry. */
EffectLibraryKind EffectLibrary_ImageKind(const struct cJSON* image);

/* A kind's name in library files and indexes (baseColor, emissive, damage,
 * mark, energy, detailColor, detailNormal). */
const char* EffectLibrary_KindName(EffectLibraryKind kind);

/* The field naming a kind's required input (`optional` 0), or its optional
 * one (1, NULL when it has none). */
const char* EffectLibrary_ImageInput(EffectLibraryKind kind, int optional);

/* Whether images of `kind` fill a page of their own (detailColor,
 * detailNormal). */
bool EffectLibrary_KindHasOwnPage(EffectLibraryKind kind);

typedef enum EffectLibraryBuild {
	EFFECT_LIBRARY_FAILED,
	EFFECT_LIBRARY_UNCHANGED, /* the index in the output directory records the same inputs */
	EFFECT_LIBRARY_BUILT,
} EffectLibraryBuild;

/* Builds library file `file` into `out_dir`: reads and checks it, bakes its
 * images by kind and writes the library, unless the index there already
 * records the same inputs (EFFECT_LIBRARY_BAKE_VERSION, the file and its
 * images). With `name`, the file must hold that library. Messages go to
 * stderr, prefixed with `tool`: one line per library built or unchanged,
 * and, when a rebuild replaces an index, one per key it no longer has
 * (`<tool>: <library>: removed "<key>"`) and per image whose kind changed
 * (`<tool>: <library>: "<key>" changed kind from <old> to <new>`), keys as
 * JSON strings. */
EffectLibraryBuild EffectLibrary_BuildLibrary(const char* tool, const char* file, const char* name,
											  const char* out_dir);

/* Gives the pixels of input `name` of a library, as named by its library
 * file: tightly packed RGBA8 of `*width` × `*height`, which the caller frees
 * with free(). Returns false with the reason in `error` when it can't. */
typedef bool (*EffectLibraryInputSource)(void* context, const char* name, uint8_t** rgba, int* width,
										 int* height, char* error, size_t error_size);

/* Builds library file content `library` into `out_dir`, as
 * EffectLibrary_BuildLibrary does, with its inputs from `source` instead of
 * files. `label` names it in messages. The library is always built, and its
 * index records no inputs hash. It keeps the `lightSource` of the images.
 * EffectLibrary_BuildLibrary doesn't, because someone may have edited the
 * image files. */
bool EffectLibrary_BuildFromInputs(const char* tool, const char* label, const struct cJSON* library,
								   EffectLibraryInputSource source, void* context, const char* out_dir);

/* Writes library `name` into `out_dir`. `source` and `inputs`, when not
 * NULL, are noted in the index (`source:`, `inputs:`, which the runtime
 * ignores: a tool's own record of what it built the library from). Keys
 * must be unique. Messages go to stderr, prefixed with `tool`. Returns false
 * on failure. */
bool EffectLibrary_Write(const char* tool, const char* out_dir, const char* name, const char* source,
						 const char* inputs, const EffectLibraryImage* images, size_t count,
						 EffectLibraryResult* result);

#ifdef __cplusplus
}
#endif

#endif /* AERON_EFFECT_LIBRARY_H */
