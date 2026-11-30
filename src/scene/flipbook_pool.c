/*
 * Pools of six-way flipbooks (aeron/scene/flipbook_pool.h).
 *
 * Loading a pool reads each flipbook's description and cells, places all
 * their pages in the arrays, then uploads each page straight from its KTX2
 * file to its place. Pages are powers of two, so pages smaller than the
 * pool's largest share a layer: four of half its size, sixteen of a
 * quarter. The first file of each map gives its array's format. Each
 * frame's crops are moved by their page's place, in a table of every
 * flipbook's frames, kept on the CPU too for the six-way sprites. Another
 * table holds each flipbook's first frame, picture size, flow range and
 * colour treatment, whose two lookup textures become layers of arrays.
 */

#include "flipbook_pool_internal.h"

#include "aeron/log.h"

#include <stdlib.h>
#include <string.h>

#define POOL_LOG "aeron.flipbooks"
/* The most layers of a pool's texture array. */
#define POOL_MAX_LAYERS 2048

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

/* Whether flipbook `a`'s pages fit a pool whose first flipbook is `first`: the same mip levels, and pages that can
 * share layers (a power of two, whole blocks at every level) with flow pages a quarter of their size. */
static int pool_fits(const AeronSixwayEffectAsset* a, const AeronSixwayEffectAsset* first) {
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
	AeronSixwayEffectAsset* a     = pool->books[i].asset;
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
	FlipbookGPU*    books         = NULL;
	AeronCommandBuffer* cmd           = NULL;
	int                 ok            = pool->books && map_paths && first_place;

	/* the flipbooks' descriptions and cells; those whose pages can't share the first one's arrays are left out */
	const AeronSixwayEffectAsset* first = NULL;
	cmd                                 = ok ? Aeron_AcquireCommandBuffer() : NULL;
	ok                                  = ok && cmd;
	for (int i = 0; ok && i < count; ++i) {
		AeronSixwayEffectAsset* a =
			AeronSixwayInternal_Read(sources[i].vfs, sources[i].root, sources[i].yaml_path, cmd, map_paths[i]);
		if (a && !pool_fits(a, first ? first : a)) {
			Aeron_LogError(POOL_LOG,
						   "%s: its mip levels or page sizes aren't as volume_bake sixway writes them, or differ from the "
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
	if (ok && !first) {
		Aeron_LogError(POOL_LOG, "none of the pool's %d flipbooks can be loaded", count);
		ok = 0;
	}

	/* the pages' places: the pages, then the fire's, then the flow's, flipbook after flipbook */
	int total_pages[3] = { 0, 0, 0 };
	for (int i = 0; ok && i < count; ++i) {
		const AeronSixwayEffectAsset* a = pool->books[i].asset;
		if (!a)
			continue;
		pool->page_size = a->page_size > pool->page_size ? a->page_size : pool->page_size;
		total_pages[0] += a->pages, total_pages[1] += a->fire_pages, total_pages[2] += a->flow_pages;
	}
	if (ok) {
		pool->levels    = first->levels;
		pool->flow_size = pool->page_size / 4;
		pages           = calloc((size_t)(total_pages[0] + total_pages[1] + total_pages[2]), sizeof *pages);
		ok              = pages != NULL;
	}
	PoolPlacer placers[3] = { { .layer_size = pool->page_size },
							  { .layer_size = pool->page_size },
							  { .layer_size = pool->flow_size } };
	for (int i = 0, n = 0; ok && i < count; ++i) {
		const AeronSixwayEffectAsset* a = pool->books[i].asset;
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

	/* each flipbook's maps, uploaded straight to their places, one command buffer per flipbook */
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
	for (int m = 0; ok && m < MAP_COUNT; ++m)
		ok = pool->maps[m] != NULL;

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
		const AeronSixwayEffectAsset* a       = pool->books[i].asset;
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

	/* the tables of the frames and of the flipbooks */
	int total_frames = 0;
	for (int i = 0; ok && i < count; ++i)
		total_frames += pool->books[i].asset ? pool->books[i].asset->frames : 0;
	if (ok) {
		pool->times       = calloc((size_t)total_frames, sizeof *pool->times);
		pool->frame_crops = calloc((size_t)total_frames, sizeof *pool->frame_crops);
		books             = calloc((size_t)count, sizeof *books);
		ok                = pool->times && pool->frame_crops && books;
	}
	for (int i = 0, frame = 0; ok && i < count; ++i) {
		AeronSixwayEffectAsset* a = pool->books[i].asset;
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
		const int        treated = a->treatment.on && a->treatment_tables.grade && a->treatment_tables.saturation;
		FlipbookGPU* gpu     = &books[i];
		gpu->frames[0] = (uint32_t)frame, gpu->frames[1] = (uint32_t)a->frames;
		gpu->frames[2] = (uint32_t)a->pixels, gpu->frames[3] = (uint32_t)i;
		gpu->values[0] = a->flow_range * (float)a->pixels;
		gpu->values[1] = treated ? 1.0f : 0.0f;
		gpu->values[2] = AeronColourTreatment_Exposure(&a->treatment);
		for (int t = 0; t < 3; ++t)
			gpu->treatment_weights[t] = a->treatment.weights[t];
		memcpy(gpu->treatment_range, a->treatment_tables.range, sizeof gpu->treatment_range);
		a->pool       = pool;
		a->pool_index = i;
		frame += a->frames;
	}
	if (ok) {
		const uint32_t frame_bytes = (uint32_t)((size_t)(total_frames > 0 ? total_frames : 1) * sizeof(FlipbookFrameGPU));
		const uint32_t book_bytes  = (uint32_t)((size_t)count * sizeof *books);
		pool->frames               = Aeron_CreateBuffer(&(AeronBufferDesc) {
			 .size = frame_bytes, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "flipbook pool's frames" });
		pool->flipbooks = Aeron_CreateBuffer(&(AeronBufferDesc) {
			.size = book_bytes, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "flipbook pool's flipbooks" });
		ok = pool->frames && pool->flipbooks && total_frames > 0 &&
			 Aeron_UploadBufferDataCmd(cmd, pool->frames, 0, pool->frame_crops, frame_bytes) &&
			 Aeron_UploadBufferDataCmd(cmd, pool->flipbooks, 0, books, book_bytes);
	}
	if (cmd && ok)
		ok = Aeron_SubmitCommandBuffer(cmd);
	else if (cmd)
		Aeron_CancelCommandBuffer(cmd);
	free(map_paths);
	free(first_place);
	free(pages);
	free(books);
	if (!ok) {
		Aeron_LogError(POOL_LOG, "the pool of %d flipbooks can't be made", count);
		AeronFlipbookPool_Destroy(pool);
		return NULL;
	}
	return pool;
}

void AeronFlipbookPool_Destroy(AeronFlipbookPool* pool) {
	if (!pool)
		return;
	for (int m = 0; m < MAP_COUNT; ++m)
		if (pool->maps[m])
			Aeron_DestroyTexture(pool->maps[m]);
	if (pool->grade)
		Aeron_DestroyTexture(pool->grade);
	if (pool->saturation)
		Aeron_DestroyTexture(pool->saturation);
	AeronBuffer* buffers[] = { pool->frames, pool->flipbooks };
	for (size_t i = 0; i < sizeof buffers / sizeof buffers[0]; ++i)
		if (buffers[i])
			Aeron_DestroyBuffer(buffers[i]);
	for (int i = 0; pool->books && i < pool->count; ++i)
		AeronSixwayInternal_Free(pool->books[i].asset);
	free(pool->books);
	free(pool->times);
	free(pool->frame_crops);
	free(pool);
}

const AeronSixwayEffectAsset* AeronFlipbookPool_Flipbook(const AeronFlipbookPool* pool, int flipbook) {
	return pool && flipbook >= 0 && flipbook < pool->count ? pool->books[flipbook].asset : NULL;
}

float AeronFlipbookPool_Duration(const AeronFlipbookPool* pool, int flipbook) {
	return AeronFlipbookPool_Flipbook(pool, flipbook) ? pool->books[flipbook].duration : 0.0f;
}
