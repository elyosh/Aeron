/*
 * The explosions' streamed levels (volume_internal.h).
 *
 * Levels 0 and 1 of the frames the explosions show, and of the frames they'll show next, are copied into a pool
 * shared by all assets:
 *   - two atlases: BC4 for level 0's density and both levels' flames, BC5 for level 1's density and temperature.
 *     Level 0's density and the flames share one, as young explosions are mostly flames and older ones mostly
 *     density: with an atlas each, one ran out while the other had room. Each is layers of ATLAS_SLOTS x ATLAS_SLOTS
 *     slots, and a level's bricks are a run of rows of a layer, as the pack lays them out, so a level is one copy;
 *   - an index and a flame index with a region per frame: level 0 from u 0, level 1 beside it.
 *
 * A streamed level is an entry, keyed by asset, frame and level, so explosions showing the same frame share it. It
 * goes from wanted to queued (the worker thread unpacks it into ordinary memory, adds the rows' place to its index
 * entries and copies it into a staging buffer), staged, then resident (copied into the pool). Unpacking straight into
 * the staging buffer is much slower: zstd reads back what it has written, and SDL's upload buffers are
 * write-combined on Metal and D3D12.
 *
 * A level's density or flames take one run of rows of a layer, or two when no gap is long enough: level 0's chunks
 * of up to 45 rows of a layer's 64 left gaps that the next ones didn't fit in, and the pool overflowed with a
 * quarter of its rows free. The worker gives each brick its run's place.
 *
 * The copies are spread over the display frames up to the one that needs each level (which can still copy it before
 * drawing): each display frame copies its share of what's waiting, soonest first, so frames changing together don't
 * all land on one display frame. An entry nobody
 * asked for in the last KEEP_EPOCHS display frames can be evicted when the pool is full, the least recently asked
 * for first. When a level doesn't fit, the explosion is drawn at a coarser level meanwhile (volume_effect.c).
 */
#include "volume_internal.h"

#include "aeron/log.h"
#include "aeron/sync.h"

#include <SDL3/SDL.h>
#include <zstd.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ENTRIES 512
/* the buckets that find looks entries up in by asset, frame and level: a power of 2, twice MAX_ENTRIES */
#define BUCKETS 1024
#define MAX_ASSETS 64
#define MAX_STAGES 24
/* 256 MB holds the busiest moment of a battle of 30 explosions with every explosion at the level it wants; 160 MB
 * left up to 4 at level 1, 128 MB up to 7 at level 2. */
#define DEFAULT_POOL_MB 256
/* The atlas that holds the flames: the BC4 one, with level 0's density. */
#define FLAME_ATLAS 0
/* The pool holds this many times more explosions at level 1 or finer than at level 0: every explosion read at
 * level 0 or 1 needs level 1 (level 0 reads its temperature there), so when level 0 doesn't fit them all, the others
 * still get level 1 instead of level 2. */
#define LEVEL1_EXPLOSIONS_PER_LEVEL0 2.0
#define REGIONS 128
/* An entry asked for in the last KEEP_EPOCHS display frames isn't evicted. With 2, the frames the explosions had
 * just left held the pool for a display frame more, and the frames they moved to didn't fit. */
#define KEEP_EPOCHS 1

enum { E_FREE, E_WANTED, E_QUEUED, E_STAGED, E_RESIDENT };

/* Rows of slots of an atlas: a layer, its first row, how many. */
typedef struct Run {
	int layer, row, count;
} Run;

typedef struct Entry {
	const AeronVolumeEffectAsset* asset;
	int                           frame, level, state;
	/* its rows in the density's atlas (0) and the flames' (1): how many, and the runs that hold them */
	int rows[2];
	Run run[2][2];
	int region;   /* its frame's index region, or -1 */
	int stage;    /* its staging buffer while queued or staged, or -1 */
	uint64_t used; /* the display frame (epoch) it was last asked for */
	float    due;  /* display frames until it's needed: the least asked for this epoch */
	/* the parts' places in the staging buffer, set when it's unpacked */
	uint32_t density_at, flames_at, index_at, flame_index_at, index_rows;
	uint32_t bytes;   /* what its copies carry */
	volatile int done; /* set by whoever unpacks it: 1 done, -1 failed */
	int          next; /* the next entry in its bucket, plus 1 (0: none) */
} Entry;

typedef struct Stage {
	AeronStagingBuffer* buffer;
	uint8_t*            mapped;
	uint32_t            size;
	int                 busy;
} Stage;

typedef struct Atlas {
	AeronTexture* texture;
	int           block_bytes, layers;
	uint64_t      used[MAX_LAYERS]; /* a bit per row of slots */
	const char*   name;
} Atlas;

static struct {
	AeronVolumeEffectStreaming    settings;
	int                           made, failed, hooked;
	const AeronVolumeEffectAsset* assets[MAX_ASSETS];
	int                           asset_count;
	/* the pool, made for bricks per axis nb[0] (level 0) and nb[1] (level 1) */
	int     nb[2];
	Atlas   atlas[2]; /* BC4: level 0's density and the flames (FLAME_ATLAS); BC5: level 1's density and temperature */
	AeronTexture *index, *flame_index;
	int     index_size[3], region_w, region_h, region_d, regions_per_row;
	const AeronVolumeEffectAsset* region_asset[REGIONS];
	int                           region_frame[REGIONS], region_levels[REGIONS];
	Entry   entries[MAX_ENTRIES];
	int     bucket[BUCKETS]; /* the first entry in each bucket, plus 1 (0: none) */
	Stage   stages[MAX_STAGES];
	uint64_t epoch, last_ns;
	float    display_dt;
	int      overflow_logged, fail_logged;
	/* the worker */
	SDL_Thread*    thread;
	SDL_Mutex*     lock;
	SDL_Semaphore* wake;
	int            quit;
	int            queue[MAX_ENTRIES];
	int            queue_head, queue_tail;
	/* unpacking on the render thread (synchronous mode) */
	ZSTD_DCtx* dctx;
	uint8_t*   local;
	size_t     local_cap;
	AeronVolumeEffectStreamingStats stats;
} g;

/* ---- the pool ---- */

static int region_origin_u(int r) {
	return (r % g.regions_per_row) * g.region_w;
}

static int region_origin_w(int r) {
	return (r / g.regions_per_row) * g.region_d;
}

static const PackChunk* entry_chunk(const Entry* e) {
	return e->asset->level_chunk[(size_t)e->frame * e->asset->levels + e->level];
}

static uint64_t row_mask(int row, int rows) {
	return (rows >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << rows) - 1)) << row;
}

/* The free gaps of an atlas: the shortest that holds `rows` (fit), and the longest (longest). */
static void atlas_gaps(const Atlas* at, int rows, Run* fit, Run* longest) {
	fit->count = longest->count = 0;
	for (int l = 0; l < at->layers; ++l)
		for (int r = 0; r < ATLAS_SLOTS;) {
			if (at->used[l] >> r & 1) {
				++r;
				continue;
			}
			int n = 0;
			while (r + n < ATLAS_SLOTS && !(at->used[l] >> (r + n) & 1))
				++n;
			if (n >= rows && (!fit->count || n < fit->count))
				*fit = (Run) { l, r, n };
			if (n > longest->count)
				*longest = (Run) { l, r, n };
			r += n;
		}
}

/* Room for `rows` rows: the shortest gap that holds them, or when none does, the longest gap and then the shortest
 * that holds the rest. 0 if they don't fit. */
static int atlas_alloc(Atlas* at, int rows, Run out[2]) {
	memset(out, 0, 2 * sizeof *out);
	if (rows <= 0)
		return 1;
	if (rows > ATLAS_SLOTS)
		return 0;
	Run fit, longest;
	atlas_gaps(at, rows, &fit, &longest);
	if (fit.count) {
		out[0] = (Run) { fit.layer, fit.row, rows };
		at->used[fit.layer] |= row_mask(fit.row, rows);
		return 1;
	}
	if (!longest.count)
		return 0;
	at->used[longest.layer] |= row_mask(longest.row, longest.count);
	atlas_gaps(at, rows - longest.count, &fit, &(Run) { 0 });
	if (!fit.count) {
		at->used[longest.layer] &= ~row_mask(longest.row, longest.count);
		return 0;
	}
	out[0] = longest;
	out[1] = (Run) { fit.layer, fit.row, rows - longest.count };
	at->used[fit.layer] |= row_mask(fit.row, out[1].count);
	return 1;
}

static void atlas_free(Atlas* at, Run run[2]) {
	for (int k = 0; k < 2; ++k) {
		if (run[k].count > 0)
			at->used[run[k].layer] &= ~row_mask(run[k].row, run[k].count);
		run[k].count = 0;
	}
}

/* A brick's place from its row in the level's chunk: the run it falls in. */
static void run_place(const Run run[2], int row, uint8_t* out_row, uint8_t* out_layer) {
	const int second = row >= run[0].count;
	*out_row         = (uint8_t)(run[second].row + (second ? row - run[0].count : row));
	*out_layer       = (uint8_t)run[second].layer;
}

/* The bucket of the entries for frame `frame` of asset `a` at level `level`. */
static int bucket_of(const AeronVolumeEffectAsset* a, int frame, int level) {
	return (int)(((uint32_t)((uintptr_t)a >> 4) * 31u + (uint32_t)frame * STREAMED_LEVELS + (uint32_t)level) & (BUCKETS - 1));
}

/* Frees what an entry holds (not while the worker has it). */
static void entry_release(Entry* e) {
	if (e->state == E_FREE)
		return;
	/* out of its bucket */
	int* link = &g.bucket[bucket_of(e->asset, e->frame, e->level)];
	while (*link && *link != (int)(e - g.entries) + 1)
		link = &g.entries[*link - 1].next;
	if (*link)
		*link = e->next;
	if (e->state >= E_QUEUED) {
		atlas_free(&g.atlas[e->level], e->run[0]);
		atlas_free(&g.atlas[FLAME_ATLAS], e->run[1]);
	}
	if (e->region >= 0) {
		g.region_levels[e->region] &= ~(1 << e->level);
		if (!g.region_levels[e->region])
			g.region_asset[e->region] = NULL;
	}
	if (e->stage >= 0) {
		Stage* st = &g.stages[e->stage];
		if (st->mapped)
			Aeron_UnmapStagingBuffer(st->buffer);
		st->mapped = NULL, st->busy = 0;
	}
	memset(e, 0, sizeof *e);
	e->state = E_FREE, e->region = e->stage = -1;
}

/* Waits until the worker has finished everything queued. */
static void drain(void) {
	for (int i = 0; i < MAX_ENTRIES; ++i)
		while (g.entries[i].state == E_QUEUED && !Aeron_AtomicLoad((volatile int*)&g.entries[i].done))
			SDL_Delay(1);
}

static void pool_destroy(void) {
	drain();
	for (int i = 0; i < MAX_ENTRIES; ++i)
		entry_release(&g.entries[i]);
	for (int a = 0; a < 2; ++a) {
		if (g.atlas[a].texture)
			Aeron_DestroyTexture(g.atlas[a].texture);
		memset(&g.atlas[a], 0, sizeof g.atlas[a]);
	}
	if (g.index)
		Aeron_DestroyTexture(g.index);
	if (g.flame_index)
		Aeron_DestroyTexture(g.flame_index);
	g.index = g.flame_index = NULL;
	for (int r = 0; r < REGIONS; ++r)
		g.region_asset[r] = NULL, g.region_levels[r] = 0;
	g.made = g.failed = 0;
}

static void shutdown_hook(void) {
	pool_destroy();
	if (g.thread) {
		SDL_LockMutex(g.lock);
		g.quit = 1;
		SDL_UnlockMutex(g.lock);
		SDL_SignalSemaphore(g.wake);
		SDL_WaitThread(g.thread, NULL);
	}
	if (g.wake)
		SDL_DestroySemaphore(g.wake);
	if (g.lock)
		SDL_DestroyMutex(g.lock);
	for (int i = 0; i < MAX_STAGES; ++i)
		if (g.stages[i].buffer)
			Aeron_DestroyStagingBuffer(g.stages[i].buffer);
	ZSTD_freeDCtx(g.dctx);
	free(g.local);
	const AeronVolumeEffectStreaming settings = g.settings;
	memset(&g, 0, sizeof g);
	g.settings = settings;
}

static AeronTexture* pool_texture(int w, int h, int d, AeronTextureFormat format, const char* name) {
	const AeronTextureDesc desc = { .width = w, .height = h, .depth = d, .mip_count = 1, .format = format,
									.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST, .debug_name = name };
	if (!Aeron_TextureDescSupported(&desc)) {
		Aeron_LogError(VFX_LOG, "the GPU can't make the %s (%d x %d x %d)", name, w, h, d);
		return NULL;
	}
	return Aeron_CreateTexture(&desc);
}

/* Makes the pool for the registered assets' sizes, if it isn't. 0 if it can't be made. */
static int pool_make(void) {
	if (!g.hooked) {
		Aeron_AddRenderShutdownHook(shutdown_hook);
		g.hooked = 1;
	}
	int nb[2] = { 0, 0 };
	for (int i = 0; i < g.asset_count; ++i)
		for (int L = 0; L < STREAMED_LEVELS; ++L)
			nb[L] = g.assets[i]->level_nb[L] > nb[L] ? g.assets[i]->level_nb[L] : nb[L];
	if (g.made && (nb[0] > g.nb[0] || nb[1] > g.nb[1]))
		pool_destroy();
	if (g.made || g.failed)
		return g.made;
	if (!nb[0])
		return 0;
	g.failed = 1;
	g.nb[0] = nb[0], g.nb[1] = nb[1];
	/* The pool's memory between the atlases, from the assets: what an explosion read at level 0 needs on average per
	 * frame in each (level 0's density and the flames; level 1), with LEVEL1_EXPLOSIONS_PER_LEVEL0 explosions at
	 * level 1 for each at level 0. A BC5 row is twice a BC4 row. */
	double bc4 = 0.0, bc5 = 0.0;
	for (int i = 0; i < g.asset_count; ++i) {
		const AeronVolumeEffectAsset* as = g.assets[i];
		for (int f = 0; f < as->frames; ++f) {
			const PackChunk* c0 = as->level_chunk[(size_t)f * as->levels];
			const PackChunk* c1 = as->level_chunk[(size_t)f * as->levels + 1];
			bc4 += c0->rows + c0->flame_rows + c1->flame_rows;
			bc5 += c1->rows;
		}
	}
	const double mb       = g.settings.pool_mb > 0 ? g.settings.pool_mb : DEFAULT_POOL_MB;
	const double layer_mb = (double)ATLAS_SLOTS * SLOT * ATLAS_SLOTS * SLOT * SLOT / 2.0 / (1024.0 * 1024.0); /* BC4 */
	const double w5       = 2.0 * LEVEL1_EXPLOSIONS_PER_LEVEL0 * bc5;
	const double share[2] = { bc4 + w5 > 0.0 ? bc4 / (bc4 + w5) : 0.6, bc4 + w5 > 0.0 ? w5 / (bc4 + w5) : 0.4 };
	static const char* const names[2]   = { "explosion streamed density and flames", "explosion streamed density and temperature" };
	const AeronTextureFormat formats[2] = { AERON_TEXTURE_FORMAT_BC4_R_UNORM, AERON_TEXTURE_FORMAT_BC5_RG_UNORM };
	for (int a = 0; a < 2; ++a) {
		Atlas* at       = &g.atlas[a];
		at->block_bytes = a == 1 ? 16 : 8;
		at->layers      = (int)lround(mb * share[a] / (layer_mb * (a == 1 ? 2.0 : 1.0)));
		at->layers      = at->layers < 1 ? 1 : at->layers > MAX_LAYERS ? MAX_LAYERS : at->layers;
		at->name        = names[a];
		at->texture     = pool_texture(ATLAS_SLOTS * SLOT, ATLAS_SLOTS * SLOT, at->layers * SLOT, formats[a], names[a]);
		if (!at->texture)
			return 0;
	}
	/* the index regions: level 0, then level 1, rows per slice made even as the pack stores them */
	g.region_w        = nb[0] + nb[1];
	g.region_h        = (nb[0] + 1) & ~1;
	g.region_d        = nb[0];
	g.regions_per_row = MAX_TEXTURE_SIZE / g.region_w;
	g.index_size[0]   = g.regions_per_row * g.region_w;
	g.index_size[1]   = g.region_h;
	g.index_size[2]   = (REGIONS + g.regions_per_row - 1) / g.regions_per_row * g.region_d;
	g.index           = pool_texture(g.index_size[0], g.index_size[1], g.index_size[2], AERON_TEXTURE_FORMAT_RGBA16_UNORM,
									 "explosion streamed index");
	g.flame_index     = pool_texture(g.index_size[0], g.index_size[1], g.index_size[2], AERON_TEXTURE_FORMAT_RGBA8_UNORM,
									 "explosion streamed flame index");
	if (!g.index || !g.flame_index)
		return 0;
	for (int i = 0; i < MAX_ENTRIES; ++i)
		g.entries[i].region = g.entries[i].stage = -1;
	g.made = 1, g.failed = 0;
	Aeron_LogInfo(VFX_LOG, "streamed levels' pool: %d BC4 + %d BC5 layers (%.0f MB), %d index regions", g.atlas[0].layers,
				  g.atlas[1].layers, (g.atlas[0].layers + 2.0 * g.atlas[1].layers) * layer_mb, REGIONS);
	return 1;
}

/* ---- unpacking ---- */

/* Unpacks an entry's chunk into ordinary memory (*local), adds its rows' places to the occupied bricks' index entries,
 * and copies it into `mapped` in one pass. */
static int unpack(Entry* e, ZSTD_DCtx* dctx, uint8_t** local, size_t* cap, uint8_t* mapped) {
	const AeronVolumeEffectAsset* a = e->asset;
	const PackChunk*              c = entry_chunk(e);
	if (*cap < c->size) {
		uint8_t* grown = realloc(*local, c->size);
		if (!grown)
			return 0;
		*local = grown, *cap = c->size;
	}
	const size_t z = ZSTD_decompressDCtx(dctx, *local, c->size, a->pack + c->offset, c->packed);
	if (ZSTD_isError(z) || z != c->size)
		return 0;
	const PackLevelHead* h = VfxLevelHead(a, c, *local, e->level);
	if (!h)
		return 0;
	/* the index's texels are 8 bytes (an occupied brick's slot in the low bytes of r, g and b, alpha 0x8000 and more),
	 * the flame index's 4 */
	uint8_t *index = *local + h->index_at, *fidx = *local + h->flame_index_at;
	for (uint32_t x = 0; x < h->nb; ++x)
		for (uint32_t y = 0; y < h->nb; ++y)
			for (uint32_t zz = 0; zz < h->nb; ++zz) {
				const size_t s = ((size_t)x * h->index_rows + y) * PACK_INDEX_ROW + zz;
				if (!(index[s * 8 + 7] & 0x80))
					continue;
				run_place(e->run[0], index[s * 8 + 2], &index[s * 8 + 2], &index[s * 8 + 4]);
				if (fidx[s * 4] != 255)
					run_place(e->run[1], fidx[s * 4 + 1], &fidx[s * 4 + 1], &fidx[s * 4 + 2]);
			}
	memcpy(mapped, *local, c->size);
	e->density_at = h->density_at, e->flames_at = h->flames_at, e->index_at = h->index_at, e->flame_index_at = h->flame_index_at;
	e->index_rows = h->index_rows;
	e->bytes      = pack_slots_bytes(h->rows, e->level == 0 ? 8 : 16) + pack_slots_bytes(h->flame_rows, 8) +
				pack_index_bytes(h->nb, h->index_rows) + pack_flame_index_bytes(h->nb, h->index_rows);
	return 1;
}

static int SDLCALL worker_main(void* user) {
	(void)user;
	ZSTD_DCtx* dctx  = ZSTD_createDCtx();
	uint8_t*   local = NULL;
	size_t     cap   = 0;
	for (;;) {
		SDL_WaitSemaphore(g.wake);
		SDL_LockMutex(g.lock);
		if (g.quit) {
			SDL_UnlockMutex(g.lock);
			break;
		}
		if (g.queue_head == g.queue_tail) {
			SDL_UnlockMutex(g.lock);
			continue;
		}
		Entry* e = &g.entries[g.queue[g.queue_head++ % MAX_ENTRIES]];
		SDL_UnlockMutex(g.lock);
		const int ok = dctx && unpack(e, dctx, &local, &cap, g.stages[e->stage].mapped);
		Aeron_AtomicStore((volatile int*)&e->done, ok ? 1 : -1);
	}
	free(local);
	ZSTD_freeDCtx(dctx);
	return 0;
}

static int worker_start(void) {
	if (g.thread)
		return 1;
	g.lock   = g.lock ? g.lock : SDL_CreateMutex();
	g.wake   = g.wake ? g.wake : SDL_CreateSemaphore(0);
	g.thread = g.lock && g.wake ? SDL_CreateThread(worker_main, "aeron-explosion-unpack", NULL) : NULL;
	if (!g.thread)
		Aeron_LogError(VFX_LOG, "the explosions' unpacking thread can't be made: %s", SDL_GetError());
	return g.thread != NULL;
}

/* ---- entries ---- */

static Entry* find(const AeronVolumeEffectAsset* a, int frame, int level) {
	for (int i = g.bucket[bucket_of(a, frame, level)]; i; i = g.entries[i - 1].next) {
		Entry* e = &g.entries[i - 1];
		if (e->asset == a && e->frame == frame && e->level == level)
			return e;
	}
	return NULL;
}

static int evictable(const Entry* e) {
	return (e->state == E_RESIDENT || e->state == E_STAGED || e->state == E_WANTED) && e->used + KEEP_EPOCHS <= g.epoch;
}

/* Evicts the least recently asked for entry that holds rows of atlas `atlas` (3: an index region; -1: any). 0 if
 * there is none. */
static int evict(int atlas) {
	Entry* best = NULL;
	for (int i = 0; i < MAX_ENTRIES; ++i) {
		Entry* e = &g.entries[i];
		if (!evictable(e))
			continue;
		const int holds = atlas < 0 || (atlas == 3 && e->region >= 0) ||
						  (atlas < 2 && e->state >= E_QUEUED &&
						   ((e->level == atlas && e->rows[0] > 0) || (atlas == FLAME_ATLAS && e->rows[1] > 0)));
		if (holds && (!best || e->used < best->used))
			best = e;
	}
	if (!best)
		return 0;
	entry_release(best);
	return 1;
}

/* The pool's rows and index region for an entry, evicting what it must. */
static int place(Entry* e) {
	const PackChunk* c = entry_chunk(e);
	e->rows[0] = c->rows, e->rows[1] = c->flame_rows;
	int r = -1;
	for (int i = 0; i < REGIONS && r < 0; ++i)
		if (g.region_asset[i] == e->asset && g.region_frame[i] == e->frame)
			r = i;
	while (r < 0) {
		for (int i = 0; i < REGIONS && r < 0; ++i)
			if (!g.region_asset[i])
				r = i;
		if (r < 0 && !evict(3))
			return 0;
	}
	while (!atlas_alloc(&g.atlas[e->level], e->rows[0], e->run[0]))
		if (!evict(e->level))
			return 0;
	while (!atlas_alloc(&g.atlas[FLAME_ATLAS], e->rows[1], e->run[1]))
		if (!evict(FLAME_ATLAS)) {
			atlas_free(&g.atlas[e->level], e->run[0]);
			return 0;
		}
	/* evicting may have freed the region it found */
	if (!g.region_asset[r] || g.region_asset[r] != e->asset || g.region_frame[r] != e->frame) {
		g.region_asset[r] = e->asset, g.region_frame[r] = e->frame, g.region_levels[r] = 0;
	}
	g.region_levels[r] |= 1 << e->level;
	e->region = r;
	return 1;
}

/* A free staging buffer of at least `size` bytes, mapped; -1 if there is none. */
static int stage_take(uint32_t size) {
	int pick = -1;
	for (int i = 0; i < MAX_STAGES && pick < 0; ++i)
		if (g.stages[i].buffer && !g.stages[i].busy && g.stages[i].size >= size)
			pick = i;
	for (int i = 0; i < MAX_STAGES && pick < 0; ++i)
		if (!g.stages[i].busy) {
			Stage* st = &g.stages[i];
			if (st->buffer)
				Aeron_DestroyStagingBuffer(st->buffer);
			/* the largest streamed chunk of the registered assets, so the buffer serves any of them */
			uint32_t want = size;
			for (int k = 0; k < g.asset_count; ++k)
				want = g.assets[k]->largest_streamed > want ? g.assets[k]->largest_streamed : want;
			st->buffer = Aeron_CreateStagingBuffer(want, "explosion streamed level");
			st->size   = st->buffer ? want : 0;
			if (st->buffer)
				pick = i;
		}
	if (pick < 0)
		return -1;
	Stage* st  = &g.stages[pick];
	st->mapped = Aeron_MapStagingBuffer(st->buffer);
	if (!st->mapped)
		return -1;
	st->busy = 1;
	return pick;
}

static void queue_push(int i) {
	SDL_LockMutex(g.lock);
	g.queue[g.queue_tail++ % MAX_ENTRIES] = i;
	SDL_UnlockMutex(g.lock);
	SDL_SignalSemaphore(g.wake);
}

/* ---- the API ---- */

void VfxStream_Register(const AeronVolumeEffectAsset* a) {
	if (!a || g.asset_count >= MAX_ASSETS)
		return;
	for (int i = 0; i < g.asset_count; ++i)
		if (g.assets[i] == a)
			return;
	g.assets[g.asset_count++] = a;
}

void VfxStream_Forget(const AeronVolumeEffectAsset* a) {
	drain();
	for (int i = 0; i < MAX_ENTRIES; ++i)
		if (g.entries[i].state != E_FREE && g.entries[i].asset == a)
			entry_release(&g.entries[i]);
	for (int i = 0; i < g.asset_count; ++i)
		if (g.assets[i] == a) {
			g.assets[i] = g.assets[--g.asset_count];
			break;
		}
}

int VfxStream_Want(const AeronVolumeEffectAsset* a, int frame, int level, float seconds_until_due) {
	if (!a || level < 0 || level >= STREAMED_LEVELS || level >= a->levels || frame < 0 || frame >= a->frames)
		return 0;
	const float frames_until_due = fmaxf(seconds_until_due, 0.0f) / (g.display_dt > 0.0f ? g.display_dt : 1.0f / 60.0f);
	Entry* e = find(a, frame, level);
	if (!e) {
		for (int i = 0; i < MAX_ENTRIES && !e; ++i)
			if (g.entries[i].state == E_FREE)
				e = &g.entries[i];
		if (!e && evict(-1))
			for (int i = 0; i < MAX_ENTRIES && !e; ++i)
				if (g.entries[i].state == E_FREE)
					e = &g.entries[i];
		if (!e)
			return 0;
		memset(e, 0, sizeof *e);
		e->asset = a, e->frame = frame, e->level = level, e->state = E_WANTED;
		e->region = e->stage = -1;
		e->due    = frames_until_due;
		const int b = bucket_of(a, frame, level);
		e->next     = g.bucket[b];
		g.bucket[b] = (int)(e - g.entries) + 1;
	}
	e->due  = e->used == g.epoch ? fminf(e->due, frames_until_due) : frames_until_due;
	e->used = g.epoch;
	return e->state == E_RESIDENT;
}

int VfxStream_Resident(const AeronVolumeEffectAsset* a, int frame, int level) {
	const Entry* e = find(a, frame, level);
	return e && e->state == E_RESIDENT;
}

int VfxStream_Place(const AeronVolumeEffectAsset* a, int frame, int level, VfxPlace* p) {
	const Entry* e = find(a, frame, level);
	if (!e || e->state != E_RESIDENT)
		return 0;
	memset(p, 0, sizeof *p);
	p->density     = g.atlas[level].texture;
	p->coarse      = g.atlas[1].texture;
	p->flames      = g.atlas[FLAME_ATLAS].texture;
	p->index       = g.index;
	p->flame_index = g.flame_index;
	for (int t = 0; t < 3; ++t) {
		const int size[3] = { ATLAS_SLOTS * SLOT, ATLAS_SLOTS * SLOT, 0 };
		p->density_size[t] = t < 2 ? size[t] : g.atlas[level].layers * SLOT;
		p->coarse_size[t]  = t < 2 ? size[t] : g.atlas[1].layers * SLOT;
		p->flames_size[t]  = t < 2 ? size[t] : g.atlas[FLAME_ATLAS].layers * SLOT;
		p->index_size[t]   = g.index_size[t];
	}
	p->u      = region_origin_u(e->region) + (level == 0 ? 0 : g.nb[0]);
	p->w      = region_origin_w(e->region);
	p->temp_u = g.nb[0];
	return 1;
}

void VfxStream_CountLate(void) {
	++g.stats.late;
}

/* An entry's copies into the pool. */
static int entry_copies(const Entry* e, AeronStagedTextureCopy* out) {
	AeronStagingBuffer* b = g.stages[e->stage].buffer;
	int                 n = 0;
	/* each run's rows: the part's slices hold all its rows, so a second run starts that many rows into each slice */
	for (int part = 0; part < 2; ++part) {
		const int      block_bytes = part == 0 && e->level == 1 ? 16 : 8;
		const uint32_t at          = part == 0 ? e->density_at : e->flames_at;
		for (int k = 0; k < 2; ++k) {
			const Run* r = &e->run[part][k];
			if (r->count <= 0)
				continue;
			const uint32_t skip = k == 0 ? 0u : (uint32_t)e->run[part][0].count * 3u * ATLAS_SLOTS * 3u * (uint32_t)block_bytes;
			out[n++] = (AeronStagedTextureCopy) { .buffer = b, .texture = g.atlas[part == 0 ? e->level : FLAME_ATLAS].texture, .y = r->row * SLOT,
												  .z = r->layer * SLOT, .width = ATLAS_SLOTS * SLOT, .height = r->count * SLOT,
												  .depth = SLOT, .offset = at + skip, .rows_per_slice = (uint32_t)e->rows[part] * SLOT };
		}
	}
	const int nb = e->asset->level_nb[e->level];
	const int u  = region_origin_u(e->region) + (e->level == 0 ? 0 : g.nb[0]), w = region_origin_w(e->region);
	for (int part = 0; part < 2; ++part)
		out[n++] = (AeronStagedTextureCopy) { .buffer = b, .texture = part ? g.flame_index : g.index, .x = u, .z = w, .width = nb,
											  .height = (int)e->index_rows, .depth = nb, .offset = part ? e->flame_index_at : e->index_at,
											  .row_length = PACK_INDEX_ROW, .rows_per_slice = e->index_rows };
	return n;
}

static int cmp_due(const void* a, const void* b) {
	const float x = g.entries[*(const int*)a].due, y = g.entries[*(const int*)b].due;
	return (x > y) - (x < y);
}

/* The worker's finished entries become staged (in synchronous mode, it waits for all of them). The newly staged ones
 * go in `fresh` (MAX_ENTRIES), soonest due first; returns how many. */
static int collect(int sync, int* fresh) {
	int n = 0;
	for (int i = 0; i < MAX_ENTRIES; ++i) {
		Entry* e = &g.entries[i];
		if (e->state != E_QUEUED)
			continue;
		if (sync)
			while (!Aeron_AtomicLoad((volatile int*)&e->done))
				SDL_Delay(0);
		const int done = Aeron_AtomicLoad((volatile int*)&e->done);
		if (!done)
			continue;
		Stage* st = &g.stages[e->stage];
		Aeron_UnmapStagingBuffer(st->buffer);
		st->mapped = NULL;
		if (done > 0) {
			e->state    = E_STAGED;
			fresh[n++] = i;
		} else {
			if (!g.fail_logged)
				Aeron_LogError(VFX_LOG, "an explosion's frame %d level %d can't be unpacked; it's drawn coarser", e->frame, e->level);
			g.fail_logged = 1;
			entry_release(e);
		}
	}
	qsort(fresh, (size_t)n, sizeof fresh[0], cmp_due);
	return n;
}

/* Display frames after this one before an entry is needed: the frame that needs it can still copy it before drawing,
 * so it has this many + 1 chances to be copied. Rounded down a little, so a frame drawn slightly early never finds
 * it missing. */
static int frames_left(const Entry* e) {
	const int left = (int)ceilf(e->due - 0.01f);
	return left > 0 ? left : 0;
}

/* Records the copies of the staged entries `list` (n of them, soonest due first): those needed by this display frame,
 * then the share of the rest that spreads it evenly over the display frames up to the one that needs it; all of them
 * in synchronous mode. 0 if the copies can't be recorded. */
static int copy_staged(AeronCommandBuffer* cmd, const int* list, int n, int sync) {
	double target = 0.0;
	for (int k = 0; k < n; ++k)
		target += g.entries[list[k]].bytes / (double)(frames_left(&g.entries[list[k]]) + 1);
	static AeronStagedTextureCopy copies[MAX_ENTRIES * 6];
	int                           nc = 0, copied = 0;
	double                        bytes = 0.0;
	for (; copied < n; ++copied) {
		Entry* e = &g.entries[list[copied]];
		if (!sync && frames_left(e) > 0 && bytes >= target)
			break;
		nc += entry_copies(e, copies + nc);
		bytes += e->bytes;
	}
	if (nc && !Aeron_UploadTextureFromStagingCmd(cmd, copies, (uint32_t)nc)) {
		Aeron_LogError(VFX_LOG, "the streamed levels' copies failed: %s", Aeron_RenderLastError());
		for (int k = 0; k < copied; ++k)
			entry_release(&g.entries[list[k]]);
		return 0;
	}
	/* the staging buffers can be mapped again: that gives fresh memory while the GPU may still read these */
	for (int k = 0; k < copied; ++k) {
		Entry* e                = &g.entries[list[k]];
		g.stages[e->stage].busy = 0;
		e->stage                = -1;
		e->state                = E_RESIDENT;
	}
	g.stats.copies += (uint32_t)nc;
	g.stats.copied_bytes += (uint32_t)bytes;
	g.stats.copied_total += (uint64_t)bytes;
	return 1;
}

int VfxStream_Update(AeronCommandBuffer* cmd) {
	g.stats.copies = 0, g.stats.copied_bytes = 0;
	const uint64_t now = SDL_GetTicksNS();
	if (g.settings.display_seconds > 0.0f)
		g.display_dt = g.settings.display_seconds;
	else if (g.last_ns) {
		const float dt = (float)((now - g.last_ns) / 1e9);
		g.display_dt   = g.display_dt > 0.0f ? 0.9f * g.display_dt + 0.1f * fminf(fmaxf(dt, 1.0f / 480.0f), 0.1f) : 1.0f / 60.0f;
	}
	g.last_ns = now;
	if (!pool_make()) {
		++g.epoch;
		return 1;
	}
	const int sync = g.settings.synchronous;
	int       order[MAX_ENTRIES], n = 0;
	(void)collect(sync, order);
	/* drop what nobody asks for any more */
	for (int i = 0; i < MAX_ENTRIES; ++i) {
		Entry* e = &g.entries[i];
		if ((e->state == E_WANTED && e->used != g.epoch) || (e->state == E_STAGED && e->used + KEEP_EPOCHS <= g.epoch))
			entry_release(e);
	}
	/* new work, the soonest due first; in synchronous mode only what's needed now, unpacked here */
	for (int i = 0; i < MAX_ENTRIES; ++i)
		if (g.entries[i].state == E_WANTED && (!sync || g.entries[i].due <= 0.0f))
			order[n++] = i;
	qsort(order, (size_t)n, sizeof order[0], cmp_due);
	for (int k = 0; k < n; ++k) {
		Entry* e = &g.entries[order[k]];
		if (!place(e)) {
			++g.stats.overflows;
			if (!g.overflow_logged)
				Aeron_LogWarn(VFX_LOG, "the streamed levels' pool is full; explosions are drawn coarser meanwhile");
			g.overflow_logged = 1;
			e->rows[0] = e->rows[1] = 0;
			continue;
		}
		e->state = E_QUEUED;
		e->stage = stage_take(entry_chunk(e)->size);
		if (e->stage < 0) {
			/* no staging buffer free: back to wanted, without its rows */
			atlas_free(&g.atlas[e->level], e->run[0]);
			atlas_free(&g.atlas[FLAME_ATLAS], e->run[1]);
			g.region_levels[e->region] &= ~(1 << e->level);
			if (!g.region_levels[e->region])
				g.region_asset[e->region] = NULL;
			e->region = -1, e->state = E_WANTED, e->stage = -1;
			break;
		}
		e->done = 0;
		if (sync) {
			if (!g.dctx)
				g.dctx = ZSTD_createDCtx();
			const int ok = g.dctx && unpack(e, g.dctx, &g.local, &g.local_cap, g.stages[e->stage].mapped);
			Aeron_UnmapStagingBuffer(g.stages[e->stage].buffer);
			g.stages[e->stage].mapped = NULL;
			if (ok)
				e->state = E_STAGED;
			else
				entry_release(e);
		} else if (worker_start())
			queue_push(order[k]);
		else {
			entry_release(e);
			break;
		}
	}
	/* the copies, of everything staged */
	n = 0;
	for (int i = 0; i < MAX_ENTRIES; ++i)
		if (g.entries[i].state == E_STAGED)
			order[n++] = i;
	qsort(order, (size_t)n, sizeof order[0], cmp_due);
	const int ok = copy_staged(cmd, order, n, sync);
	++g.epoch;
	return ok;
}

int VfxStream_Prepare(void) { return g.asset_count == 0 || pool_make(); }

void VfxStream_Capacity(int rows[2]) {
	rows[0] = rows[1] = 0;
	if (!pool_make())
		return;
	for (int a = 0; a < 2; ++a)
		rows[a] = g.atlas[a].layers * ATLAS_SLOTS;
}

/* ---- settings and statistics ---- */

void AeronVolumeEffect_SetStreaming(const AeronVolumeEffectStreaming* s) {
	if (!s)
		return;
	const int resize = s->pool_mb != g.settings.pool_mb;
	g.settings       = *s;
	if (resize && g.made)
		pool_destroy();
}

void AeronVolumeEffect_GetStreamingStats(AeronVolumeEffectStreamingStats* out) {
	if (!out)
		return;
	AeronVolumeEffectStreamingStats s = g.stats;
	for (int a = 0; a < 2; ++a) {
		s.rows[a] = g.atlas[a].layers * ATLAS_SLOTS, s.rows_used[a] = 0;
		for (int l = 0; l < g.atlas[a].layers; ++l)
			for (int r = 0; r < ATLAS_SLOTS; ++r)
				s.rows_used[a] += (int)((g.atlas[a].used[l] >> r) & 1);
	}
	s.regions = g.made ? REGIONS : 0, s.regions_used = 0;
	for (int r = 0; r < REGIONS; ++r)
		s.regions_used += g.region_asset[r] != NULL;
	s.resident = s.waiting = 0;
	for (int i = 0; i < MAX_ENTRIES; ++i) {
		s.resident += g.entries[i].state == E_RESIDENT;
		s.waiting += g.entries[i].state == E_WANTED || g.entries[i].state == E_QUEUED || g.entries[i].state == E_STAGED;
	}
	*out = s;
}
