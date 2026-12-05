/*
 * Pools of flipbooks (aeron/scene/flipbook_pool.h).
 *
 * Loading a pool reads each six-way flipbook's description and cells, places
 * all their pages in the arrays, then uploads each page straight from its
 * KTX2 file to its place. Pages are powers of two, so pages smaller than the
 * pool's largest share a layer: four of half its size, sixteen of a
 * quarter. The first file of each map gives its array's format. Each
 * frame's crops are moved by their page's place, in a table of every
 * flipbook's frames, kept on the CPU too for the six-way sprites. Another
 * table holds each flipbook's first frame, picture size, flow range and
 * colour treatment, whose two lookup textures become layers of arrays.
 *
 * The flat flipbooks' pages go into one more array, BC7 in sRGB, whose layers
 * are as big as the largest page. Pages of any size are packed into them in
 * rows, each in a place of whole 32-texel steps, so that its first
 * AERON_FLAT_PAGE_LEVELS levels start on whole blocks. A level whose size
 * isn't whole blocks is uploaded with its last block's padding, which stays
 * inside its place. A frame's crop keeps its page's levels, so that a page
 * with fewer levels isn't read below its last one. A flat flipbook file's
 * pages are the layers of its colour file, and its flows go into one more
 * array, BC5, packed the same way on whole blocks. The flat flipbooks' frames
 * come after the six-way frames in the table, which is made again when the
 * flat flipbooks are loaded again (AeronFlipbookPool_LoadFlat). A flat
 * flipbook without times, such as an image group, gets the times 0, 1, 2...
 */

#include "flipbook_pool_internal.h"

#include "aeron/log.h"

#include <stdlib.h>
#include <string.h>

#define POOL_LOG "aeron.flipbooks"
/* The most layers of a pool's texture array. */
#define POOL_MAX_LAYERS 2048
/* The step of a flat page's place in its layer: whole blocks at each of its kept levels. */
#define FLAT_STEP (4 << (AERON_FLAT_PAGE_LEVELS - 1))
/* The largest flat page's side, and its file */
#define FLAT_MAX_SIDE 8192
#define FLAT_MAX_BYTES ((size_t)256 << 20)

/* How the pages of one kind (pages, fire pages or flow pages) are placed in the layers of their arrays. A layer
 * holds pages of one size only. */
typedef struct PoolPlacer {
	int layer_size, layers;
	/* for each size of pages, the layer being filled (-1: none) and the pages in it */
	int open_size[16], open_layer[16], open_used[16], open_count;
} PoolPlacer;

/* A page's place in the pool: its layer and its first texel there. */
typedef struct PoolPlace {
	int layer, x, y;
} PoolPlace;

/* The place of the next page of `size` pixels. Returns 0 when the arrays are full. */
static int pool_place(PoolPlacer* placer, int size, PoolPlace* out) {
	int k = 0;
	while (k < placer->open_count && placer->open_size[k] != size)
		++k;
	if (k == placer->open_count) {
		if (k == 16)
			return 0;
		placer->open_size[k] = size, placer->open_layer[k] = -1, placer->open_used[k] = 0;
		++placer->open_count;
	}
	const int per_side = placer->layer_size / size;
	if (placer->open_layer[k] < 0 || placer->open_used[k] == per_side * per_side) {
		if (placer->layers == POOL_MAX_LAYERS)
			return 0;
		placer->open_layer[k] = placer->layers++;
		placer->open_used[k]  = 0;
	}
	const int used = placer->open_used[k]++;
	out->layer     = placer->open_layer[k];
	out->x         = (used % per_side) * size;
	out->y         = (used / per_side) * size;
	return 1;
}

static int power_of_two(int v) { return v > 0 && (v & (v - 1)) == 0; }

/* A copy of `text` that the caller frees; NULL when there's no memory. */
static char* copy_string(const char* text) {
	const size_t size = strlen(text) + 1;
	char*        copy = malloc(size);
	if (copy)
		memcpy(copy, text, size);
	return copy;
}

/* Whether flipbook `a`'s pages fit a pool whose first flipbook is `first`: the same mip levels, and pages that can
 * share layers (a power of two, whole blocks at every level) with flow pages a quarter of their size. */
static int pool_fits(const AeronSixwayFlipbook* a, const AeronSixwayFlipbook* first) {
	return a->levels == first->levels && a->levels <= 16 && a->flow_size * 4 == a->page_size &&
		   power_of_two(a->page_size) && (a->page_size >> (a->levels - 1)) % 4 == 0 && a->flow_size % 4 == 0;
}

/* The crop of `rect` (x, y, width, height) on a page placed at `place`, for the shaders: its first texel and
 * layer, w 1 when there's a crop (`page` 0 or more). */
static void place_crop(const PoolPlace* places, int page, const int rect[4], float out[4]) {
	memset(out, 0, 4 * sizeof out[0]);
	if (page < 0)
		return;
	const PoolPlace* place = &places[page];
	out[0] = (float)(place->x + rect[0]), out[1] = (float)(place->y + rect[1]);
	out[2] = (float)place->layer, out[3] = 1.0f;
}

/* Which pages a map's array holds: 0 the pages, 1 the fire's pages, 2 the flow's pages. */
static int map_kind(int map) { return map == MAP_FIRE ? 1 : map == MAP_FLOW ? 2 : 0; }

/* Leaves flipbook `i` out of the pool, after its maps or tables failed. */
static void leave_out(AeronFlipbookPool* pool, int i) {
	AeronSixwayInternal_Free(pool->books[i].asset);
	pool->books[i].asset = NULL;
}

/* Uploads map `map` of flipbook `i` (its KTX2 file `path`) with `cmd`, each page to its place `places`: its layer of
 * the map's array, and its first texel there at each level. The first file of a map gives the array its format; a
 * later file in another format fails. Returns 0 after logging why. */
static int upload_map(AeronFlipbookPool* pool, int i, const AeronFlipbookPoolSource* source, const char* path, int map,
					  const PoolPlace* places, int layers, AeronCommandBuffer* cmd) {
	AeronSixwayFlipbook* a     = pool->books[i].asset;
	uint8_t*                bytes = NULL;
	Ktx2*                   ktx   = AeronSixwayInternal_OpenMap(source->vfs, source->root, path, map, a, &bytes);
	if (!ktx)
		return 0;
	const int flow = map == MAP_FLOW;
	int       ok   = 1;
	if (!pool->maps[map]) {
		pool->maps[map] = Aeron_CreateTexture(&(AeronTextureDesc) {
			.width       = flow ? pool->flow_size : pool->page_size,
			.height      = flow ? pool->flow_size : pool->page_size,
			.mip_count   = flow ? 1 : pool->levels,
			.format      = ktx2_format(ktx),
			.usage       = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
			.layer_count = layers > 0 ? layers : 1,
			.debug_name  = "flipbook pool",
		});
		ok = pool->maps[map] != NULL;
		if (!ok)
			Aeron_LogError(POOL_LOG, "the pool's array for %s can't be made", path);
	} else if (ktx2_format(ktx) != Aeron_TextureGetFormat(pool->maps[map])) {
		Aeron_LogError(POOL_LOG, "%s: its format differs from the pool's first flipbook's, so it's left out", path);
		ok = 0;
	}
	const int pages  = ktx2_layer_count(ktx);
	const int levels = flow ? 1 : a->levels;
	for (int page = 0; ok && page < pages; ++page) {
		AeronTextureUploadDesc uploads[16];
		for (int level = 0; ok && level < levels; ++level) {
			const Ktx2Level lv = ktx2_level_face(ktx, level, page);
			ok                 = lv.data && lv.size > 0 && lv.size <= UINT32_MAX;
			uploads[level]     = (AeronTextureUploadDesc) {
					.texture   = pool->maps[map],
					.mip_level = level,
					.x         = places[page].x >> level,
					.y         = places[page].y >> level,
					.width     = lv.width,
					.height    = lv.height,
					.raw_data  = lv.data,
					.raw_size  = (uint32_t)lv.size,
					.layer     = places[page].layer,
			};
		}
		ok = ok && Aeron_UploadTextureBatchCmd(cmd, uploads, (uint32_t)levels);
	}
	ktx2_close(ktx);
	free(bytes);
	return ok;
}

/* A texture of nothing, for an array that no flipbook of the pool fills, so that the shaders still have one bound. */
static AeronTexture* empty_array(const char* name) {
	return Aeron_CreateTexture(&(AeronTextureDesc) {
		.width       = 4,
		.height      = 4,
		.mip_count   = 1,
		.format      = AERON_TEXTURE_FORMAT_RGBA8_UNORM,
		.usage       = AERON_TEXTURE_USAGE_SAMPLED,
		.layer_count = 1,
		.debug_name  = name,
	});
}

/* ---- flat flipbooks ---- */

/* A flat page being loaded: its size, its kept levels and their data, and its place in the flat array (for a
 * flow page, in the flat flows' array). `bytes` and `ktx` are its own file's, when it has one: they're NULL
 * for a page in memory, and for a layer of a flat flipbook's file, which FlatFileLoad holds. */
typedef struct FlatPageLoad {
	uint8_t*       bytes;
	Ktx2*          ktx;
	int            width, height, levels;
	const uint8_t* data[AERON_FLAT_PAGE_LEVELS];
	uint32_t       size[AERON_FLAT_PAGE_LEVELS];
	PoolPlace      place;
} FlatPageLoad;

/* A flat flipbook's two files while they're loaded, the colour file and the flow file: their bytes and
 * KTX2. */
typedef struct FlatFileLoad {
	uint8_t* bytes[2];
	Ktx2*    ktx[2];
} FlatFileLoad;

static int round_up(int v, int step) { return (v + step - 1) / step * step; }

/* The bytes of a BC7 or BC5 level of `width` x `height` texels: 16 bytes per block of 4 x 4. */
static uint32_t block_level_bytes(int width, int height) {
	return (uint32_t)((width + 3) / 4) * (uint32_t)((height + 3) / 4) * 16u;
}

/* Whether each kept level of flat page `page` has the size it should. Logs why not. */
static int flat_levels_fit(const FlatPageLoad* page, const char* name) {
	for (int level = 0; level < page->levels; ++level) {
		const int w = page->width >> level > 0 ? page->width >> level : 1;
		const int h = page->height >> level > 0 ? page->height >> level : 1;
		if (!page->data[level] || page->size[level] != block_level_bytes(w, h)) {
			Aeron_LogError(POOL_LOG, "%s: level %d of a page doesn't have the size of a level of %d x %d",
						   name, level, w, h);
			return 0;
		}
	}
	return 1;
}

/* Opens flat page `source` of flat flipbook `name`, and checks it: BC7 in sRGB, a size the array takes, and its kept
 * levels' data. Returns 0 after logging why. */
static int open_flat_page(const AeronFlatPage* source, const char* name, FlatPageLoad* out) {
	memset(out, 0, sizeof *out);
	if (source->ktx2_path) {
		size_t size = 0;
		if (!AeronVfs_ReadAll(source->vfs, source->root, source->ktx2_path, FLAT_MAX_BYTES, &out->bytes, &size)) {
			Aeron_LogError(POOL_LOG, "%s: %s can't be read", name, source->ktx2_path);
			return 0;
		}
		out->ktx = ktx2_open_mem(out->bytes, size, source->ktx2_path);
		if (!out->ktx) {
			Aeron_LogError(POOL_LOG, "%s: %s isn't a KTX2 file this renderer reads", name, source->ktx2_path);
			return 0;
		}
		if (ktx2_format(out->ktx) != AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB || ktx2_face_count(out->ktx) != 1 ||
			ktx2_layer_count(out->ktx) > 1) {
			Aeron_LogError(POOL_LOG, "%s: %s must be one page in BC7 sRGB", name, source->ktx2_path);
			return 0;
		}
		out->width  = ktx2_width(out->ktx);
		out->height = ktx2_height(out->ktx);
		out->levels = ktx2_level_count(out->ktx);
		out->levels = out->levels > AERON_FLAT_PAGE_LEVELS ? AERON_FLAT_PAGE_LEVELS : out->levels;
		for (int level = 0; level < out->levels; ++level) {
			const Ktx2Level lv = ktx2_level_face(out->ktx, level, 0);
			out->data[level]   = lv.data;
			out->size[level]   = lv.size <= UINT32_MAX ? (uint32_t)lv.size : 0;
		}
	} else {
		out->width  = source->width;
		out->height = source->height;
		out->levels = source->levels > AERON_FLAT_PAGE_LEVELS ? AERON_FLAT_PAGE_LEVELS : source->levels;
		for (int level = 0; level < out->levels; ++level) {
			out->data[level] = source->level_data[level];
			out->size[level] = source->level_size[level];
		}
	}
	if (out->width < 1 || out->height < 1 || out->width > FLAT_MAX_SIDE || out->height > FLAT_MAX_SIDE ||
		out->levels < 1) {
		Aeron_LogError(POOL_LOG, "%s: a page is %d x %d with %d levels; pages are 1 to %d texels wide, with levels",
					   name, out->width, out->height, out->levels, FLAT_MAX_SIDE);
		return 0;
	}
	return flat_levels_fit(out, name);
}

static void close_flat_page(FlatPageLoad* page) {
	if (page->ktx)
		ktx2_close(page->ktx);
	free(page->bytes);
	memset(page, 0, sizeof *page);
}

static void close_flat_file(FlatFileLoad* file) {
	for (int k = 0; k < 2; ++k) {
		if (file->ktx[k])
			ktx2_close(file->ktx[k]);
		free(file->bytes[k]);
	}
	memset(file, 0, sizeof *file);
}

/* Opens the colour pages and flows of flat flipbook file `book` into `file`, and points `pages` (its pages)
 * and `flows` (its flow pages) at their layers. Returns 0 after logging why. */
static int open_flat_file(const AeronFlipbookPoolSource* source, const PoolBook* book, FlatFileLoad* file,
						  FlatPageLoad* pages, FlatPageLoad* flows) {
	const AeronSixwayFlipbook* a    = book->flat_file;
	const char*                name = source->yaml_path ? source->yaml_path : "a flat flipbook";
	if (a->page_size > FLAT_MAX_SIDE || a->flow_size > FLAT_MAX_SIDE) {
		Aeron_LogError(POOL_LOG, "%s: its pages are larger than %d texels", name, FLAT_MAX_SIDE);
		return 0;
	}
	file->ktx[0] =
		AeronSixwayInternal_OpenMap(source->vfs, source->root, book->flat_maps[0], 0, a, &file->bytes[0]);
	if (!file->ktx[0])
		return 0;
	if (book->flows) {
		file->ktx[1] = AeronSixwayInternal_OpenMap(source->vfs, source->root, book->flat_maps[1], MAP_FLOW,
												   a, &file->bytes[1]);
		if (!file->ktx[1])
			return 0;
	}
	for (int p = 0; p < a->pages; ++p) {
		FlatPageLoad* page = &pages[p];
		memset(page, 0, sizeof *page);
		page->width = page->height = a->page_size;
		page->levels               = a->levels > AERON_FLAT_PAGE_LEVELS ? AERON_FLAT_PAGE_LEVELS : a->levels;
		for (int level = 0; level < page->levels; ++level) {
			const Ktx2Level lv = ktx2_level_face(file->ktx[0], level, p);
			page->data[level]  = lv.data;
			page->size[level]  = lv.size <= UINT32_MAX ? (uint32_t)lv.size : 0;
		}
		if (!flat_levels_fit(page, name))
			return 0;
	}
	for (int p = 0; book->flows && p < a->flow_pages; ++p) {
		FlatPageLoad*   page = &flows[p];
		const Ktx2Level lv   = ktx2_level_face(file->ktx[1], 0, p);
		memset(page, 0, sizeof *page);
		page->width = page->height = a->flow_size;
		page->levels               = 1;
		page->data[0]              = lv.data;
		page->size[0]              = lv.size <= UINT32_MAX ? (uint32_t)lv.size : 0;
		if (!flat_levels_fit(page, name))
			return 0;
	}
	return 1;
}

/* Whether flat flipbook `flat`'s pictures are on its pages. */
static int flat_frames_fit(const AeronFlatFlipbook* flat, const FlatPageLoad* pages) {
	if (flat->frame_count < 1 || !flat->frames)
		return 0;
	for (int f = 0; f < flat->frame_count; ++f) {
		const AeronFlatFrame* frame = &flat->frames[f];
		if (frame->page < 0 || frame->page >= flat->page_count || frame->width < 1 || frame->height < 1 ||
			frame->x < 0 || frame->y < 0 || frame->x + frame->width > pages[frame->page].width ||
			frame->y + frame->height > pages[frame->page].height)
			return 0;
	}
	return 1;
}

/* Places a flat page of `width` x `height` texels in rows across layers of `layer_size`, with its place
 * rounded up to whole `step` texels. `row_y` and `row_height` are the row being filled, and `x` its next
 * texel. */
typedef struct FlatPlacer {
	int layer_size, step, layers, x, row_y, row_height;
} FlatPlacer;

static int flat_place(FlatPlacer* placer, int width, int height, PoolPlace* out) {
	const int w = round_up(width, placer->step), h = round_up(height, placer->step);
	if (placer->layers == 0 || placer->x + w > placer->layer_size) {
		placer->row_y += placer->row_height;
		placer->x = 0, placer->row_height = 0;
	}
	if (placer->layers == 0 || placer->row_y + h > placer->layer_size) {
		if (placer->layers == POOL_MAX_LAYERS)
			return 0;
		++placer->layers;
		placer->x = placer->row_y = placer->row_height = 0;
	}
	out->layer = placer->layers - 1, out->x = placer->x, out->y = placer->row_y;
	placer->x += w;
	placer->row_height = h > placer->row_height ? h : placer->row_height;
	return 1;
}

/* Makes `*array` with `placer`'s layers, in `format` with `levels` mip levels, and sets `*size` to its
 * layers' size. Without pages, it makes an empty texture. Returns 0 after logging why. */
static int make_flat_array(AeronTexture** array, int* size, const FlatPlacer* placer,
						   AeronTextureFormat format, int levels, const char* name) {
	if (placer->layers == 0) {
		*array = empty_array(name);
		*size  = 4;
		return *array != NULL;
	}
	*array = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width       = placer->layer_size,
		.height      = placer->layer_size,
		.mip_count   = levels,
		.format      = format,
		.usage       = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.layer_count = placer->layers,
		.debug_name  = name,
	});
	*size  = placer->layer_size;
	if (!*array)
		Aeron_LogError(POOL_LOG, "%s: an array of %d layers of %d texels can't be made", name, placer->layers,
					   placer->layer_size);
	return *array != NULL;
}

/* Uploads page `page` to its place in `array` with `cmd`, each kept level with its last blocks' padding. */
static int upload_flat_page(AeronCommandBuffer* cmd, AeronTexture* array, const FlatPageLoad* page) {
	AeronTextureUploadDesc uploads[AERON_FLAT_PAGE_LEVELS];
	for (int level = 0; level < page->levels; ++level) {
		const int w    = page->width >> level > 0 ? page->width >> level : 1;
		const int h    = page->height >> level > 0 ? page->height >> level : 1;
		uploads[level] = (AeronTextureUploadDesc) {
			.texture   = array,
			.mip_level = level,
			.x         = page->place.x >> level,
			.y         = page->place.y >> level,
			.width     = round_up(w, 4),
			.height    = round_up(h, 4),
			.raw_data  = page->data[level],
			.raw_size  = page->size[level],
			.layer     = page->place.layer,
		};
	}
	return Aeron_UploadTextureBatchCmd(cmd, uploads, (uint32_t)page->levels);
}

/* The crop `rect` (x, y, width, height) on page `page` of `pages`, for the shaders: its first texel and its
 * layer in the flat array, and `levels` in w. All zero for a frame without a crop (`page` -1). */
static void place_flat_crop(const FlatPageLoad* pages, int page, const int rect[4], int levels,
							float out[4]) {
	memset(out, 0, 4 * sizeof out[0]);
	if (page < 0)
		return;
	const PoolPlace* place = &pages[page].place;
	out[0] = (float)(place->x + rect[0]), out[1] = (float)(place->y + rect[1]);
	out[2] = (float)place->layer, out[3] = (float)levels;
}

/* Loads the flat flipbooks into new flat and flat flows' arrays: those in memory in `sources`, and the sprite
 * flipbook files that the pool read (PoolBook.sprite). Their frames go after the six-way frames. A flat
 * flipbook whose pages can't be read is left out. Returns 0, after logging why, when the arrays can't be
 * made. */
static int load_flat(AeronFlipbookPool* pool, const AeronFlipbookPoolSource* sources, int count) {
	AeronTexture* old[2] = { pool->flat, pool->flat_flows };
	for (int k = 0; k < 2; ++k)
		if (old[k])
			Aeron_DestroyTexture(old[k]);
	pool->flat = pool->flat_flows = NULL;
	pool->flat_size = pool->flat_flow_size = 0;
	pool->frame_count                      = pool->sixway_frames;
	int total_pages = 0, total_flows = 0, total_frames = 0;
	for (int i = 0; i < count; ++i) {
		const PoolBook* book = &pool->books[i];
		pool->books[i].flat  = 0;
		if (sources[i].flat) {
			total_pages += sources[i].flat->page_count > 0 ? sources[i].flat->page_count : 0;
			total_frames += sources[i].flat->frame_count > 0 ? sources[i].flat->frame_count : 0;
		} else if (book->flat_file) {
			total_pages += book->flat_file->pages;
			total_flows += book->flows ? book->flat_file->flow_pages : 0;
			total_frames += book->flat_file->frames;
		}
	}
	FlatPageLoad*     pages       = calloc((size_t)(total_pages > 0 ? total_pages : 1), sizeof *pages);
	FlatPageLoad*     flows       = calloc((size_t)(total_flows > 0 ? total_flows : 1), sizeof *flows);
	FlatFileLoad*     files       = calloc((size_t)count, sizeof *files);
	int*              first       = calloc((size_t)count, sizeof *first);
	int*              first_flow  = calloc((size_t)count, sizeof *first_flow);
	const size_t      frame_slots = (size_t)(pool->sixway_frames + total_frames + 1);
	FlipbookFrameGPU* frames      = realloc(pool->frame_crops, frame_slots * sizeof *frames);
	if (frames)
		pool->frame_crops = frames;
	float* times = realloc(pool->times, frame_slots * sizeof *times);
	if (times)
		pool->times = times;
	if (!pages || !flows || !files || !first || !first_flow || !frames || !times) {
		free(pages), free(flows), free(files), free(first), free(first_flow);
		Aeron_LogError(POOL_LOG, "the flat flipbooks can't be loaded: out of memory");
		pool->flat       = empty_array("flipbook pool's flat pages, none");
		pool->flat_flows = empty_array("flipbook pool's flat flows, none");
		pool->flat_size = pool->flat_flow_size = 4;
		++pool->generation;
		return 0;
	}
	/* read every page, and leave out the flipbooks that can't be read */
	int largest = 0, largest_flow = 0;
	for (int i = 0, n = 0, m = 0; i < count; ++i) {
		const AeronFlatFlipbook* flat = sources[i].flat;
		PoolBook*                book = &pool->books[i];
		if (!flat && !book->flat_file)
			continue;
		first[i] = n, first_flow[i] = m;
		int         page_count = 0, flow_count = 0, ok;
		const char* name;
		if (flat) {
			name       = flat->name ? flat->name : "a flat flipbook";
			page_count = flat->page_count > 0 ? flat->page_count : 0;
			ok         = flat->page_count > 0 && flat->pages;
			for (int p = 0; ok && p < flat->page_count; ++p)
				ok = open_flat_page(&flat->pages[p], name, &pages[n + p]);
			if (ok && !flat_frames_fit(flat, &pages[n])) {
				Aeron_LogError(POOL_LOG, "%s: it has no pictures, or a picture that isn't on its pages",
							   name);
				ok = 0;
			}
		} else {
			name       = sources[i].yaml_path ? sources[i].yaml_path : "a flat flipbook";
			page_count = book->flat_file->pages;
			flow_count = book->flows ? book->flat_file->flow_pages : 0;
			ok         = open_flat_file(&sources[i], book, &files[i], &pages[n], &flows[m]);
		}
		for (int p = 0; ok && p < page_count; ++p) {
			largest = pages[n + p].width > largest ? pages[n + p].width : largest;
			largest = pages[n + p].height > largest ? pages[n + p].height : largest;
		}
		for (int p = 0; ok && p < flow_count; ++p)
			largest_flow = flows[m + p].width > largest_flow ? flows[m + p].width : largest_flow;
		if (!ok) {
			for (int p = 0; p < page_count; ++p)
				close_flat_page(&pages[n + p]);
			close_flat_file(&files[i]);
			Aeron_LogError(POOL_LOG, "%s is left out", name);
		}
		book->flat = ok;
		n += page_count, m += flow_count;
	}
	/* the places and the arrays: the pages on whole blocks at each kept level, the flows on whole blocks */
	FlatPlacer placer = { .layer_size = round_up(largest > 0 ? largest : 1, FLAT_STEP), .step = FLAT_STEP };
	FlatPlacer flow_placer = { .layer_size = round_up(largest_flow > 0 ? largest_flow : 1, 4), .step = 4 };
	int        ok          = 1;
	for (int i = 0; ok && i < count; ++i) {
		const PoolBook* book = &pool->books[i];
		if (!book->flat)
			continue;
		const int page_count = sources[i].flat ? sources[i].flat->page_count : book->flat_file->pages;
		const int flow_count = sources[i].flat || !book->flows ? 0 : book->flat_file->flow_pages;
		for (int p = 0; ok && p < page_count; ++p)
			ok = flat_place(&placer, pages[first[i] + p].width, pages[first[i] + p].height,
							&pages[first[i] + p].place);
		for (int p = 0; ok && p < flow_count; ++p)
			ok = flat_place(&flow_placer, flows[first_flow[i] + p].width, flows[first_flow[i] + p].height,
							&flows[first_flow[i] + p].place);
	}
	if (!ok)
		Aeron_LogError(POOL_LOG, "the flat flipbooks need more than %d layers", POOL_MAX_LAYERS);
	ok = ok &&
		 make_flat_array(&pool->flat, &pool->flat_size, &placer, AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB,
						 AERON_FLAT_PAGE_LEVELS, "flipbook pool's flat pages") &&
		 make_flat_array(&pool->flat_flows, &pool->flat_flow_size, &flow_placer,
						 AERON_TEXTURE_FORMAT_BC5_RG_UNORM, 1, "flipbook pool's flat flows");
	/* each page to its place */
	AeronCommandBuffer* cmd =
		ok && (placer.layers > 0 || flow_placer.layers > 0) ? Aeron_AcquireCommandBuffer() : NULL;
	ok = ok && (cmd || (placer.layers == 0 && flow_placer.layers == 0));
	for (int i = 0; ok && cmd && i < count; ++i) {
		const PoolBook* book = &pool->books[i];
		if (!book->flat)
			continue;
		const int page_count = sources[i].flat ? sources[i].flat->page_count : book->flat_file->pages;
		const int flow_count = sources[i].flat || !book->flows ? 0 : book->flat_file->flow_pages;
		for (int p = 0; ok && p < page_count; ++p)
			ok = upload_flat_page(cmd, pool->flat, &pages[first[i] + p]);
		for (int p = 0; ok && p < flow_count; ++p)
			ok = upload_flat_page(cmd, pool->flat_flows, &flows[first_flow[i] + p]);
	}
	if (cmd && ok)
		ok = Aeron_SubmitCommandBuffer(cmd);
	else if (cmd)
		Aeron_CancelCommandBuffer(cmd);
	/* the frames, after the six-way frames */
	int frame = pool->sixway_frames;
	for (int i = 0; ok && i < count; ++i) {
		PoolBook* book = &pool->books[i];
		if (!book->flat)
			continue;
		const AeronFlatFlipbook* flat = sources[i].flat;
		book->first_frame             = frame;
		book->fire_peak               = 0.0f;
		if (flat) {
			/* in memory: no times, no flows, each picture its own size */
			book->frames = flat->frame_count, book->pixels = book->height = 0;
			book->timed = book->flows = 0;
			book->duration = 0.0f, book->brightness = 1.0f, book->flow_scale = 0.0f;
			for (int f = 0; f < flat->frame_count; ++f, ++frame) {
				const AeronFlatFrame* source  = &flat->frames[f];
				const int             rect[4] = { source->x, source->y, source->width, source->height };
				const FlatPageLoad*   page    = &pages[first[i] + source->page];
				FlipbookFrameGPU*     entry   = &pool->frame_crops[frame];
				memset(entry, 0, sizeof *entry);
				place_flat_crop(&pages[first[i]], source->page, rect, page->levels, entry->crop);
				entry->box[2] = (float)source->width, entry->box[3] = (float)source->height;
				entry->time[0] = (float)f, entry->time[1] = (float)source->width,
				entry->time[2]     = (float)source->height;
				pool->times[frame] = (float)f;
			}
			continue;
		}
		/* a flat flipbook file: its times, crops and flows */
		const AeronSixwayFlipbook* a = book->flat_file;
		book->frames = a->frames, book->pixels = a->pixels, book->height = a->height;
		book->timed    = 1;
		book->duration = a->duration, book->brightness = a->brightness;
		book->box_px     = a->box_px;
		book->flow_scale = book->flows ? a->flow_range * (float)a->pixels : 0.0f;
		const int levels = a->levels > AERON_FLAT_PAGE_LEVELS ? AERON_FLAT_PAGE_LEVELS : a->levels;
		for (int f = 0; f < a->frames; ++f, ++frame) {
			const SixFrame*   source = &a->frame[f];
			FlipbookFrameGPU* entry  = &pool->frame_crops[frame];
			memset(entry, 0, sizeof *entry);
			place_flat_crop(&pages[first[i]], source->page, source->rect, levels, entry->crop);
			if (source->page >= 0) {
				entry->box[0] = (float)source->at[0], entry->box[1] = (float)source->at[1];
				entry->box[2] = (float)source->rect[2], entry->box[3] = (float)source->rect[3];
			}
			if (book->flows && source->flow_page >= 0) {
				place_flat_crop(&flows[first_flow[i]], source->flow_page, source->flow_rect, 1, entry->flow);
				entry->flow_box[0] = (float)source->flow_at[0],
				entry->flow_box[1] = (float)source->flow_at[1];
				entry->flow_box[2] = (float)source->flow_rect[2],
				entry->flow_box[3] = (float)source->flow_rect[3];
			}
			entry->time[0] = source->time, entry->time[1] = (float)a->pixels,
			entry->time[2]     = (float)a->height;
			pool->times[frame] = source->time;
		}
	}
	for (int p = 0; p < total_pages; ++p)
		close_flat_page(&pages[p]);
	for (int i = 0; i < count; ++i)
		close_flat_file(&files[i]);
	free(pages), free(flows), free(files), free(first), free(first_flow);
	if (!ok) {
		for (int i = 0; i < count; ++i)
			pool->books[i].flat = 0;
		frame = pool->sixway_frames;
		AeronTexture* made[2] = { pool->flat, pool->flat_flows };
		for (int k = 0; k < 2; ++k)
			if (made[k])
				Aeron_DestroyTexture(made[k]);
		pool->flat = pool->flat_flows = NULL;
	}
	pool->frame_count = frame;
	if (!pool->flat) {
		pool->flat      = empty_array("flipbook pool's flat pages, none");
		pool->flat_size = 4;
	}
	if (!pool->flat_flows) {
		pool->flat_flows     = empty_array("flipbook pool's flat flows, none");
		pool->flat_flow_size = 4;
	}
	++pool->generation;
	return ok && pool->flat && pool->flat_flows;
}

/* ---- the tables ---- */

/* Makes the tables of the frames and of the flipbooks again, from what the pool has on the CPU, and uploads them
 * with `cmd`. */
static int upload_tables(AeronFlipbookPool* pool, AeronCommandBuffer* cmd) {
	FlipbookGPU* books = calloc((size_t)pool->count, sizeof *books);
	if (!books)
		return 0;
	for (int i = 0; i < pool->count; ++i) {
		const PoolBook*               book = &pool->books[i];
		const AeronSixwayFlipbook* a    = book->asset;
		FlipbookGPU*                  gpu  = &books[i];
		gpu->frames[0] = (uint32_t)book->first_frame, gpu->frames[1] = (uint32_t)book->frames;
		gpu->frames[2] = (uint32_t)book->pixels, gpu->frames[3] = (uint32_t)i;
		if (book->flat) {
			gpu->values[0] = book->flow_scale;
			gpu->values[3] = book->brightness;
			continue;
		}
		if (!a)
			continue;
		const int treated = a->treatment.on && a->treatment_tables.grade && a->treatment_tables.saturation;
		gpu->values[0]    = a->flow_range * (float)a->pixels;
		gpu->values[1]    = treated ? 1.0f : 0.0f;
		gpu->values[2]    = AeronColourTreatment_Exposure(&a->treatment);
		for (int t = 0; t < 3; ++t)
			gpu->treatment_weights[t] = a->treatment.weights[t];
		memcpy(gpu->treatment_range, a->treatment_tables.range, sizeof gpu->treatment_range);
	}
	if (pool->frames)
		Aeron_DestroyBuffer(pool->frames);
	if (pool->flipbooks)
		Aeron_DestroyBuffer(pool->flipbooks);
	const int      frames      = pool->frame_count > 0 ? pool->frame_count : 1;
	const uint32_t frame_bytes = (uint32_t)((size_t)frames * sizeof(FlipbookFrameGPU));
	const uint32_t book_bytes  = (uint32_t)((size_t)pool->count * sizeof *books);
	if (pool->frame_count == 0)
		memset(pool->frame_crops, 0, sizeof *pool->frame_crops);
	pool->frames    = Aeron_CreateBuffer(&(AeronBufferDesc) {
		   .size = frame_bytes, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "flipbook pool's frames" });
	pool->flipbooks = Aeron_CreateBuffer(&(AeronBufferDesc) {
		.size = book_bytes, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "flipbook pool's flipbooks" });
	const int ok = pool->frames && pool->flipbooks &&
				   Aeron_UploadBufferDataCmd(cmd, pool->frames, 0, pool->frame_crops, frame_bytes) &&
				   Aeron_UploadBufferDataCmd(cmd, pool->flipbooks, 0, books, book_bytes);
	free(books);
	return ok;
}

AeronFlipbookPool* AeronFlipbookPool_Load(const AeronFlipbookPoolSource* sources, int count) {
	if (!sources || count < 1) {
		Aeron_LogError(POOL_LOG, "a pool needs at least one flipbook");
		return NULL;
	}
	AeronFlipbookPool* pool = calloc(1, sizeof *pool);
	if (!pool)
		return NULL;
	pool->count                       = count;
	pool->books                       = calloc((size_t)count, sizeof *pool->books);
	char(*map_paths)[MAP_COUNT][512]  = calloc((size_t)count, sizeof *map_paths);
	int*                first_place   = calloc((size_t)count * 3, sizeof *first_place);
	PoolPlace*          pages         = NULL;
	AeronCommandBuffer* cmd           = NULL;
	int                 ok            = pool->books && map_paths && first_place;
	int                 flat_count    = 0;
	for (int i = 0; i < count; ++i)
		flat_count += sources[i].flat != NULL;

	/* the flipbook files' descriptions, and the six-way ones' cells; the six-way flipbooks whose pages can't
	 * share the first one's arrays are left out. A flat flipbook file is kept for load_flat. */
	const AeronSixwayFlipbook* first = NULL;
	cmd                                 = ok ? Aeron_AcquireCommandBuffer() : NULL;
	ok                                  = ok && cmd;
	for (int i = 0; ok && i < count; ++i) {
		if (sources[i].flat || !sources[i].yaml_path)
			continue;
		AeronSixwayFlipbook* a =
			AeronSixwayInternal_Read(sources[i].vfs, sources[i].root, sources[i].yaml_path, cmd, map_paths[i]);
		if (a && a->flat) {
			PoolBook* book       = &pool->books[i];
			book->flat_file         = a;
			book->flows          = a->flow_pages > 0;
			book->flat_maps[0] = copy_string(map_paths[i][0]);
			book->flat_maps[1] = copy_string(map_paths[i][MAP_FLOW]);
			if (!book->flat_maps[0] || !book->flat_maps[1]) {
				AeronSixwayInternal_Free(a);
				book->flat_file = NULL;
			}
			flat_count += book->flat_file != NULL;
			continue;
		}
		if (a && !pool_fits(a, first ? first : a)) {
			Aeron_LogError(POOL_LOG,
						   "%s: its mip levels or page sizes aren't as effect_bake sixway writes them, or differ from the "
						   "pool's first flipbook's, so it's left out",
						   sources[i].yaml_path);
			AeronSixwayInternal_Free(a);
			a = NULL;
		}
		pool->books[i].asset = a;
		first                = first ? first : a;
	}
	ok  = ok && Aeron_SubmitCommandBuffer(cmd);
	cmd = NULL;
	if (ok && !first && flat_count == 0) {
		Aeron_LogError(POOL_LOG, "none of the pool's %d flipbooks can be loaded", count);
		ok = 0;
	}

	/* the pages' places: the pages, then the fire's, then the flow's, flipbook after flipbook */
	int total_pages[3] = { 0, 0, 0 };
	for (int i = 0; ok && i < count; ++i) {
		const AeronSixwayFlipbook* a = pool->books[i].asset;
		if (!a)
			continue;
		pool->page_size = a->page_size > pool->page_size ? a->page_size : pool->page_size;
		total_pages[0] += a->pages, total_pages[1] += a->fire_pages, total_pages[2] += a->flow_pages;
	}
	if (ok) {
		pool->levels    = first ? first->levels : 1;
		pool->page_size = first ? pool->page_size : 4;
		pool->flow_size = first ? pool->page_size / 4 : 4;
		pages           = calloc((size_t)(total_pages[0] + total_pages[1] + total_pages[2] + 1), sizeof *pages);
		ok              = pages != NULL;
	}
	PoolPlacer placers[3] = { { .layer_size = pool->page_size },
							  { .layer_size = pool->page_size },
							  { .layer_size = pool->flow_size } };
	for (int i = 0, n = 0; ok && i < count; ++i) {
		const AeronSixwayFlipbook* a = pool->books[i].asset;
		if (!a)
			continue;
		const int kind_pages[3] = { a->pages, a->fire_pages, a->flow_pages };
		const int sizes[3]      = { a->page_size, a->page_size, a->flow_size };
		for (int kind = 0; ok && kind < 3; ++kind) {
			first_place[i * 3 + kind] = n;
			for (int p = 0; ok && p < kind_pages[kind]; ++p)
				ok = pool_place(&placers[kind], sizes[kind], &pages[n++]);
		}
		if (!ok)
			Aeron_LogError(POOL_LOG, "the pool needs more than %d layers", POOL_MAX_LAYERS);
	}

	/* each six-way flipbook's maps, uploaded straight to their places, one command buffer per flipbook */
	for (int i = 0; ok && i < count; ++i) {
		if (!pool->books[i].asset)
			continue;
		cmd = Aeron_AcquireCommandBuffer();
		ok  = cmd != NULL;
		int uploaded = 1;
		for (int m = 0; ok && uploaded && m < MAP_COUNT; ++m) {
			const int kind = map_kind(m);
			uploaded = upload_map(pool, i, &sources[i], map_paths[i][m], m, &pages[first_place[i * 3 + kind]],
								  placers[kind].layers, cmd);
		}
		ok  = ok && Aeron_SubmitCommandBuffer(cmd);
		cmd = NULL;
		if (ok && !uploaded)
			leave_out(pool, i);
	}
	/* without a six-way flipbook, an array of nothing for each map */
	for (int m = 0; ok && m < MAP_COUNT; ++m) {
		if (!pool->maps[m] && first)
			ok = 0;
		else if (!pool->maps[m])
			ok = (pool->maps[m] = empty_array("flipbook pool, no six-way flipbook")) != NULL;
	}

	/* the colour treatments' tables, a layer for each flipbook */
	const AeronTextureDesc table_desc[2] = {
		{ .width = AERON_TREATMENT_GRADE_SIZE, .height = 1 },
		{ .width = AERON_TREATMENT_SAT_SIZE, .height = AERON_TREATMENT_SAT_SIZE },
	};
	AeronTexture** tables[2] = { &pool->grade, &pool->saturation };
	for (int t = 0; ok && t < 2; ++t) {
		AeronTextureDesc desc = table_desc[t];
		desc.mip_count        = 1;
		desc.format           = AERON_TEXTURE_FORMAT_R16_FLOAT;
		desc.usage            = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST;
		desc.layer_count      = count;
		desc.debug_name       = "flipbook pool's colour treatments";
		*tables[t]            = Aeron_CreateTexture(&desc);
		ok                    = *tables[t] != NULL;
	}
	cmd = ok ? Aeron_AcquireCommandBuffer() : NULL;
	ok  = ok && cmd;
	for (int i = 0; ok && i < count; ++i) {
		const AeronSixwayFlipbook* a       = pool->books[i].asset;
		const int                     treated = a && a->treatment.on && a->treatment_tables.grade && a->treatment_tables.saturation;
		for (int t = 0; ok && treated && t < 2; ++t)
			ok = Aeron_CopyTextureCmd(cmd, &(AeronTextureCopyDesc) {
				.source            = t == 0 ? a->treatment_tables.grade : a->treatment_tables.saturation,
				.destination       = *tables[t],
				.destination_layer = (uint32_t)i,
				.width             = (uint32_t)table_desc[t].width,
				.height            = (uint32_t)table_desc[t].height,
			});
	}

	/* the six-way frames */
	int total_frames = 0;
	for (int i = 0; ok && i < count; ++i)
		total_frames += pool->books[i].asset ? pool->books[i].asset->frames : 0;
	if (ok) {
		pool->times       = calloc((size_t)(total_frames + 1), sizeof *pool->times);
		pool->frame_crops = calloc((size_t)(total_frames + 1), sizeof *pool->frame_crops);
		ok                = pool->times && pool->frame_crops;
	}
	for (int i = 0, frame = 0; ok && i < count; ++i) {
		AeronSixwayFlipbook* a = pool->books[i].asset;
		if (!a)
			continue;
		const PoolPlace* places[3] = { &pages[first_place[i * 3]], &pages[first_place[i * 3 + 1]],
									   &pages[first_place[i * 3 + 2]] };
		for (int f = 0; f < a->frames; ++f) {
			const SixFrame* source = &a->frame[f];
			FlipbookFrameGPU*   entry  = &pool->frame_crops[frame + f];
			place_crop(places[0], source->page, source->rect, entry->crop);
			entry->box[0] = (float)source->at[0], entry->box[1] = (float)source->at[1];
			entry->box[2] = (float)source->rect[2], entry->box[3] = (float)source->rect[3];
			place_crop(places[1], source->fire_page, source->fire_rect, entry->fire);
			entry->fire_box[0] = (float)source->fire_at[0], entry->fire_box[1] = (float)source->fire_at[1];
			entry->fire_box[2] = (float)source->fire_rect[2], entry->fire_box[3] = (float)source->fire_rect[3];
			place_crop(places[2], source->flow_page, source->flow_rect, entry->flow);
			if (source->flow_page >= 0) {
				entry->flow_box[0] = (float)source->flow_at[0], entry->flow_box[1] = (float)source->flow_at[1];
				entry->flow_box[2] = (float)source->flow_rect[2], entry->flow_box[3] = (float)source->flow_rect[3];
			}
			entry->time[0]         = source->time;
			pool->times[frame + f] = source->time;
		}
		PoolBook* book    = &pool->books[i];
		book->first_frame = frame, book->frames = a->frames, book->pixels = a->pixels;
		book->duration = a->duration, book->fire_peak = a->fire_peak;
		a->pool       = pool;
		a->pool_index = i;
		frame += a->frames;
	}
	pool->sixway_frames = total_frames;
	pool->frame_count   = total_frames;

	/* the flat flipbooks, after the six-way ones, then the tables of the frames and of the flipbooks */
	if (cmd && ok)
		ok = Aeron_SubmitCommandBuffer(cmd);
	else if (cmd)
		Aeron_CancelCommandBuffer(cmd);
	cmd = NULL;
	if (ok)
		ok = load_flat(pool, sources, count) || flat_count == 0 || first;
	if (ok && !first && pool->frame_count == pool->sixway_frames) {
		Aeron_LogError(POOL_LOG, "none of the pool's %d flipbooks can be loaded", count);
		ok = 0;
	}
	cmd = ok ? Aeron_AcquireCommandBuffer() : NULL;
	ok  = ok && cmd && upload_tables(pool, cmd);
	if (cmd && ok)
		ok = Aeron_SubmitCommandBuffer(cmd);
	else if (cmd)
		Aeron_CancelCommandBuffer(cmd);
	free(map_paths);
	free(first_place);
	free(pages);
	if (!ok) {
		Aeron_LogError(POOL_LOG, "the pool of %d flipbooks can't be made", count);
		AeronFlipbookPool_Destroy(pool);
		return NULL;
	}
	return pool;
}

int AeronFlipbookPool_LoadFlat(AeronFlipbookPool* pool, const AeronFlipbookPoolSource* sources, int count) {
	if (!pool || !sources || count != pool->count) {
		Aeron_LogError(POOL_LOG, "the flat flipbooks are loaded again with as many sources as the pool has");
		return 0;
	}
	const int           loaded = load_flat(pool, sources, count);
	AeronCommandBuffer* cmd    = Aeron_AcquireCommandBuffer();
	int                 ok     = cmd && upload_tables(pool, cmd);
	if (cmd && ok)
		ok = Aeron_SubmitCommandBuffer(cmd);
	else if (cmd)
		Aeron_CancelCommandBuffer(cmd);
	if (!ok)
		Aeron_LogError(POOL_LOG, "the pool's tables can't be made again");
	return loaded && ok;
}

void AeronFlipbookPool_Destroy(AeronFlipbookPool* pool) {
	if (!pool)
		return;
	for (int m = 0; m < MAP_COUNT; ++m)
		if (pool->maps[m])
			Aeron_DestroyTexture(pool->maps[m]);
	if (pool->flat)
		Aeron_DestroyTexture(pool->flat);
	if (pool->flat_flows)
		Aeron_DestroyTexture(pool->flat_flows);
	if (pool->grade)
		Aeron_DestroyTexture(pool->grade);
	if (pool->saturation)
		Aeron_DestroyTexture(pool->saturation);
	AeronBuffer* buffers[] = { pool->frames, pool->flipbooks };
	for (size_t i = 0; i < sizeof buffers / sizeof buffers[0]; ++i)
		if (buffers[i])
			Aeron_DestroyBuffer(buffers[i]);
	for (int i = 0; pool->books && i < pool->count; ++i) {
		AeronSixwayInternal_Free(pool->books[i].asset);
		AeronSixwayInternal_Free(pool->books[i].flat_file);
		free(pool->books[i].flat_maps[0]);
		free(pool->books[i].flat_maps[1]);
	}
	free(pool->books);
	free(pool->times);
	free(pool->frame_crops);
	free(pool);
}

const AeronSixwayFlipbook* AeronFlipbookPool_Flipbook(const AeronFlipbookPool* pool, int flipbook) {
	return pool && flipbook >= 0 && flipbook < pool->count ? pool->books[flipbook].asset : NULL;
}

int AeronFlipbookPool_IsFlat(const AeronFlipbookPool* pool, int flipbook) {
	return pool && flipbook >= 0 && flipbook < pool->count && pool->books[flipbook].flat;
}

int AeronFlipbookPool_FrameCount(const AeronFlipbookPool* pool, int flipbook) {
	return AeronFlipbookPool_Flipbook(pool, flipbook) || AeronFlipbookPool_IsFlat(pool, flipbook)
			   ? pool->books[flipbook].frames
			   : 0;
}

float AeronFlipbookPool_Duration(const AeronFlipbookPool* pool, int flipbook) {
	return AeronFlipbookPool_Flipbook(pool, flipbook) || AeronFlipbookPool_IsFlat(pool, flipbook)
			   ? pool->books[flipbook].duration
			   : 0.0f;
}

int AeronFlipbookPool_PictureSize(const AeronFlipbookPool* pool, int flipbook, int picture, int* width,
								  int* height) {
	if (!AeronFlipbookPool_IsFlat(pool, flipbook) || picture < 0 || picture >= pool->books[flipbook].frames)
		return 0;
	const FlipbookFrameGPU* frame = &pool->frame_crops[pool->books[flipbook].first_frame + picture];
	*width = (int)frame->time[1], *height = (int)frame->time[2];
	return 1;
}

int AeronFlipbookPool_BoxSize(const AeronFlipbookPool* pool, int flipbook) {
	return AeronFlipbookPool_IsFlat(pool, flipbook) ? pool->books[flipbook].box_px : 0;
}

float AeronFlipbookPool_Brightness(const AeronFlipbookPool* pool, int flipbook) {
	return AeronFlipbookPool_IsFlat(pool, flipbook) ? pool->books[flipbook].brightness : 1.0f;
}

SixTimes AeronFlipbookPoolInternal_Times(const AeronFlipbookPool* pool, int flipbook) {
	const PoolBook* book = &pool->books[flipbook];
	if (book->asset)
		return AeronSixwayInternal_Times(book->asset);
	/* without times, its frames are at 0, 1, 2... and it lasts its number of pictures */
	return (SixTimes) { &pool->times[book->first_frame], sizeof(float), book->frames,
						book->timed ? book->duration : (float)book->frames, !book->flows };
}
