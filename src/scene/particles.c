/*
 * Particles (aeron/scene/particles.h): the pool of flipbooks and the rings
 * of birth records.
 *
 * The pool copies its flipbooks' pages, fire pages and flow pages into
 * shared texture arrays, one per map, on the GPU, as compressed blocks.
 * Pages are powers of two, so pages smaller than the pool's largest share a
 * layer: four of half its size, sixteen of a quarter. Each frame's crops
 * are moved by their page's place, in a table of every flipbook's frames,
 * kept on the CPU too for the six-way sprites. Another table holds each
 * flipbook's first frame, picture size, flow range and colour treatment,
 * whose two lookup textures become layers of arrays, and the cells of all
 * the flipbooks follow each other in one buffer.
 *
 * A ring keeps a copy of its records on the CPU, the time each one dies, and
 * the slots written since its last upload. The records from the oldest one
 * still alive to the newest may be alive; the oldest moves on as particles
 * die, so a ring that empties costs nothing. The first birth after the ring
 * was empty sets its epoch, and records keep their times as floats from it.
 *
 * Once per frame (AeronScene_PrepareFrame), each ring of the frame uploads
 * the records written since the last frame, in two pieces when they wrap,
 * and its looks when they changed. In each view, the depth prepass stamps
 * the motion of the particles where they're at least half opaque
 * (scene_particles_vel.vert/.frag), and the explosions' image sorts and
 * draws them with the six-way sprites (explosions.c).
 */

#include "particles_internal.h"

#include "aeron/log.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PART_LOG "aeron.particles"
/* The most layers of a pool's texture array. */
#define POOL_MAX_LAYERS 2048

/* The flipbook map each pool array is copied from. */
static const int POOL_SOURCE[POOL_MAPS] = { MAP_RESPONSES_A, MAP_RESPONSES_B, MAP_COLOUR, MAP_DEPTH, MAP_FIRE, MAP_FLOW };

typedef char PartRecordSize[sizeof(PartRecordGPU) == 80 ? 1 : -1];
typedef char PartLookSize[sizeof(PartLookGPU) == 208 ? 1 : -1];

/* ---- the pool ---- */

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

/* Whether flipbook `a` fits a pool of `first`'s formats and mip levels. */
int AeronParticlePool_Fits(const AeronSixwayEffectAsset* a, const AeronSixwayEffectAsset* first) {
	if (!a || !first || !first->maps[POOL_SOURCE[0]])
		return 0;
	int ok = a->levels == first->levels && a->flow_size * 4 == a->page_size && power_of_two(a->page_size) &&
			 (a->page_size >> (a->levels - 1)) % 4 == 0 && a->flow_size % 4 == 0 && a->cell_rects;
	for (int m = 0; ok && m < POOL_MAPS; ++m)
		ok = a->maps[POOL_SOURCE[m]] && first->maps[POOL_SOURCE[m]] &&
			 Aeron_TextureGetFormat(a->maps[POOL_SOURCE[m]]) == Aeron_TextureGetFormat(first->maps[POOL_SOURCE[m]]);
	return ok;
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

AeronParticlePool* AeronParticlePool_Create(const AeronSixwayEffectAsset* const* flipbooks, int count) {
	if (!flipbooks || count < 1) {
		Aeron_LogError(PART_LOG, "a pool needs at least one flipbook");
		return NULL;
	}
	for (int i = 0; i < count; ++i)
		if (!AeronParticlePool_Fits(flipbooks[i], flipbooks[0])) {
			Aeron_LogError(PART_LOG,
						   "flipbook %d can't join the pool: its maps' formats or mip levels differ from the first "
						   "one's, its pages aren't as volume_bake sixway writes them, or another pool has its pages",
						   i);
			return NULL;
		}
	AeronParticlePool* pool = calloc(1, sizeof *pool);
	if (!pool)
		return NULL;
	pool->count  = count;
	pool->levels = flipbooks[0]->levels;
	int      total_frames = 0, total_pages = 0, total_fire = 0, total_flow = 0;
	uint32_t total_cells = 0;
	for (int i = 0; i < count; ++i) {
		const AeronSixwayEffectAsset* a = flipbooks[i];
		pool->page_size = a->page_size > pool->page_size ? a->page_size : pool->page_size;
		total_frames += a->frames;
		total_pages += a->pages, total_fire += a->fire_pages, total_flow += a->flow_pages;
		total_cells += a->cell_rect_count;
	}
	pool->flow_size   = pool->page_size / 4;
	pool->books       = calloc((size_t)count, sizeof *pool->books);
	pool->times       = calloc((size_t)total_frames, sizeof *pool->times);
	pool->frame_crops = calloc((size_t)total_frames, sizeof *pool->frame_crops);
	PoolPlace*       pages = calloc((size_t)(total_pages + total_fire + total_flow), sizeof *pages);
	PartFlipbookGPU* books = calloc((size_t)count, sizeof *books);
	uint32_t*        cells = calloc(total_cells > 0 ? total_cells : 1, sizeof *cells);
	int              ok    = pool->books && pool->times && pool->frame_crops && pages && books && cells;
	/* the pages' places: the pages, then the fire's, then the flow's, flipbook after flipbook */
	PoolPlacer placers[3] = { { .layer_size = pool->page_size },
							  { .layer_size = pool->page_size },
							  { .layer_size = pool->flow_size } };
	PoolPlace* page_place[3] = { pages, pages + total_pages, pages + total_pages + total_fire };
	for (int i = 0, n[3] = { 0, 0, 0 }; ok && i < count; ++i) {
		const AeronSixwayEffectAsset* a = flipbooks[i];
		const int counts[3] = { a->pages, a->fire_pages, a->flow_pages };
		const int sizes[3]  = { a->page_size, a->page_size, a->flow_size };
		for (int kind = 0; ok && kind < 3; ++kind)
			for (int p = 0; ok && p < counts[kind]; ++p)
				ok = pool_place(&placers[kind], sizes[kind], &page_place[kind][n[kind]++]);
		if (!ok)
			Aeron_LogError(PART_LOG, "the pool needs more than %d layers", POOL_MAX_LAYERS);
	}
	/* the arrays */
	for (int m = 0; ok && m < POOL_MAPS; ++m) {
		const int kind  = m == POOL_FIRE ? 1 : m == POOL_FLOW ? 2 : 0;
		const int flow  = kind == 2;
		const int count_layers = placers[kind].layers;
		pool->maps[m]  = Aeron_CreateTexture(&(AeronTextureDesc) {
			 .width       = flow ? pool->flow_size : pool->page_size,
			 .height      = flow ? pool->flow_size : pool->page_size,
			 .mip_count   = flow ? 1 : pool->levels,
			 .format      = Aeron_TextureGetFormat(flipbooks[0]->maps[POOL_SOURCE[m]]),
			 .usage       = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
			 .layer_count = count_layers > 0 ? count_layers : 1,
			 .debug_name  = "six-way pool",
		 });
		ok = pool->maps[m] != NULL;
	}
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
		desc.debug_name       = "six-way pool's colour treatments";
		*tables[t]            = Aeron_CreateTexture(&desc);
		ok                    = *tables[t] != NULL;
	}
	/* the copies, the frames, the cells and the flipbooks */
	AeronCommandBuffer* cmd = ok ? Aeron_AcquireCommandBuffer() : NULL;
	ok                      = ok && cmd;
	for (int i = 0, n[3] = { 0, 0, 0 }, frame = 0, cell = 0; ok && i < count; ++i) {
		const AeronSixwayEffectAsset* a         = flipbooks[i];
		const PoolPlace*              places[3] = { &page_place[0][n[0]], &page_place[1][n[1]], &page_place[2][n[2]] };
		const int                     counts[3] = { a->pages, a->fire_pages, a->flow_pages };
		for (int m = 0; ok && m < POOL_MAPS; ++m) {
			const int kind = m == POOL_FIRE ? 1 : m == POOL_FLOW ? 2 : 0;
			const int size = kind == 2 ? a->flow_size : a->page_size, levels = kind == 2 ? 1 : a->levels;
			for (int p = 0; ok && p < counts[kind]; ++p)
				for (int level = 0; ok && level < levels; ++level)
					ok = Aeron_CopyTextureCmd(cmd, &(AeronTextureCopyDesc) {
						.source                = a->maps[POOL_SOURCE[m]],
						.source_mip_level      = (uint32_t)level,
						.source_layer          = (uint32_t)p,
						.destination           = pool->maps[m],
						.destination_mip_level = (uint32_t)level,
						.destination_layer     = (uint32_t)places[kind][p].layer,
						.destination_x         = (uint32_t)(places[kind][p].x >> level),
						.destination_y         = (uint32_t)(places[kind][p].y >> level),
						.width                 = (uint32_t)(size >> level),
						.height                = (uint32_t)(size >> level),
					});
		}
		const int treated = a->treatment.on && a->treatment_tables.grade && a->treatment_tables.saturation;
		for (int t = 0; ok && treated && t < 2; ++t)
			ok = Aeron_CopyTextureCmd(cmd, &(AeronTextureCopyDesc) {
				.source            = t == 0 ? a->treatment_tables.grade : a->treatment_tables.saturation,
				.destination       = *tables[t],
				.destination_layer = (uint32_t)i,
				.width             = (uint32_t)table_desc[t].width,
				.height            = (uint32_t)table_desc[t].height,
			});
		for (int f = 0; f < a->frames; ++f) {
			const SixFrame* source = &a->frame[f];
			PartFrameGPU*   entry  = &pool->frame_crops[frame + f];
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
		memcpy(&cells[cell], a->cell_rects, (size_t)a->cell_rect_count * sizeof *cells);
		PoolBook* book    = &pool->books[i];
		book->first_frame = frame, book->frames = a->frames, book->first_cell = (uint32_t)cell;
		book->duration = a->duration, book->fire_peak = a->fire_peak, book->pixels = a->pixels;
		book->treated  = treated;
		book->exposure = AeronColourTreatment_Exposure(&a->treatment);
		for (int t = 0; t < 3; ++t)
			book->treatment_weights[t] = a->treatment.weights[t];
		memcpy(book->treatment_range, a->treatment_tables.range, sizeof book->treatment_range);
		PartFlipbookGPU* gpu = &books[i];
		gpu->frames[0] = (uint32_t)frame, gpu->frames[1] = (uint32_t)a->frames;
		gpu->frames[2] = (uint32_t)a->pixels, gpu->frames[3] = (uint32_t)i;
		gpu->values[0] = a->flow_range * (float)a->pixels;
		gpu->values[1] = treated ? 1.0f : 0.0f;
		gpu->values[2] = book->exposure;
		memcpy(gpu->treatment_weights, book->treatment_weights, sizeof book->treatment_weights);
		memcpy(gpu->treatment_range, book->treatment_range, sizeof gpu->treatment_range);
		frame += a->frames;
		cell += (int)a->cell_rect_count;
		for (int kind = 0; kind < 3; ++kind)
			n[kind] += counts[kind];
	}
	if (ok) {
		const uint32_t frame_bytes = (uint32_t)((size_t)total_frames * sizeof *pool->frame_crops);
		const uint32_t book_bytes  = (uint32_t)((size_t)count * sizeof *books);
		const uint32_t cell_bytes  = (uint32_t)((total_cells > 0 ? total_cells : 1) * sizeof *cells);
		pool->frames               = Aeron_CreateBuffer(&(AeronBufferDesc) {
			 .size = frame_bytes, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "six-way pool's frames" });
		pool->flipbooks = Aeron_CreateBuffer(&(AeronBufferDesc) {
			.size = book_bytes, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "six-way pool's flipbooks" });
		pool->cells = Aeron_CreateBuffer(&(AeronBufferDesc) {
			.size = cell_bytes, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "six-way pool's cells" });
		ok = pool->frames && pool->flipbooks && pool->cells &&
			 Aeron_UploadBufferDataCmd(cmd, pool->frames, 0, pool->frame_crops, frame_bytes) &&
			 Aeron_UploadBufferDataCmd(cmd, pool->flipbooks, 0, books, book_bytes) &&
			 Aeron_UploadBufferDataCmd(cmd, pool->cells, 0, cells, cell_bytes);
	}
	if (cmd && ok)
		ok = Aeron_SubmitCommandBuffer(cmd);
	else if (cmd)
		Aeron_CancelCommandBuffer(cmd);
	free(pages);
	free(books);
	free(cells);
	if (!ok) {
		Aeron_LogError(PART_LOG, "the pool of %d flipbooks can't be made", count);
		AeronParticlePool_Destroy(pool);
		return NULL;
	}
	return pool;
}

void AeronParticlePool_Destroy(AeronParticlePool* pool) {
	if (!pool)
		return;
	for (int m = 0; m < POOL_MAPS; ++m)
		if (pool->maps[m])
			Aeron_DestroyTexture(pool->maps[m]);
	if (pool->grade)
		Aeron_DestroyTexture(pool->grade);
	if (pool->saturation)
		Aeron_DestroyTexture(pool->saturation);
	AeronBuffer* buffers[] = { pool->frames, pool->flipbooks, pool->cells };
	for (size_t i = 0; i < sizeof buffers / sizeof buffers[0]; ++i)
		if (buffers[i])
			Aeron_DestroyBuffer(buffers[i]);
	free(pool->books);
	free(pool->times);
	free(pool->frame_crops);
	free(pool);
}

float AeronParticlePool_Duration(const AeronParticlePool* pool, int flipbook) {
	return pool && flipbook >= 0 && flipbook < pool->count ? pool->books[flipbook].duration : 0.0f;
}

/* ---- the rings ---- */

/* `f` as an IEEE half float, rounded to the nearest; past the largest half, the largest half. */
static uint32_t to_half(float f) {
	uint32_t bits;
	memcpy(&bits, &f, sizeof bits);
	const uint32_t sign = (bits >> 16) & 0x8000u;
	bits &= 0x7fffffffu;
	if (bits > 0x7f800000u)
		return sign | 0x7e00u;
	if (bits >= 0x477fe000u)
		return sign | 0x7bffu;
	if (bits < 0x38800000u) /* below the smallest normal half: a multiple of 2^-24 */
		return sign | (uint32_t)lrintf(fabsf(f) * 16777216.0f);
	const uint32_t mantissa = bits & 0x7fffffu;
	uint32_t       half     = (((bits >> 23) - 112u) << 10) | (mantissa >> 13);
	const uint32_t rest     = mantissa & 0x1fffu;
	if (rest > 0x1000u || (rest == 0x1000u && (half & 1u)))
		++half;
	return sign | half;
}

/* `low` and `high` as two halves, `low` in the low 16 bits. */
static uint32_t pack_halves(float low, float high) { return to_half(low) | (to_half(high) << 16); }

AeronParticleRing* AeronParticleRing_Create(AeronParticlePool* pool, uint32_t capacity) {
	if (!pool || capacity == 0 || capacity > AERON_PARTICLE_RING_MAX) {
		Aeron_LogError(PART_LOG, "a ring needs a pool and 1 to %d particles", AERON_PARTICLE_RING_MAX);
		return NULL;
	}
	AeronParticleRing* ring = calloc(1, sizeof *ring);
	if (!ring)
		return NULL;
	ring->pool     = pool;
	ring->capacity = capacity;
	ring->records  = calloc(capacity, sizeof *ring->records);
	ring->death   = calloc(capacity, sizeof *ring->death);
	ring->buffer  = Aeron_CreateBuffer(&(AeronBufferDesc) {
		 .size         = capacity * (uint32_t)sizeof(PartRecordGPU),
		 .usage        = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
		 .memory_usage = AERON_MEMORY_USAGE_GPU_ONLY,
		 .debug_name   = "particle ring" });
	ring->looks_buffer = Aeron_CreateBuffer(&(AeronBufferDesc) { .size         = sizeof ring->looks,
																 .usage        = AERON_BUFFER_USAGE_STORAGE,
																 .memory_usage = AERON_MEMORY_USAGE_GPU_ONLY,
																 .debug_name   = "particle looks" });
	if (!ring->records || !ring->death || !ring->buffer || !ring->looks_buffer) {
		Aeron_LogError(PART_LOG, "a ring of %u particles can't be made", capacity);
		AeronParticleRing_Destroy(ring);
		return NULL;
	}
	return ring;
}

void AeronParticleRing_Destroy(AeronParticleRing* ring) {
	if (!ring)
		return;
	AeronBuffer* buffers[] = { ring->buffer, ring->looks_buffer };
	for (size_t i = 0; i < sizeof buffers / sizeof buffers[0]; ++i)
		if (buffers[i])
			Aeron_DestroyBuffer(buffers[i]);
	free(ring->records);
	free(ring->death);
	free(ring);
}

void AeronParticleRing_Clear(AeronParticleRing* ring) {
	if (ring)
		ring->oldest = ring->count = ring->dirty_count = 0;
}

int AeronParticleRing_SetLooks(AeronParticleRing* ring, const AeronParticleLook* looks, uint32_t count) {
	if (!ring || count > AERON_PARTICLE_LOOKS_MAX || (count > 0 && !looks))
		return 0;
	const AeronParticlePool* pool = ring->pool;
	for (uint32_t i = 0; i < count; ++i)
		if (looks[i].flipbook < 0 || looks[i].flipbook >= pool->count || !isfinite(looks[i].smoke_lighting))
			return 0;
	for (uint32_t i = 0; i < count; ++i) {
		const AeronParticleLook*          source = &looks[i];
		const AeronSceneSixwayEffectLook* look   = &source->look;
		const PoolBook*                   book   = &pool->books[source->flipbook];
		PartLookGPU*                      gpu    = &ring->looks[i];
		memset(gpu, 0, sizeof *gpu);
		gpu->info[0]   = (uint32_t)source->flipbook;
		gpu->frames[0] = (uint32_t)book->first_frame, gpu->frames[1] = (uint32_t)book->frames;
		gpu->frames[2] = (uint32_t)book->pixels;
		gpu->info[1] = (source->flow ? 1u : 0u) | (look->mirror ? 2u : 0u);
		float from, to;
		int   last_frame, from_frame;
		if (AeronSixwayInternal_Loop(&pool->times[book->first_frame], sizeof(float), book->frames, book->duration,
									 &source->loop, &from, &to, &last_frame, &from_frame)) {
			gpu->loop[0] = from, gpu->loop[1] = to;
			gpu->info[2] = (uint32_t)(book->first_frame + last_frame);
			gpu->info[3] = (uint32_t)(book->first_frame + from_frame);
		}
		gpu->loop[2] = source->smoke_lighting;
		for (int c = 0; c < 3; ++c) {
			gpu->smoke_tint[c] = fmaxf(look->smoke_tint[c], 0.0f);
			gpu->fire_tint[c]  = fmaxf(look->fire_tint[c] * look->fire_brightness, 0.0f);
		}
		gpu->smoke_tint[3] = fminf(fmaxf(look->opacity, 0.0f), 1.0f);
		const int stops    = look->fire_ramp_count < AERON_SIXWAY_FIRE_RAMP_MAX ? look->fire_ramp_count
																			  : AERON_SIXWAY_FIRE_RAMP_MAX;
		if (stops > 0 && book->fire_peak > 0.0f) {
			gpu->fire_tint[3] = (float)stops;
			gpu->loop[3]      = 1.0f / book->fire_peak;
			for (int k = 0; k < stops; ++k) {
				for (int c = 0; c < 3; ++c)
					gpu->ramp[k][c] = fmaxf(look->fire_ramp_color[k][c], 0.0f);
				gpu->ramp[k][3] = look->fire_ramp_at[k];
			}
		}
	}
	ring->look_count  = count;
	ring->looks_dirty = 1;
	return 1;
}

/* Drops the oldest particles that are dead at `now` (from the epoch), up to the first one still alive. */
static void ring_prune(AeronParticleRing* ring, float now) {
	while (ring->count > 0 && ring->death[ring->oldest] <= now) {
		ring->oldest = (ring->oldest + 1) % ring->capacity;
		--ring->count;
	}
}

static int birth_valid(const AeronParticleRing* ring, const AeronParticleBirth* birth) {
	const float values[] = { birth->position[0],     birth->position[1],     birth->position[2],
							 birth->velocity[0],     birth->velocity[1],     birth->velocity[2],
							 birth->acceleration[0], birth->acceleration[1], birth->acceleration[2],
							 birth->drag,            birth->opacity_start,   birth->opacity_end,
							 birth->fire_start,      birth->fire_end,        birth->roll,
							 birth->roll_rate,       birth->stretch,         birth->flipbook_time,
							 birth->flipbook_speed };
	for (size_t i = 0; i < sizeof values / sizeof values[0]; ++i)
		if (!isfinite(values[i]))
			return 0;
	return birth->look >= 0 && (uint32_t)birth->look < ring->look_count && isfinite(birth->time) &&
		   birth->lifetime > 0.0f && isfinite(birth->lifetime) && birth->size_start > 0.0f && birth->size_end > 0.0f &&
		   isfinite(birth->size_start) && isfinite(birth->size_end) && birth->size_power > 0.0f &&
		   isfinite(birth->size_power) && birth->drag >= 0.0f && birth->stretch >= 0.0f;
}

int AeronParticleRing_Add(AeronParticleRing* ring, const AeronParticleBirth* births, uint32_t count) {
	if (!ring || (count > 0 && !births))
		return 0;
	for (uint32_t i = 0; i < count; ++i)
		if (!birth_valid(ring, &births[i]))
			return 0;
	for (uint32_t i = 0; i < count; ++i) {
		const AeronParticleBirth* birth = &births[i];
		ring_prune(ring, (float)(birth->time - ring->epoch));
		if (ring->count == 0)
			ring->epoch = birth->time;
		const uint32_t slot = (ring->oldest + ring->count) % ring->capacity;
		if (ring->count == ring->capacity)
			ring->oldest = (ring->oldest + 1) % ring->capacity;
		else
			++ring->count;
		PartRecordGPU* record = &ring->records[slot];
		const float    born   = (float)(birth->time - ring->epoch);
		for (int t = 0; t < 3; ++t) {
			record->born[t]     = birth->position[t];
			record->velocity[t] = birth->velocity[t];
			record->motion[t]   = birth->acceleration[t];
		}
		record->born[3]     = born;
		record->velocity[3] = birth->lifetime;
		record->motion[3]   = birth->drag;
		record->look_a[0]   = pack_halves(birth->size_start, birth->size_end);
		record->look_a[1]   = pack_halves(birth->size_power, birth->roll);
		record->look_a[2]   = pack_halves(birth->roll_rate, birth->stretch);
		record->look_a[3]   = pack_halves(birth->opacity_start, birth->opacity_end);
		record->look_b[0]   = pack_halves(birth->fire_start, birth->fire_end);
		record->look_b[1]   = pack_halves(birth->flipbook_time, birth->flipbook_speed);
		record->look_b[2]   = birth->mirror ? 1u : 0u;
		record->look_b[3]   = (uint32_t)birth->look;
		ring->death[slot]   = born + birth->lifetime;
		if (ring->dirty_count == 0)
			ring->dirty_first = slot;
		if (ring->dirty_count < ring->capacity)
			++ring->dirty_count;
	}
	return 1;
}

uint32_t AeronParticleRing_Count(AeronParticleRing* ring, double time) {
	if (!ring)
		return 0;
	ring_prune(ring, (float)(time - ring->epoch));
	return ring->count;
}

/* Uploads the records written since the last upload, with `cmd`: the slots from the first one written, in two
 * pieces when they wrap. And the looks, when they changed. */
static int ring_upload(AeronParticleRing* ring, AeronCommandBuffer* cmd) {
	const uint32_t        record_size = (uint32_t)sizeof(PartRecordGPU);
	AeronBufferUploadDesc uploads[3];
	uint32_t              upload_count = 0;
	if (ring->dirty_count >= ring->capacity) {
		uploads[upload_count++] = (AeronBufferUploadDesc) { ring->buffer, 0, ring->records, ring->capacity * record_size };
	} else if (ring->dirty_count > 0) {
		const uint32_t first    = ring->dirty_first;
		const uint32_t to_end   = ring->capacity - first;
		const uint32_t in_place = to_end < ring->dirty_count ? to_end : ring->dirty_count;
		uploads[upload_count++] =
			(AeronBufferUploadDesc) { ring->buffer, first * record_size, &ring->records[first], in_place * record_size };
		if (in_place < ring->dirty_count)
			uploads[upload_count++] = (AeronBufferUploadDesc) { ring->buffer, 0, ring->records,
																(ring->dirty_count - in_place) * record_size };
	}
	if (ring->looks_dirty && ring->look_count > 0)
		uploads[upload_count++] = (AeronBufferUploadDesc) { ring->looks_buffer, 0, ring->looks,
															ring->look_count * (uint32_t)sizeof(PartLookGPU) };
	ring->dirty_count = 0;
	ring->looks_dirty = 0;
	return upload_count == 0 || Aeron_UploadBufferBatchCmd(cmd, uploads, upload_count);
}

/* ---- the frame's list ---- */

static AeronSceneParticlesFx* fx_of(AeronScene3D* s) {
	if (!s->particles_fx)
		s->particles_fx = calloc(1, sizeof *s->particles_fx);
	return s->particles_fx;
}

void AeronSceneParticlesFx_Begin(AeronScene3D* s) {
	if (s->particles_fx)
		s->particles_fx->count = 0;
}

int AeronScene_AddParticles(AeronScene3D* s, const AeronSceneParticlesDesc* desc) {
	AeronSceneParticlesFx* fx = s ? fx_of(s) : NULL;
	if (!fx || !desc || !desc->ring || fx->count >= AERON_SCENE_MAX_PARTICLE_RINGS || !isfinite(desc->time) ||
		!isfinite(desc->prev_time) || !isfinite(desc->origin[0]) || !isfinite(desc->origin[1]) ||
		!isfinite(desc->origin[2]))
		return 0;
	PartDraw* draw = &fx->list[fx->count++];
	memset(draw, 0, sizeof *draw);
	draw->desc = *desc;
	return 1;
}

/* ---- GPU objects ---- */

/* The prepass's velocity pipeline: `targets` 2 (normal, velocity) or 3 (and the temporal depth), as the six-way
 * sprites'. */
static AeronGraphicsPipeline* velocity_pipeline(AeronSceneParticlesFx* fx, int targets) {
	AeronColorTargetStateDesc cts[3]     = { 0 };
	cts[0].format                        = AERON_TEXTURE_FORMAT_R16G16_SNORM;
	cts[0].blend.color_write_mask_enable = 1;
	cts[0].blend.color_write_mask        = 0x0;
	cts[1].format                        = AERON_TEXTURE_FORMAT_R16G16_FLOAT;
	cts[2].format                        = AERON_TEXTURE_FORMAT_R32_FLOAT;
	cts[2].blend.color_write_mask_enable = 1;
	cts[2].blend.color_write_mask        = 0x0;
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader      = fx->vel_vs,
		.fragment_shader    = fx->vel_fs,
		.primitive_type     = AERON_PRIMITIVE_TRIANGLE_STRIP,
		.cull_mode          = AERON_CULL_NONE,
		.depth_format       = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.depth              = { .depth_test = 1, .depth_write = 0, .compare = AERON_COMPARE_GREATER_EQUAL },
		.color_target_count = (uint32_t)targets,
		.color_targets      = cts,
		.sample_count       = AERON_SAMPLE_COUNT_1,
	});
}

static int fx_create(AeronSceneParticlesFx* fx) {
	if (fx->tried)
		return !fx->failed;
	fx->tried  = 1;
	/* storage: the records, the frames, the looks and the cells */
	fx->vel_vs = AeronSceneInternal_CompileShader("scene_particles_vel.vert", AERON_SHADER_STAGE_VERTEX, 0, 1, 4);
	fx->vel_fs = AeronSceneInternal_CompileShader("scene_particles_vel.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	fx->linear = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
														   .mag_filter = AERON_FILTER_LINEAR,
														   .mip_filter = AERON_FILTER_LINEAR,
														   .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
														   .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
														   .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
														   .max_lod    = 1000.0f });
	if (fx->vel_vs && fx->vel_fs) {
		fx->vel_pipe          = velocity_pipeline(fx, 2);
		fx->temporal_vel_pipe = velocity_pipeline(fx, 3);
	}
	fx->failed = !fx->linear;
	if (fx->failed)
		Aeron_LogError(PART_LOG, "the particles' GPU objects can't be made; they are off");
	return !fx->failed;
}

void AeronSceneParticlesFx_Release(AeronScene3D* s) {
	AeronSceneParticlesFx* fx = s ? s->particles_fx : NULL;
	if (!fx)
		return;
	if (fx->vel_pipe)
		Aeron_DestroyGraphicsPipeline(fx->vel_pipe);
	if (fx->temporal_vel_pipe)
		Aeron_DestroyGraphicsPipeline(fx->temporal_vel_pipe);
	if (fx->vel_vs)
		Aeron_DestroyShader(fx->vel_vs);
	if (fx->vel_fs)
		Aeron_DestroyShader(fx->vel_fs);
	if (fx->linear)
		Aeron_DestroySampler(fx->linear);
	free(fx);
	s->particles_fx = NULL;
}

/* ---- each frame ---- */

int AeronSceneParticlesFx_PrepareFrame(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!fx || fx->count == 0 || !fx_create(fx))
		return 1;
	for (int i = 0; i < fx->count; ++i) {
		PartDraw*          draw = &fx->list[i];
		AeronParticleRing* ring = draw->desc.ring;
		draw->count             = ring->look_count > 0 ? AeronParticleRing_Count(ring, draw->desc.time) : 0;
		draw->first             = ring->oldest;
		draw->now               = (float)(draw->desc.time - ring->epoch);
		draw->before            = (float)(draw->desc.prev_time - ring->epoch);
		if (!ring_upload(ring, cmd))
			return 0;
	}
	return 1;
}

int AeronSceneParticlesInternal_InView(const AeronScene3D* s, const PartDraw* draw) {
	return draw->count > 0 && (!draw->desc.view_mask || ((draw->desc.view_mask >> s->current_view) & 1u));
}

int AeronSceneParticlesFx_Prepare(AeronScene3D* s) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!fx)
		return 1;
	fx->shown = 0;
	if (fx->failed)
		return 1;
	for (int i = 0; i < fx->count; ++i)
		if (AeronSceneParticlesInternal_InView(s, &fx->list[i]))
			++fx->shown;
	return 1;
}

int AeronSceneParticlesFx_Wanted(const AeronScene3D* s) {
	return s->particles_fx && !s->particles_fx->failed && s->particles_fx->shown > 0;
}

void AeronSceneParticlesInternal_VertexBlock(const AeronScene3D* s, const PartDraw* draw, PartVS* block) {
	const AeronSceneCamera* camera = &s->camera;
	memset(block, 0, sizeof *block);
	memcpy(block->view_proj, s->jittered_view_proj, sizeof block->view_proj);
	memcpy(block->unjittered_view_proj, s->unjittered_view_proj, sizeof block->unjittered_view_proj);
	memcpy(block->prev_view_proj, s->mb_prev_view_proj, sizeof block->prev_view_proj);
	block->params[0] = s->temporal_active || s->post.mb_camera_blur ? 1.0f : 0.0f;
	/* the camera's axes: the rows of the world -> eye rotation are its right, down and forward */
	float eye[9];
	AeronSceneInternal_QuatToMat3(camera->ori, eye);
	for (int t = 0; t < 3; ++t) {
		block->camera[t]         = camera->pos[t];
		block->camera_right[t]   = eye[t];
		block->camera_up[t]      = -eye[3 + t];
		block->camera_forward[t] = eye[6 + t];
	}
	block->camera[3] = camera->near_z;
	if (!draw)
		return;
	block->params[1] = draw->before;
	for (int t = 0; t < 3; ++t)
		block->origin[t] = draw->desc.origin[t];
	block->origin[3] = draw->now;
	block->ring[0]   = (float)draw->first;
	block->ring[1]   = (float)draw->desc.ring->capacity;
	block->ring[2]   = (float)draw->count;
}

void AeronSceneParticlesInternal_BindRing(AeronRenderPass* pass, const AeronParticleRing* ring,
										  const AeronParticlePool* pool, uint32_t first) {
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, first + 0, ring ? ring->buffer : pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, first + 1, pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, first + 2, ring ? ring->looks_buffer : pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, first + 3, pool->cells);
}

void AeronSceneParticlesFx_DrawVelocity(AeronScene3D* s, AeronRenderPass* pass) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!AeronSceneParticlesFx_Wanted(s))
		return;
	AeronGraphicsPipeline* pipe = s->temporal_active ? fx->temporal_vel_pipe : fx->vel_pipe;
	if (!pipe)
		return;
	Aeron_BindGraphicsPipeline(pass, pipe);
	for (int i = 0; i < fx->count; ++i) {
		const PartDraw* draw = &fx->list[i];
		if (!AeronSceneParticlesInternal_InView(s, draw))
			continue;
		const AeronParticlePool* pool = draw->desc.ring->pool;
		PartVS                   vertex_block;
		AeronSceneParticlesInternal_VertexBlock(s, draw, &vertex_block);
		PartFS fragment_block;
		memset(&fragment_block, 0, sizeof fragment_block);
		fragment_block.pages[0] = 1.0f / (float)pool->page_size;
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, pool->maps[POOL_COLOUR], fx->linear);
		AeronSceneParticlesInternal_BindRing(pass, draw->desc.ring, pool, 0);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &vertex_block, sizeof vertex_block);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fragment_block, sizeof fragment_block);
		Aeron_DrawInstanced(pass, 4, draw->count, 0);
	}
}
