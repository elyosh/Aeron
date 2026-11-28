/*
 * An explosion volume's pack, NAME.volume, as OpenXWA's volume_bake writes it and AeronVolumeEffect_Load reads it: a
 * PackHeader, chunk_count PackChunk, then the chunks, each zstd-compressed on its own (little endian).
 *
 * The data is stored in the layout the GPU copies it in, so a reader copies a chunk into a staging buffer as it is
 * and uploads from there, without rearranging anything. Each part of a chunk starts at a multiple of PACK_ALIGN bytes, and
 * every row of texels is a multiple of 256 bytes, as D3D12 wants for copies (see Aeron_UploadTextureFromStagingCmd).
 *
 * Per frame, three kinds of chunk:
 *
 * The frame's tables (level PACK_LEVEL_TABLES), read once when the asset loads: FrameInfo, then at
 * pack_tables_at() the fire and albedo tables (PACK_TABLE_W x PACK_TABLE_ROWS texels, RGBA16F: rows 0-7 the fire per
 * metre, 8-15 per unit of extinction, 16-23 the albedo), then at pack_lut_at() the lighting table (PACK_LUT_TAU x
 * PACK_LUT_COS texels, RGBA16F: the fitted light of the smoke over the optical depth toward the sun, on a square
 * scale up to PACK_LUT_TAU_MAX, and the cosine of the angle between the view and the sun, from -1 to 1).
 *
 * The glow (level PACK_LEVEL_GLOW): glow_size slices along numpy x, in BC7 (8 bits per colour over
 * FrameInfo.glow_scale; the alpha is 255 and unused, it could hold a baked ambient occlusion). Each slice is
 * PACK_GLOW_TALL texels tall (y), its last rows empty, and its rows PACK_GLOW_ROW texels long (z), the end empty. So a
 * glow tile in a texture is glow_size x PACK_GLOW_TALL x glow_size texels, and only its first glow_size rows are read.
 *
 * A level (level 0 .. levels - 1, n = grid >> level voxels per axis, nb = ceil(n / brick) bricks per axis): a
 * PackLevelHead, then its parts, each at the offset the head gives:
 *   - the density blocks: the level's bricks laid out as `rows` rows of PACK_ATLAS_SLOTS slots, ready to copy into
 *     an atlas layer of PACK_ATLAS_SLOTS slots across, at any row. A slot is a brick's slot^3 texels (its voxels with
 *     a one-voxel border clamped to the level), 4 x 4 texel blocks, 3 x 3 per slice. In the copy, slice w (0 .. 11)
 *     holds rows * 3 rows of PACK_ATLAS_SLOTS * 3 blocks. BC4 density at level 0, BC5 (density's BC4 block, then
 *     the temperature's) at the others. The bricks are in Morton order: brick i is at column i % PACK_ATLAS_SLOTS,
 *     row i / PACK_ATLAS_SLOTS;
 *   - the flame blocks of the bricks with flames, in the same order and layout (flame_rows rows), BC4;
 *   - the index: per brick (numpy x, y, z), one RGBA16 texel at slice x, row y, texel z, in slices of index_rows
 *     rows of PACK_INDEX_ROW texels (index_rows is nb made even, so a slice is a multiple of 512 bytes). An occupied
 *     brick holds its slot (column, row, 0) in the low bytes of r, g and b, and in their high bytes its smoke box
 *     along texture u, v and w: bits 8-11 where the box starts and 12-15 where it ends, in voxels from the brick's
 *     first face (0 to 10). The box holds every point of the brick from which a sample can read smoke (the start
 *     not below the end when none can). Its alpha is 0x8000, plus 0x100 when the brick has flames, plus the densest
 *     8-bit density of its slot. An empty brick holds (0, 0, 0, 1 + how many voxels a ray can go past its far side
 *     before a sample could read smoke, 255 past 254). A reader adds the row of the atlas layer the level was
 *     copied to to g's low byte and puts the layer in b's, for the occupied bricks;
 *   - the flame index, laid out as the index but in RGBA8: an occupied brick holds its flame slot (column, row, 0)
 *     or (255, 255, 255) without flames, and in alpha the densest 8-bit density of its slot; an empty one 0. A
 *     reader places its rows as for the index, for the occupied bricks with flames.
 * The rows past the level's bricks, and the texels past nb in the indexes, are 0.
 * A streaming reader unpacks a chunk into ordinary memory, adds the rows' place to a level's indexes there, then
 * writes the chunk into a staging buffer in one pass. Unpacking straight into the staging buffer is much slower:
 * zstd reads back what it has written, and staging memory is slow to read (about 7 times slower on an M4 Pro).
 *
 * Stored values: density over FrameInfo.density_max, the temperature on the tables' log scale (NAME.yaml's axes),
 * flames over the flames axis's top, all 8-bit.
 */
#ifndef AERON_SCENE_VOLUME_PACK_H
#define AERON_SCENE_VOLUME_PACK_H

#include <stdint.h>

#define PACK_VERSION 5           /* 2: the glow in BC7; 3: everything in the GPU's copy layout, the tables baked;
                                    4: each frame's opaque share; 5: the index in RGBA16 with each brick's smoke
                                    box, the empty bricks' jumps in voxels */
/* What a column of smoke lets through, under which it counts as opaque (FrameInfo's opaque): the share of light
 * under which the march stops a ray behind other explosions (volume_effect.c). */
#define PACK_OPAQUE_TRANSMITTANCE 0.001
#define PACK_BLOCKS_PER_SLOT 108 /* 12 slices of 3 x 3 blocks of 4 x 4 texels */
#define PACK_FIRE 259            /* volume_fit's fire_x entries per colour */
#define PACK_ALBEDO 128
#define PACK_MIX 24

#define PACK_ALIGN 512        /* where each part of a chunk starts */
#define PACK_ATLAS_SLOTS 64   /* slots per row of an atlas layer (768 texels: a row of blocks is 1536 bytes in BC4) */
#define PACK_INDEX_ROW 64     /* texels per row of the indexes (256 bytes) */
#define PACK_GLOW_ROW 64      /* texels per row of the glow (16 BC7 blocks, 256 bytes) */
#define PACK_GLOW_TALL 56     /* rows per slice of the glow (14 rows of blocks: 3584 bytes, a multiple of 512) */
#define PACK_TABLE_W 16       /* the fire and albedo tables: temperatures */
#define PACK_TABLE_ROWS 24
#define PACK_LUT_TAU 64       /* the lighting table: optical depths */
#define PACK_LUT_COS 32       /* and angles */
#define PACK_LUT_TAU_MAX 96.0f
#define PACK_LEVEL_TABLES 254 /* PackChunk.level of a frame's tables */
#define PACK_LEVEL_GLOW 255   /* and of its glow */

typedef struct PackHeader {
	char     magic[8]; /* "XWAVOL1" */
	uint32_t version;  /* PACK_VERSION */
	uint32_t frames, levels, grid, brick, slot, glow_size, chunk_count;
	float    voxel, origin[3];
} PackHeader;

typedef struct PackChunk {
	uint64_t offset;       /* from the file's start */
	uint32_t packed, size; /* zstd-compressed and unpacked bytes */
	uint16_t frame;        /* its index in the pack (0 .. frames - 1) */
	uint8_t  level;        /* 0 .. levels - 1, PACK_LEVEL_TABLES or PACK_LEVEL_GLOW */
	uint8_t  pad;
	/* a level's rows of slots of density and of flames (PackLevelHead's), so a reader can make room in its atlases
	 * before it unpacks the chunk; 0 for the other chunks */
	uint16_t rows, flame_rows;
} PackChunk;

typedef struct PackLevelHead {
	uint32_t bricks, flame_bricks, nb;
	uint32_t rows, flame_rows, index_rows;
	/* where each part starts in the chunk, multiples of PACK_ALIGN */
	uint32_t density_at, flames_at, index_at, flame_index_at;
	uint32_t pad[6];
} PackLevelHead;

typedef struct FrameInfo {
	float   k;           /* extinction per unit of density and metre */
	float   density_max; /* the stored densities are over this (the frame's densest voxel) */
	float   glow_scale;
	/* the share of the smoke box's cross-section whose column lets through less than PACK_OPAQUE_TRANSMITTANCE,
	 * the mean over the three axes: how much of what is behind the frame it hides */
	float   opaque;
	int32_t box_lo[3], box_hi[3];   /* the voxels with smoke, numpy axes, inclusive; box_hi < box_lo when empty */
	float   fire[PACK_FIRE * 3];    /* volume_fit's fire_x: per colour, the fire per metre and per extinction tables, the glow's weights */
	float   albedo[PACK_ALBEDO];
	float   light_mix[PACK_MIX];
	float   light_tints[3], light_alphas[3];
} FrameInfo;

static inline uint32_t pack_align(uint32_t n) {
	return (n + PACK_ALIGN - 1) / PACK_ALIGN * PACK_ALIGN;
}

/* Bytes of a level's density or flame part with `rows` rows of slots, `block_bytes` per block (8 BC4, 16 BC5). */
static inline uint32_t pack_slots_bytes(uint32_t rows, uint32_t block_bytes) {
	return 12u * rows * 3u * PACK_ATLAS_SLOTS * 3u * block_bytes;
}

/* Bytes of a level's index (RGBA16). */
static inline uint32_t pack_index_bytes(uint32_t nb, uint32_t index_rows) {
	return nb * index_rows * PACK_INDEX_ROW * 8u;
}

/* Bytes of a level's flame index (RGBA8), and of the index before version 5. */
static inline uint32_t pack_flame_index_bytes(uint32_t nb, uint32_t index_rows) {
	return nb * index_rows * PACK_INDEX_ROW * 4u;
}

/* Bytes of a frame's glow, glow_size texels per axis. */
static inline uint32_t pack_glow_bytes(uint32_t glow_size) {
	return glow_size * (PACK_GLOW_TALL / 4) * (PACK_GLOW_ROW / 4) * 16u;
}

/* Where a frame's tables and lighting table start in its tables chunk, and the chunk's size. */
static inline uint32_t pack_tables_at(void) {
	return pack_align((uint32_t)sizeof(FrameInfo));
}
static inline uint32_t pack_lut_at(void) {
	return pack_align(pack_tables_at() + PACK_TABLE_W * PACK_TABLE_ROWS * 8u);
}
static inline uint32_t pack_tables_chunk_bytes(void) {
	return pack_lut_at() + PACK_LUT_TAU * PACK_LUT_COS * 8u;
}

#endif
