/*
 * Particles (aeron/scene/particles.h): the pool of flipbooks, the rings of
 * birth records, and their drawing.
 *
 * The pool copies its flipbooks' pages, fire pages and flow pages into
 * shared texture arrays, one per map, on the GPU, as compressed blocks.
 * Pages are powers of two, so pages smaller than the pool's largest share a
 * layer: four of half its size, sixteen of a quarter. Each frame's crops
 * are moved by their page's place, in a table of every flipbook's frames.
 * Another table holds each flipbook's first frame, picture size, flow range
 * and colour treatment, whose two lookup textures become layers of arrays.
 *
 * A ring keeps a copy of its records on the CPU, the time each one dies, and
 * the slots written since its last upload. The records from the oldest one
 * still alive to the newest may be alive; the oldest moves on as particles
 * die, so a ring that empties costs nothing. The first birth after the ring
 * was empty sets its epoch, and records keep their times as floats from it.
 *
 * Once per frame (AeronScene_PrepareFrame), each ring of the frame uploads
 * the records written since the last frame, in two pieces when they wrap,
 * and its looks when they changed. In each view:
 *   - the depth prepass stamps the motion of the particles where they're at
 *     least half opaque (scene_particles_vel.vert/.frag);
 *   - after the six-way sprites, each ring is sorted on the GPU by the
 *     distance along the view (scene_particles_sort.comp): a bitonic sort,
 *     in blocks of SORT_BLOCK in shared memory, then, past one block, one
 *     compute pass per step over the whole buffer. Its particles are then
 *     drawn in that order, nearest first, each under what's drawn, into the
 *     particles' image and their explosion layer (scene_particles.vert/.frag).
 *     The rings are drawn one after the other, so a later ring's particles
 *     go under an earlier one's;
 *   - the first ring's pass starts by writing the explosion layer so far,
 *     the volume effects' and the six-way sprites', into the particles'
 *     layer (scene_particles_seed.frag). The particles' blends then combine
 *     theirs with it, so that what is drawn later reads all of them;
 * and in the forward pass, the image is blended over the scene right after
 * the six-way sprites' image (scene_volume_composite.frag).
 */

#include "sixway_internal.h"

#include "aeron/log.h"
#include "aeron/scene/particles.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PART_LOG "aeron.particles"
/* The most layers of a pool's texture array. */
#define POOL_MAX_LAYERS 2048
/* The sort works on blocks of SORT_BLOCK entries in shared memory, SORT_THREADS threads each
 * (scene_particles_sort.comp). */
#define SORT_BLOCK 2048u
#define SORT_THREADS 1024u

/* The pool's texture arrays: the pages' maps, then the fire's pages and the flow's pages. */
enum { POOL_RESPONSES_A, POOL_RESPONSES_B, POOL_COLOUR, POOL_FIRE, POOL_FLOW, POOL_MAPS };

/* The flipbook map each pool array is copied from. */
static const int POOL_SOURCE[POOL_MAPS] = { MAP_RESPONSES_A, MAP_RESPONSES_B, MAP_COLOUR, MAP_FIRE, MAP_FLOW };

/* ParticleRecord (scene_particles_data.hlsli): 80 bytes. Halves are IEEE half floats, the first in the low 16
 * bits. */
typedef struct PartRecordGPU {
	/* xyz where it's born, relative to the ring's origin; w when, in seconds from the ring's epoch */
	float born[4];
	/* xyz its velocity at birth; w its lifetime */
	float velocity[4];
	/* xyz its acceleration; w its drag */
	float motion[4];
	/* halves: size start | end, size power | roll, roll rate | stretch, opacity start | end */
	uint32_t look_a[4];
	/* halves: fire start | end, flipbook time | speed; z 1 when mirrored; w its look */
	uint32_t look_b[4];
} PartRecordGPU;

/* ParticleFrame: a stored frame's crop, its fire's crop and its flow's crop in the pool's pages, each as the
 * six-way sprites' shaders take them, and its time */
typedef struct PartFrameGPU {
	float crop[4], box[4], fire[4], fire_box[4], flow[4], flow_box[4], time[4];
} PartFrameGPU;

/* ParticleLook */
typedef struct PartLookGPU {
	/* x its flipbook, y 1 to move the frames along their flow + 2 to mirror, z the loop's last stored frame
	 * before `to`, w the stored frame at `from` (in the pool's frames) */
	uint32_t info[4];
	/* x the loop's from, y its to, z the smoke lighting, w 1 / the flipbook's brightest fire, for the ramp */
	float loop[4];
	float smoke_tint[4], fire_tint[4], ramp[AERON_SIXWAY_FIRE_RAMP_MAX][4];
	/* the flipbook's, as PartFlipbookGPU has them, for the vertex shaders: x its first frame in the pool's frames,
	 * y how many, z the pictures' width in pixels */
	uint32_t frames[4];
} PartLookGPU;

/* ParticleFlipbook */
typedef struct PartFlipbookGPU {
	/* x its first frame in the pool's frames, y how many, z the pictures' width in pixels, w its layer of the
	 * colour treatment's tables */
	uint32_t frames[4];
	/* x the motion a stored 1 is, in the picture's pixels; y 1 when the colour treatment applies; z its
	 * exposure */
	float values[4];
	float treatment_weights[4], treatment_range[4];
} PartFlipbookGPU;

typedef char PartRecordSize[sizeof(PartRecordGPU) == 80 ? 1 : -1];
typedef char PartLookSize[sizeof(PartLookGPU) == 208 ? 1 : -1];

/* What the pool keeps of each flipbook on the CPU. */
typedef struct PoolBook {
	int   first_frame, frames, pixels;
	float duration, fire_peak;
} PoolBook;

struct AeronParticlePool {
	int count;
	/* the size of the layers of the pages and of the flow's pages, and the mip levels */
	int           page_size, flow_size, levels;
	AeronTexture* maps[POOL_MAPS];
	AeronTexture *grade, *saturation;
	AeronBuffer * frames, *flipbooks;
	PoolBook*     books;
	/* every frame's time, for the looks' loops */
	float* times;
};

struct AeronParticleRing {
	AeronParticlePool* pool;
	uint32_t           capacity;
	AeronBuffer *      buffer, *looks_buffer;
	PartRecordGPU*     records;
	/* when each slot's particle dies, in seconds from the epoch */
	float* death;
	double epoch;
	/* the slots that may be alive: `count` of them from `oldest`; the next birth goes after them */
	uint32_t oldest, count;
	/* the slots written since the last upload: `dirty_count` of them from `dirty_first` */
	uint32_t    dirty_first, dirty_count;
	PartLookGPU looks[AERON_PARTICLE_LOOKS_MAX];
	uint32_t    look_count;
	int         looks_dirty;
};

/* ParticlesVS in scene_particles.hlsli: the vertex shaders' block for a ring */
typedef struct PartVS {
	float view_proj[16], unjittered_view_proj[16], prev_view_proj[16];
	/* x 1 when the motion vectors include the camera's; y the previous frame's time, from the ring's epoch */
	float params[4];
	float camera[4];
	float camera_right[4], camera_up[4], camera_forward[4];
	/* xyz the ring's origin in the scene; w now, from the ring's epoch */
	float origin[4];
	/* x the first slot that may be alive, y the ring's capacity, z the particles drawn */
	float ring[4];
	float to_sun[4], sun[4];
	/* rgb the environment's radiance to light on a response; w a point light's illuminance to the asset's
	 * units (0: no point lights) */
	float ambient[4];
	float environment_basis[3][4];
} PartVS;

/* ParticlesFS in scene_particles_frag.hlsli: the fragment shaders' block for a view */
typedef struct PartFS {
	/* x 1 / the pool's pages' size, y 1 / its flow pages' size, z the explosions' brightness */
	float pages[4];
	/* xyz the camera, w its near plane */
	float camera[4];
	float forward[4];
	/* xy the viewport's first render pixel */
	float            viewport[4];
	AeronSceneFogGPU fog;
} PartFS;

typedef char PartVSFits[sizeof(PartVS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];
typedef char PartFSFits[sizeof(PartFS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];

/* Sort in scene_particles_sort.comp */
typedef struct SortCS {
	/* xyz the camera, w now (from the ring's epoch) */
	float camera[4];
	float forward[4];
	/* xyz the ring's origin in the scene */
	float origin[4];
	/* x the first slot that may be alive, y the ring's capacity, z the particles that may be alive */
	uint32_t counts[4];
	/* x what the dispatch does, y the bitonic stage, z the distance between the entries it orders */
	uint32_t work[4];
} SortCS;

/* A ring of the frame. */
typedef struct PartDraw {
	AeronSceneParticlesDesc desc;
	/* this frame: the first slot and the slots that may be alive, and the times from the ring's epoch */
	uint32_t first, count;
	float    now, before;
} PartDraw;

typedef struct AeronSceneParticlesFx {
	PartDraw list[AERON_SCENE_MAX_PARTICLE_RINGS];
	int      count;
	/* GPU objects, made at the first frame with particles; `failed` turns the particles off for good */
	int                    tried, failed;
	AeronShader *          vs, *fs, *vel_vs, *vel_fs, *quad_vs, *composite_fs, *seed_fs;
	AeronGraphicsPipeline *pipe, *vel_pipe, *temporal_vel_pipe, *composite_pipe, *seed_pipe;
	AeronComputePipeline*  sort_pipe;
	AeronTextureFormat     composite_format;
	AeronSampleCount       composite_samples;
	AeronSampler *         linear, *point;
	/* the image and its layer */
	AeronRenderTarget *color_rt, *layer_rt;
	int                w, h;
	/* the sort's entries: a key and a slot each */
	AeronBuffer* entries;
	uint32_t     entry_capacity;
	/* this view: the rings it draws, whether it drew the image, and whether its layer holds the explosion layer
	 * so far */
	int shown, drawn, merged;
} AeronSceneParticlesFx;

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
static int pool_fits(const AeronSixwayEffectAsset* a, const AeronSixwayEffectAsset* first) {
	int ok = a->levels == first->levels && a->flow_size * 4 == a->page_size && power_of_two(a->page_size) &&
			 (a->page_size >> (a->levels - 1)) % 4 == 0 && a->flow_size % 4 == 0;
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
		if (!flipbooks[i] || !pool_fits(flipbooks[i], flipbooks[0])) {
			Aeron_LogError(PART_LOG,
						   "flipbook %d can't join the pool: its maps' formats or mip levels differ from the first "
						   "one's, or its pages aren't as volume_bake sixway writes them",
						   i);
			return NULL;
		}
	AeronParticlePool* pool = calloc(1, sizeof *pool);
	if (!pool)
		return NULL;
	pool->count  = count;
	pool->levels = flipbooks[0]->levels;
	int total_frames = 0, total_pages = 0, total_fire = 0, total_flow = 0;
	for (int i = 0; i < count; ++i) {
		const AeronSixwayEffectAsset* a = flipbooks[i];
		pool->page_size = a->page_size > pool->page_size ? a->page_size : pool->page_size;
		total_frames += a->frames;
		total_pages += a->pages, total_fire += a->fire_pages, total_flow += a->flow_pages;
	}
	pool->flow_size        = pool->page_size / 4;
	pool->books            = calloc((size_t)count, sizeof *pool->books);
	pool->times            = calloc((size_t)total_frames, sizeof *pool->times);
	PartFrameGPU*    frames = calloc((size_t)total_frames, sizeof *frames);
	PoolPlace*       pages  = calloc((size_t)(total_pages + total_fire + total_flow), sizeof *pages);
	PartFlipbookGPU* books  = calloc((size_t)count, sizeof *books);
	int              ok     = pool->books && pool->times && frames && pages && books;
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
			 .debug_name  = "particle pool",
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
		desc.debug_name       = "particle pool's colour treatments";
		*tables[t]            = Aeron_CreateTexture(&desc);
		ok                    = *tables[t] != NULL;
	}
	/* the copies, the frames and the flipbooks */
	AeronCommandBuffer* cmd = ok ? Aeron_AcquireCommandBuffer() : NULL;
	ok                      = ok && cmd;
	for (int i = 0, n[3] = { 0, 0, 0 }, frame = 0; ok && i < count; ++i) {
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
			PartFrameGPU*   entry  = &frames[frame + f];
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
		PartFlipbookGPU* gpu = &books[i];
		gpu->frames[0] = (uint32_t)frame, gpu->frames[1] = (uint32_t)a->frames;
		gpu->frames[2] = (uint32_t)a->pixels, gpu->frames[3] = (uint32_t)i;
		gpu->values[0] = a->flow_range * (float)a->pixels;
		gpu->values[1] = treated ? 1.0f : 0.0f;
		gpu->values[2] = AeronColourTreatment_Exposure(&a->treatment);
		for (int t = 0; t < 3; ++t)
			gpu->treatment_weights[t] = a->treatment.weights[t];
		memcpy(gpu->treatment_range, a->treatment_tables.range, sizeof gpu->treatment_range);
		frame += a->frames;
		for (int kind = 0; kind < 3; ++kind)
			n[kind] += counts[kind];
	}
	if (ok) {
		const uint32_t frame_bytes = (uint32_t)((size_t)total_frames * sizeof *frames);
		const uint32_t book_bytes  = (uint32_t)((size_t)count * sizeof *books);
		pool->frames               = Aeron_CreateBuffer(&(AeronBufferDesc) {
			 .size = frame_bytes, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "particle pool's frames" });
		pool->flipbooks = Aeron_CreateBuffer(&(AeronBufferDesc) {
			.size = book_bytes, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "particle pool's flipbooks" });
		ok = pool->frames && pool->flipbooks && Aeron_UploadBufferDataCmd(cmd, pool->frames, 0, frames, frame_bytes) &&
			 Aeron_UploadBufferDataCmd(cmd, pool->flipbooks, 0, books, book_bytes);
	}
	if (cmd && ok)
		ok = Aeron_SubmitCommandBuffer(cmd);
	else if (cmd)
		Aeron_CancelCommandBuffer(cmd);
	free(frames);
	free(pages);
	free(books);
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
	AeronBuffer* buffers[] = { pool->frames, pool->flipbooks };
	for (size_t i = 0; i < sizeof buffers / sizeof buffers[0]; ++i)
		if (buffers[i])
			Aeron_DestroyBuffer(buffers[i]);
	free(pool->books);
	free(pool->times);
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

/* the nearest first: each one goes under what is drawn (premultiplied colour and opacity) */
static const AeronBlendStateDesc UNDER = { .enabled   = 1,
										   .src_color = AERON_BLEND_ONE_MINUS_DST_ALPHA,
										   .dst_color = AERON_BLEND_ONE,
										   .color_op  = AERON_BLEND_OP_ADD,
										   .src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
										   .dst_alpha = AERON_BLEND_ONE,
										   .alpha_op  = AERON_BLEND_OP_ADD };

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
	fx->tried = 1;
	/* samplers: the environment; uniforms: the ring's block and the clusters'; storage: the records, the frames,
	 * the looks, the sort's order, the point lights and the clusters */
	fx->vs = AeronSceneInternal_CompileShader("scene_particles.vert", AERON_SHADER_STAGE_VERTEX, 1, 2, 6);
	/* samplers: the pool's five arrays, the scene's depth and the colour treatments' two arrays; uniforms: the
	 * view's block; storage: the looks, the flipbooks and the frames; storage textures: the fog volume and the
	 * explosion layer so far */
	fx->fs = AeronSceneInternal_CompileFogShader("scene_particles.frag", AERON_SHADER_STAGE_FRAGMENT, 8, 1, 3, 2);
	/* storage: the records, the frames and the looks */
	fx->vel_vs       = AeronSceneInternal_CompileShader("scene_particles_vel.vert", AERON_SHADER_STAGE_VERTEX, 0, 1, 3);
	fx->vel_fs       = AeronSceneInternal_CompileShader("scene_particles_vel.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	fx->quad_vs      = AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert", AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	fx->composite_fs = AeronSceneInternal_CompileShader("scene_volume_composite.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	/* storage textures: the explosion layer so far; uniforms: its block size */
	fx->seed_fs   = AeronSceneInternal_CompileFogShader("scene_particles_seed.frag", AERON_SHADER_STAGE_FRAGMENT, 0, 1,
														0, 1);
	fx->sort_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                           = "scene_particles_sort.comp",
		.readonly_storage_buffer_count  = 1,
		.readwrite_storage_buffer_count = 1,
		.uniform_buffer_count           = 1,
		.thread_count_x                 = SORT_THREADS,
		.thread_count_y                 = 1,
		.thread_count_z                 = 1,
	});
	fx->linear = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
														   .mag_filter = AERON_FILTER_LINEAR,
														   .mip_filter = AERON_FILTER_LINEAR,
														   .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
														   .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
														   .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
														   .max_lod    = 1000.0f });
	fx->point  = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_NEAREST,
														   .mag_filter = AERON_FILTER_NEAREST,
														   .mip_filter = AERON_FILTER_NEAREST,
														   .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
														   .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
														   .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	/* the image "under"; the layer: the nearest start and the farthest end with MAX, the opacity "under" */
	const AeronColorTargetStateDesc targets[2] = {
		{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, UNDER },
		{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		  { .enabled   = 1,
			.src_color = AERON_BLEND_ONE,
			.dst_color = AERON_BLEND_ONE,
			.color_op  = AERON_BLEND_OP_MAX,
			.src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
			.dst_alpha = AERON_BLEND_ONE,
			.alpha_op  = AERON_BLEND_OP_ADD } },
	};
	if (fx->vs && fx->fs)
		fx->pipe = Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader      = fx->vs,
			.fragment_shader    = fx->fs,
			.primitive_type     = AERON_PRIMITIVE_TRIANGLES,
			.cull_mode          = AERON_CULL_NONE,
			.color_target_count = 2,
			.color_targets      = targets,
			.sample_count       = AERON_SAMPLE_COUNT_1,
		});
	/* the seed: the layer as it is, into the cleared layer; the image isn't written */
	const AeronColorTargetStateDesc seed_targets[2] = {
		{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, { .color_write_mask_enable = 1, .color_write_mask = 0x0 } },
		{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, AeronSceneInternal_BlendOpaque() },
	};
	if (fx->quad_vs && fx->seed_fs)
		fx->seed_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader      = fx->quad_vs,
			.fragment_shader    = fx->seed_fs,
			.color_target_count = 2,
			.color_targets      = seed_targets,
			.sample_count       = AERON_SAMPLE_COUNT_1,
		});
	if (fx->vel_vs && fx->vel_fs) {
		fx->vel_pipe          = velocity_pipeline(fx, 2);
		fx->temporal_vel_pipe = velocity_pipeline(fx, 3);
	}
	fx->failed = !fx->pipe || !fx->sort_pipe || !fx->composite_fs || !fx->seed_pipe || !fx->linear || !fx->point;
	if (fx->failed)
		Aeron_LogError(PART_LOG, "the particles' shaders can't be made; they are off");
	return !fx->failed;
}

/* Makes the image and the layer at the viewport's size. */
static int fx_targets(AeronSceneParticlesFx* fx, int w, int h) {
	if (fx->color_rt && fx->layer_rt && fx->w == w && fx->h == h)
		return 1;
	AeronRenderTarget* old[] = { fx->color_rt, fx->layer_rt };
	for (size_t i = 0; i < sizeof old / sizeof old[0]; ++i)
		if (old[i])
			Aeron_DestroyRenderTarget(old[i]);
	fx->color_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, w, h, "particles");
	/* read as a storage texture by what is drawn after the particles, as the volume effects' layer */
	fx->layer_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width      = w,
		.height     = h,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
		.debug_name = "particle layer",
	});
	fx->w = w, fx->h = h;
	return fx->color_rt && fx->layer_rt;
}

/* Makes the sort's entries room for `count`, a power of two. */
static int fx_entries(AeronSceneParticlesFx* fx, uint32_t count) {
	if (fx->entries && fx->entry_capacity >= count)
		return 1;
	if (fx->entries)
		Aeron_DestroyBuffer(fx->entries);
	fx->entries        = Aeron_CreateBuffer(&(AeronBufferDesc) {
		   .size  = count * 2u * (uint32_t)sizeof(uint32_t),
		   .usage = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ |
				  AERON_BUFFER_USAGE_COMPUTE_STORAGE_WRITE,
		   .memory_usage = AERON_MEMORY_USAGE_GPU_ONLY,
		   .debug_name   = "particles' order" });
	fx->entry_capacity = fx->entries ? count : 0;
	return fx->entries != NULL;
}

/* The composite's pipeline, for the forward pass's format and samples. */
static int fx_composite_pipeline(const AeronScene3D* s, AeronSceneParticlesFx* fx) {
	if (fx->composite_pipe && fx->composite_format == s->color_format && fx->composite_samples == s->sample_count)
		return 1;
	if (fx->composite_pipe)
		Aeron_DestroyGraphicsPipeline(fx->composite_pipe);
	/* premultiplied "over"; the target's alpha is kept */
	const AeronBlendStateDesc blend = { .enabled   = 1,
										.src_color = AERON_BLEND_ONE,
										.dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
										.color_op  = AERON_BLEND_OP_ADD,
										.src_alpha = AERON_BLEND_ZERO,
										.dst_alpha = AERON_BLEND_ONE,
										.alpha_op  = AERON_BLEND_OP_ADD };
	fx->composite_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader   = fx->quad_vs,
		.fragment_shader = fx->composite_fs,
		.color_format    = s->color_format,
		.depth_format    = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.blend           = blend,
		.sample_count    = s->sample_count,
	});
	fx->composite_format  = s->color_format;
	fx->composite_samples = s->sample_count;
	if (!fx->composite_pipe)
		Aeron_LogError(PART_LOG, "the particles' composite pipeline can't be made");
	return fx->composite_pipe != NULL;
}

void AeronSceneParticlesFx_Release(AeronScene3D* s) {
	AeronSceneParticlesFx* fx = s ? s->particles_fx : NULL;
	if (!fx)
		return;
	AeronGraphicsPipeline* pipes[] = { fx->pipe, fx->vel_pipe, fx->temporal_vel_pipe, fx->composite_pipe,
									   fx->seed_pipe };
	for (size_t i = 0; i < sizeof pipes / sizeof pipes[0]; ++i)
		if (pipes[i])
			Aeron_DestroyGraphicsPipeline(pipes[i]);
	AeronShader* shaders[] = { fx->vs, fx->fs, fx->vel_vs, fx->vel_fs, fx->quad_vs, fx->composite_fs, fx->seed_fs };
	for (size_t i = 0; i < sizeof shaders / sizeof shaders[0]; ++i)
		if (shaders[i])
			Aeron_DestroyShader(shaders[i]);
	if (fx->sort_pipe)
		Aeron_DestroyComputePipeline(fx->sort_pipe);
	if (fx->linear)
		Aeron_DestroySampler(fx->linear);
	if (fx->point)
		Aeron_DestroySampler(fx->point);
	AeronRenderTarget* rts[] = { fx->color_rt, fx->layer_rt };
	for (size_t i = 0; i < sizeof rts / sizeof rts[0]; ++i)
		if (rts[i])
			Aeron_DestroyRenderTarget(rts[i]);
	if (fx->entries)
		Aeron_DestroyBuffer(fx->entries);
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

/* Whether the view being rendered draws ring `draw`. */
static int in_view(const AeronScene3D* s, const PartDraw* draw) {
	return draw->count > 0 && (!draw->desc.view_mask || ((draw->desc.view_mask >> s->current_view) & 1u));
}

int AeronSceneParticlesFx_Prepare(AeronScene3D* s) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!fx)
		return 1;
	fx->shown = fx->drawn = fx->merged = 0;
	if (fx->failed)
		return 1;
	for (int i = 0; i < fx->count; ++i)
		if (in_view(s, &fx->list[i]))
			++fx->shown;
	return 1;
}

int AeronSceneParticlesFx_Wanted(const AeronScene3D* s) {
	return s->particles_fx && !s->particles_fx->failed && s->particles_fx->shown > 0;
}

/* The vertex shaders' block for ring `draw` in this view, with the lights left to the caller. */
static void vertex_block_of(const AeronScene3D* s, const PartDraw* draw, PartVS* block) {
	const AeronSceneCamera* camera = &s->camera;
	memset(block, 0, sizeof *block);
	memcpy(block->view_proj, s->jittered_view_proj, sizeof block->view_proj);
	memcpy(block->unjittered_view_proj, s->unjittered_view_proj, sizeof block->unjittered_view_proj);
	memcpy(block->prev_view_proj, s->mb_prev_view_proj, sizeof block->prev_view_proj);
	block->params[0] = s->temporal_active || s->post.mb_camera_blur ? 1.0f : 0.0f;
	block->params[1] = draw->before;
	/* the camera's axes: the rows of the world -> eye rotation are its right, down and forward */
	float eye[9];
	AeronSceneInternal_QuatToMat3(camera->ori, eye);
	for (int t = 0; t < 3; ++t) {
		block->camera[t]         = camera->pos[t];
		block->camera_right[t]   = eye[t];
		block->camera_up[t]      = -eye[3 + t];
		block->camera_forward[t] = eye[6 + t];
		block->origin[t]         = draw->desc.origin[t];
	}
	block->camera[3] = camera->near_z;
	block->origin[3] = draw->now;
	block->ring[0]   = (float)draw->first;
	block->ring[1]   = (float)draw->desc.ring->capacity;
	block->ring[2]   = (float)draw->count;
}

/* Binds what the vertex shaders read of `ring` as vertex storage buffers 0 to 2: the records, the pool's frames
 * and the looks. */
static void bind_ring(AeronRenderPass* pass, const AeronParticleRing* ring) {
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 0, ring->buffer);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 1, ring->pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 2, ring->looks_buffer);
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
		if (!in_view(s, draw))
			continue;
		const AeronParticlePool* pool = draw->desc.ring->pool;
		PartVS                   vertex_block;
		vertex_block_of(s, draw, &vertex_block);
		PartFS fragment_block;
		memset(&fragment_block, 0, sizeof fragment_block);
		fragment_block.pages[0] = 1.0f / (float)pool->page_size;
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, pool->maps[POOL_COLOUR], fx->linear);
		bind_ring(pass, draw->desc.ring);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &vertex_block, sizeof vertex_block);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fragment_block, sizeof fragment_block);
		Aeron_DrawInstanced(pass, 4, draw->count, 0);
	}
}

/* ---- each view ---- */

/* One dispatch of ring `draw`'s sort, with block `block`, over `groups` blocks of the entries. */
static int sort_dispatch(AeronSceneParticlesFx* fx, AeronCommandBuffer* cmd, const PartDraw* draw,
						 const SortCS* block, uint32_t groups) {
	AeronComputeBufferBinding entries = { fx->entries, 0 };
	AeronComputePass*         pass    = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd, .write_buffers = &entries, .write_buffer_count = 1, .debug_label = "Particle sort" });
	if (!pass)
		return 0;
	Aeron_BindComputePipeline(pass, fx->sort_pipe);
	Aeron_BindComputeStorageBuffer(pass, 0, draw->desc.ring->buffer);
	Aeron_BindComputeUniformData(pass, 0, block, sizeof *block);
	Aeron_DispatchCompute(pass, groups, 1, 1);
	Aeron_EndComputePass(pass);
	return 1;
}

/* Sorts ring `draw`'s particles that may be alive by their distance along this view, nearest first: blocks in
 * shared memory, then, past one block, the bitonic stages over the whole buffer. Each step is its own compute
 * pass, since the next one reads what it wrote. */
static int ring_sort(AeronScene3D* s, AeronSceneParticlesFx* fx, AeronCommandBuffer* cmd, const PartDraw* draw) {
	uint32_t entries = SORT_BLOCK;
	while (entries < draw->count)
		entries <<= 1;
	if (!fx_entries(fx, entries))
		return 0;
	const uint32_t groups = entries / SORT_BLOCK;
	float          eye[9];
	AeronSceneInternal_QuatToMat3(s->camera.ori, eye);
	SortCS block;
	memset(&block, 0, sizeof block);
	for (int t = 0; t < 3; ++t) {
		block.camera[t]  = s->camera.pos[t];
		block.forward[t] = eye[6 + t];
		block.origin[t]  = draw->desc.origin[t];
	}
	block.camera[3] = draw->now;
	block.counts[0] = draw->first;
	block.counts[1] = draw->desc.ring->capacity;
	block.counts[2] = draw->count;
	if (!sort_dispatch(fx, cmd, draw, &block, groups))
		return 0;
	for (uint32_t stage = 2u * SORT_BLOCK; stage <= entries; stage <<= 1) {
		for (uint32_t distance = stage >> 1; distance >= SORT_BLOCK; distance >>= 1) {
			block.work[0] = 2u, block.work[1] = stage, block.work[2] = distance;
			if (!sort_dispatch(fx, cmd, draw, &block, groups))
				return 0;
		}
		block.work[0] = 1u, block.work[1] = stage, block.work[2] = 0u;
		if (!sort_dispatch(fx, cmd, draw, &block, groups))
			return 0;
	}
	return 1;
}

/* Draws ring `draw`, sorted, into the image and the layer: `clear` for the view's first ring, and `seed` to start
 * the layer with the explosion layer so far. */
static int ring_draw(AeronScene3D* s, AeronSceneParticlesFx* fx, AeronCommandBuffer* cmd, const PartDraw* draw,
					 int clear, int seed) {
	const AeronSceneCamera*  cam   = &s->camera;
	const AeronParticlePool* pool  = draw->desc.ring->pool;
	AeronTexture*            depth = Aeron_DepthTargetGetTexture(s->depth_rt);
	/* the lighting settings, the volume effects' */
	float                          to_sun[3], sun_color[3], brightness;
	AeronSceneVolumeEffectLighting lighting;
	AeronSceneVolumeFx_Settings(s, to_sun, sun_color, &lighting, &brightness);
	const int environment = s->pbr_environment_set && s->pbr_environment.diffuse && s->pbr_environment.sampler;
	AeronTexture* const environment_cube    = environment ? s->pbr_environment.diffuse : AeronSceneInternal_WhiteCubeTexture();
	AeronSampler* const environment_sampler = environment ? s->pbr_environment.sampler : fx->linear;
	/* the point lights, from the clusters built for this view */
	const int points = lighting.point_lights > 0.0f && s->cluster_ready && s->cluster_active && s->point_light_buffer &&
					   s->cluster_data_buffer && s->cluster_uniform.point_light_count > 0;
	AeronSceneClusterUniformGPU no_cluster;
	memset(&no_cluster, 0, sizeof no_cluster);

	/* The light, in the asset's units, as for the six-way sprites: the sun's colour is relative to the light the
	 * flipbook was fitted under; a point light's illuminance and the environment's are over the fitted
	 * illuminance; the environment lights a response over a third of the sphere, weighted: 2 pi / 3. Each look's
	 * smoke lighting multiplies them in the shader. */
	PartVS vertex_block;
	vertex_block_of(s, draw, &vertex_block);
	const float to_asset_units = 1.0f / lighting.fitted_illuminance;
	const float ambient_per_side =
		2.0943951f * lighting.ambient * (environment ? s->pbr_environment.diffuse_strength : 0.0f);
	for (int c = 0; c < 3; ++c) {
		vertex_block.to_sun[c]  = to_sun[c];
		vertex_block.sun[c]     = sun_color[c];
		vertex_block.ambient[c] = ambient_per_side * to_asset_units;
	}
	vertex_block.ambient[3] = points ? lighting.point_lights * to_asset_units : 0.0f;
	memcpy(vertex_block.environment_basis, s->lighting_uniform.environment_basis, sizeof vertex_block.environment_basis);

	PartFS fragment_block;
	memset(&fragment_block, 0, sizeof fragment_block);
	float eye[9];
	AeronSceneInternal_QuatToMat3(cam->ori, eye);
	for (int t = 0; t < 3; ++t) {
		fragment_block.camera[t]  = cam->pos[t];
		fragment_block.forward[t] = eye[6 + t];
	}
	fragment_block.camera[3]   = cam->near_z;
	fragment_block.pages[0]    = 1.0f / (float)pool->page_size;
	fragment_block.pages[1]    = 1.0f / (float)pool->flow_size;
	fragment_block.pages[2]    = brightness;
	fragment_block.viewport[0] = (float)cam->viewport.x;
	fragment_block.viewport[1] = (float)cam->viewport.y;
	AeronSceneInternal_FogGPU(s, &fragment_block.fog);

	AeronRenderTarget* layer = fx->layer_rt;
	AeronRenderPass*   pass  = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
		   .color_target             = fx->color_rt,
		   .extra_color_target_count = 1,
		   .extra_color_targets      = &layer,
		   .viewport                 = { 0, 0, fx->w, fx->h },
		   .clear_color              = clear,
		   .clear_color_rgba         = { 0.0f, 0.0f, 0.0f, 0.0f },
		   .command_buffer           = cmd,
		   .debug_label              = "Particles",
	   });
	if (!pass)
		return 0;
	if (seed) {
		float block[4], camera[4];
		AeronSceneVolumeFx_LayerGPU(s, block, camera);
		const float u[4] = { block[0] > 0.0f ? block[0] : 1.0f, 0.0f, 0.0f, 0.0f };
		Aeron_BindGraphicsPipeline(pass, fx->seed_pipe);
		AeronSceneVolumeFx_BindLayer(s, pass, AERON_SHADER_STAGE_FRAGMENT, 0);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, u, sizeof u);
		AeronSceneFullscreen_Draw(pass, NULL);
	}
	Aeron_BindGraphicsPipeline(pass, fx->pipe);
	/* the vertex shader; without point lights it reads neither of their buffers, and SDL wants every slot bound */
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_VERTEX, 0, environment_cube, environment_sampler);
	bind_ring(pass, draw->desc.ring);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 3, fx->entries);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 4, points ? s->point_light_buffer : pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 5, points ? s->cluster_data_buffer : pool->frames);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &vertex_block, sizeof vertex_block);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 1, points ? &s->cluster_uniform : &no_cluster,
						  sizeof no_cluster);
	/* the fragment shader */
	static const int maps[5] = { POOL_RESPONSES_A, POOL_RESPONSES_B, POOL_FIRE, POOL_COLOUR, POOL_FLOW };
	for (int m = 0; m < 5; ++m)
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, (uint32_t)m, pool->maps[maps[m]], fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 5, depth, fx->point);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 6, pool->grade, fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 7, pool->saturation, fx->linear);
	AeronSceneFogVolume_Bind(s, pass, AERON_SHADER_STAGE_FRAGMENT);
	/* the explosion layer so far: the volume effects' and the six-way sprites', whose smoke hides what's behind
	 * it */
	AeronSceneVolumeFx_BindLayer(s, pass, AERON_SHADER_STAGE_FRAGMENT, 1);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 0, draw->desc.ring->looks_buffer);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 1, pool->flipbooks);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 2, pool->frames);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fragment_block, sizeof fragment_block);
	Aeron_DrawInstanced(pass, 6u, draw->count, 0);
	Aeron_EndRenderPass(pass);
	return 1;
}

int AeronSceneParticlesFx_Draw(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!AeronSceneParticlesFx_Wanted(s))
		return 1;
	const AeronSceneCamera* cam = &s->camera;
	if (!Aeron_DepthTargetGetTexture(s->depth_rt) || !fx_targets(fx, cam->viewport.width, cam->viewport.height) ||
		!fx_composite_pipeline(s, fx))
		return 1;
	/* When the view has an explosion layer so far, from the volume effects or the six-way sprites, the particles'
	 * layer starts with it, so that what is drawn later reads both. */
	const int seed = AeronSceneVolumeFx_MarchedLayer(s) || AeronSceneSixwayFx_Layer(s);
	int       drawn = 0;
	for (int i = 0; i < fx->count; ++i) {
		const PartDraw* draw = &fx->list[i];
		if (!in_view(s, draw))
			continue;
		if (!ring_sort(s, fx, cmd, draw) || !ring_draw(s, fx, cmd, draw, !drawn, !drawn && seed))
			return 0;
		drawn = 1;
	}
	fx->drawn  = drawn;
	fx->merged = drawn && seed;
	return 1;
}

void AeronSceneParticlesFx_Composite(AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!fx || !fx->drawn || !fx->composite_pipe)
		return;
	/* the image is the viewport's size: uv as it is, and no clamp below the far edges */
	const float uv_scale[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	Aeron_GpuDebugPush(cmd, "Particles composite");
	Aeron_BindGraphicsPipeline(pass, fx->composite_pipe);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->color_rt), fx->point);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, uv_scale, sizeof uv_scale);
	AeronSceneFullscreen_Draw(pass, NULL);
	Aeron_GpuDebugPop(cmd);
}

AeronTexture* AeronSceneParticlesFx_Layer(const AeronScene3D* s) {
	const AeronSceneParticlesFx* fx = s->particles_fx;
	if (!fx || !fx->drawn)
		return NULL;
	return fx->layer_rt ? Aeron_RenderTargetGetTexture(fx->layer_rt) : NULL;
}

int AeronSceneParticlesFx_MergedLayer(const AeronScene3D* s) {
	return s->particles_fx && s->particles_fx->drawn && s->particles_fx->merged;
}
