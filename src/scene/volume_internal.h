/*
 * The explosions' internals, shared by volume_effect.c (loading, the light passes, the march) and volume_stream.c
 * (the streamed levels).
 *
 * An asset keeps its pack in memory, compressed. Levels STREAMED_LEVELS and coarser, the glow and the tables of
 * every frame are on the GPU from the load on, in the asset's own textures. The finer levels are streamed: a worker
 * thread unpacks the frames the explosions will show into staging buffers, and they're copied into one pool shared by
 * all assets (docs/explosion_volume_plan.md, section 6.2).
 */
#ifndef AERON_SCENE_VOLUME_INTERNAL_H
#define AERON_SCENE_VOLUME_INTERNAL_H

#include "aeron/render.h"
#include "aeron/scene/volume_effect.h"
#include "aeron/scene/volume_pack.h"

#include <stddef.h>
#include <stdint.h>

#define VFX_LOG "aeron.volume"

/* The pack's bricks: 10^3 voxels stored as 12^3 texels. */
#define BRICK 10
#define SLOT 12
#define BLOCKS_PER_SLOT PACK_BLOCKS_PER_SLOT
#define MAX_LEVELS 8
/* Atlas layers: ATLAS_SLOTS x ATLAS_SLOTS slots, as the pack lays its bricks out (768 texels, so a row of blocks is a
 * multiple of 256 bytes), at most MAX_LAYERS of them (2040 texels deep, under the 2048 that every backend allows). */
#define ATLAS_SLOTS PACK_ATLAS_SLOTS
#define MAX_LAYERS 170
#define MAX_TEXTURE_SIZE 2048
/* Levels 0 to STREAMED_LEVELS - 1 are streamed, the others resident. */
#define STREAMED_LEVELS 2

typedef struct VfxFrame {
	float k, density_max, glow_scale;
	/* the share of the smoke box's cross-section that is opaque (FrameInfo's opaque) */
	float opaque;
	/* The smoke's light per unit of albedo, at no optical depth, averaged over the directions, under the light the
	 * asset was fitted under: the sum of the lighting table's weights times its tints, over 4 pi. */
	float fitted_light[3];
	/* the box of the voxels with smoke, one voxel of margin, in texture coordinates (u, v, w) */
	float box_min[3], box_max[3];
	int   empty;
} VfxFrame;

#define GRADE_POINTS 32
#define SAT_BANDS 12
#define SAT_POINTS 64

struct AeronVolumeEffectAsset {
	int       frames, levels, grid, glow_size;
	float     voxel, origin[3], frame_seconds;
	float     density_top; /* the albedo table's density axis: the asset's densest voxel */
	int       level_n[MAX_LEVELS], level_nb[MAX_LEVELS];
	VfxFrame* frame;
	/* The pack, compressed, as read: the streamed levels are unpacked from it. level_chunk[f * levels + L] is frame
	 * f's level L; largest_streamed the largest streamed chunk, unpacked. */
	uint8_t*          pack;
	size_t            pack_size;
	const PackChunk** level_chunk;
	uint32_t          largest_streamed;
	/* The resident levels (STREAMED_LEVELS and coarser), their bricks packed one after the other: the density and
	 * temperature (BC5), the flames (BC4), and per frame a region of the index and flame index, the levels side by
	 * side along u (level L from res_offset[L]), res_w x res_h x res_h texels. The glow, the tables and the lighting
	 * table of every frame. Sizes in texels (u, v, w). */
	AeronTexture *coarse, *flames, *index, *flame_index, *glow, *tables, *lut;
	int           coarse_size[3], flames_size[3], index_size[3], glow_size3[3];
	int           res_offset[MAX_LEVELS], res_w, res_h, regions_per_row, glow_per_row;
	int           tables_h, lut_h;
	/* the light curve: per frame, linear RGB over its peak, and the peak (NAME.yaml's light, light_peak_fit_units);
	 * NULL without one */
	float (*light)[3];
	float light_peak;
	/* the colour treatment */
	int   has_treatment, grade_count, band_count, band_points;
	float grade_x[GRADE_POINTS], grade_y[GRADE_POINTS], sat_lum[SAT_BANDS], sat_x[SAT_POINTS], sat_k[SAT_POINTS];
	float weights[3], exposure;
};

/* Where a frame's level is on the GPU, for the march and the light passes: the level's density atlas (BC4 at level
 * 0, else BC5), the BC5 atlas the temperature is read from (the level's own, or level 1's at level 0), the flames,
 * the index and flame index, their sizes in texels, the level's first texel in the indexes along u and w, and at
 * level 0, level 1's first texel along u minus level 0's. */
typedef struct VfxPlace {
	AeronTexture *density, *coarse, *flames, *index, *flame_index;
	int           density_size[3], coarse_size[3], flames_size[3], index_size[3];
	int           u, w, temp_u;
} VfxPlace;

/* A level chunk's head (volume_effect.c), checked against the chunk's size and the asset; NULL if they don't
 * match. */
const PackLevelHead* VfxLevelHead(const AeronVolumeEffectAsset* asset, const PackChunk* chunk, const uint8_t* data, int level);

/* ---- volume_stream.c ---- */

/* An asset is loaded (its streamed levels can be asked for) or released (its streamed levels are dropped, after the
 * worker is done with them). */
void VfxStream_Register(const AeronVolumeEffectAsset* asset);
void VfxStream_Forget(const AeronVolumeEffectAsset* asset);

/* Asks for frame `frame`'s streamed level `level` of `asset`, needed in `seconds_until_due` (0: now). Called each
 * display frame for what the explosions show and will show next; what isn't asked for again can be evicted. Returns
 * 1 if it's on the GPU now. */
int VfxStream_Want(const AeronVolumeEffectAsset* asset, int frame, int level, float seconds_until_due);

/* After the display frame's wants, before anything reads the pool: hands new work to the worker, collects what it
 * finished, and records the copies that are due on `cmd` (outside any pass), spread over the display frames before
 * they're needed. In synchronous mode, everything wanted now is unpacked and copied before it returns. */
int VfxStream_Update(AeronCommandBuffer* cmd);

/* The pool's rows of slots per atlas (BC4: level 0's density and the flames; BC5: level 1's density and
 * temperature), making the pool if it isn't; 0s when it can't be made. */
void VfxStream_Capacity(int rows[2]);

/* Whether frame `frame`'s streamed level `level` is on the GPU, and where. */
int VfxStream_Resident(const AeronVolumeEffectAsset* asset, int frame, int level);
int VfxStream_Place(const AeronVolumeEffectAsset* asset, int frame, int level, VfxPlace* place);

/* An explosion shown on an earlier frame than its time, as the next one wasn't on the GPU yet. */
void VfxStream_CountLate(void);

#endif
