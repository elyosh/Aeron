#ifndef AERON_ASSET_FLIGHT_EMISSIVE_LIGHT_H
#define AERON_ASSET_FLIGHT_EMISSIVE_LIGHT_H

/*
 * Light that a model's lit surfaces (panels, blinking lights and screens)
 * cast on the rest of the model, such as a cockpit's panels lighting the
 * cockpit. The cooker bakes it into `emissiveLightData` on the model root.
 *
 * The light sources are called emitters:
 * - a static emitter: the fixed emission of all the materials that have the
 *   same tag groups and the same optional part;
 * - a lamp group: the texels of an animated material that light up in the
 *   same flipbook frames. Its material's frame table gives its light in
 *   each frame;
 * - a screen: a screen material. Its light comes from what it shows.
 *
 * The lightmap is split into tiles of 8 x 8 texels. For each tile, the
 * block lists the emitters whose light reaches it, with the light that each
 * emitter gives each texel at full strength. Each frame, the renderer weights
 * these values by each emitter's colour and adds them up. The light is
 * stored block-compressed, so that the GPU decodes it: BC4 for the emitters
 * with one channel, BC6H for the RGB ones.
 *
 * A static lightmap (the STATIC flag) is light that never changes, such as
 * a hangar's: one static RGB emitter, one entry per tile at scale 1, and no
 * sky visibility array. The renderer places its BC6H tiles into one texture
 * and reads that, with no work per frame. The WITH_PROBES flag says that it
 * was baked with the model's probes, so it holds the same light as their
 * grid. With the STATIC_SKY flag, the block has a second static emitter,
 * and each tile has a second entry at scale 1 for it. That entry holds each
 * texel's sky visibility: how much of the sky the texel sees, 0 to 1. The
 * renderer keeps that much of the scene's own light on the surface. Newer
 * bakes store it in BC4 (an emitter with one channel), and the renderer
 * puts it in a texture of its own. Older bakes store it as grey in BC6H (an
 * emitter with three channels), and the renderer puts it below the light in
 * the same texture.
 *
 * With the LEVELS flag, a static lightmap also has levels of detail: simpler
 * sets of triangles that read the same lightmap. The model's own levels
 * (`lodData`) can't read it, because their triangles join charts of the
 * lightmap. A level is stored as a list of level 0's corners, three per
 * triangle. A corner of the level takes the vertex and the lightmap UV of
 * the level-0 corner listed for it. A model with such a block draws these
 * levels in place of the `lodData` levels that add no vertices.
 *
 * The block is one little-endian blob, with 4-byte alignment. zstd packs
 * everything after the header as one frame. The layout below is the block
 * once unpacked:
 *
 *   header (80 bytes):
 *     char magic[4] = "AEML", u32 version = 4,
 *     u32 width, u32 height        lightmap texels, multiples of 8, 8 to 2048
 *     f32 texel_size               the base texel size, in metres
 *     u32 tile_count, u32 emitter_count, u32 point_count, u32 entry_count,
 *     u32 bc4_tile_count, u32 anim_material_count, u32 table_row_count,
 *     u32 frame_count              the model's flipbook frame count
 *     u32 frame_keys_hash          Aeron_FlightEmissiveLightFrameKeysHash
 *     u32 corner_count             the model's index count (level 0)
 *     u32 part_count, u32 flags, u32 decode_width, u32 bc6h_tile_count,
 *     u32 level_count              0 without the LEVELS flag, else 1 to 3
 *   u32 parts[part_count]
 *   emitter[emitter_count]:
 *     u8 kind, u8 channels, u8 part, u8 reserved, u32 material,
 *     u32 tag_groups, u32 point_first, u32 point_count, f32 point_power,
 *     u32 group, u32 anim_material
 *   point[point_count]: f32 u, f32 v, f32 power, u32 reserved
 *   anim_material[anim_material_count]:
 *     u32 material, u32 row_first, u32 row_count, u32 group_count
 *   for each animated material, row_count rows:
 *     u32 flags, f32 rgb[group_count][3]
 *   u32 frame_rows[frame_count]
 *   u32 corner_uvs[corner_count]
 *   tile[tile_count]: u16 x, u16 y, u32 entry_first, u16 entry_count,
 *     u16 rgb_count, u32 bc6h_first
 *   entry[entry_count]: u16 emitter, u16 scale (fp16)
 *   u8 bc4_tiles[bc4_tile_count][32]
 *   u8 bc6h_tiles[bc6h_tile_count][64]
 *   u8 sky_visibility[tile_count][64]   only with the SKY_VISIBILITY flag
 *   level[level_count]: f32 error, u32 corner_count, u32 ranges[6]
 *   u32 level_corners[the sum of the levels' corner_count]
 *
 * The loader checks every count, index and range against the blob and the
 * model (Aeron_FlightEmissiveLightRead), so a renderer can use the arrays
 * without checking them again.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aeron/scene/gltf_mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AERON_FLIGHT_EMISSIVE_LIGHT_MAGIC "AEML"
#define AERON_FLIGHT_EMISSIVE_LIGHT_VERSION 4u
#define AERON_FLIGHT_EMISSIVE_LIGHT_HEADER_SIZE 80u
/* The largest lightmap width and height, in texels. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE 2048u
/* Tiles are 8 x 8 texels. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_TILE 8u
#define AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS 64u
/* The bytes of one tile's light: four 4 x 4 blocks. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES 32u
#define AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES 64u
#define AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS 256u
/* The most parts that a profile can hide, per model. The renderer passes
 * the parts that are shown as a 32-bit mask. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS 32u
/* The most lamp groups per animated material. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS 16u
/* "None" in the u32 fields: no row, no lamp group, no material. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_NONE 0xFFFFFFFFu
/* The `part` of an emitter that isn't on an optional part. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_NO_PART 0xFFu
/* The corner UV of a triangle without texels. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV 0xFFFFFFFFu
/* The largest u or v of a corner UV: 0xFFFF is kept for "no UV". */
#define AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV 0xFFFEu

/* Header flags. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_SKY_VISIBILITY 0x1u
/* The block is a static lightmap. It has one static emitter with three
 * channels, one entry per tile at scale 1 and no sky visibility array. It
 * has no BC4 tiles, except for the sky visibility (STATIC_SKY). */
#define AERON_FLIGHT_EMISSIVE_LIGHT_STATIC 0x2u
/* Only with STATIC: the lightmap was baked with the model's probes (the
 * interior light bake), and holds the light that their grid holds, at the
 * probes' intensity. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_WITH_PROBES 0x4u
/* Only with STATIC: the block has a second static emitter, and each tile
 * has a second entry at scale 1, which holds the texels' sky visibility.
 * The emitter has either one channel, with one BC4 tile per tile, whose
 * values are the sky visibility itself (not squared), or three channels,
 * with grey BC6H tiles and no BC4 tiles (older bakes). */
#define AERON_FLIGHT_EMISSIVE_LIGHT_STATIC_SKY 0x8u
/* Only with STATIC: the block has levels of detail that read the lightmap
 * (level_count is 1 or more). */
#define AERON_FLIGHT_EMISSIVE_LIGHT_LEVELS 0x10u
/* Table row flags. */
#define AERON_FLIGHT_EMISSIVE_LIGHT_ROW_COLOUR_FRAME 0x1u

typedef enum AeronFlightEmissiveKind {
	AERON_FLIGHT_EMISSIVE_STATIC = 0,
	AERON_FLIGHT_EMISSIVE_LAMP_GROUP = 1,
	AERON_FLIGHT_EMISSIVE_SCREEN = 2,
} AeronFlightEmissiveKind;

/* A light source. Its pattern P is its light at full strength over its
 * surface: RGB radiance for a static emitter, a luminance for the others.
 * - `channels` is 3 when the baked values are RGB (static emitters), or 1.
 * - `part` is the emitter's slot in `parts`, or
 *   AERON_FLIGHT_EMISSIVE_LIGHT_NO_PART when it is on no optional part.
 * - `material` is the column-0 material of a lamp group or a screen.
 *   A static emitter merges several materials and has
 *   AERON_FLIGHT_EMISSIVE_LIGHT_NONE.
 * - `tag_groups` is the mask of the model's tag groups that turn the
 *   emitter off when they are dark.
 * - A screen takes its colour at the colour points [point_first,
 *   point_first + point_count). `point_power` is the sum of their P.
 *   Other emitters have no points.
 * - A lamp group's colour is column `group` of the frame table of animated
 *   material `anim_material`. Other emitters have
 *   AERON_FLIGHT_EMISSIVE_LIGHT_NONE in both. */
typedef struct AeronFlightEmissiveEmitter {
	uint8_t kind; /* AeronFlightEmissiveKind */
	uint8_t channels;
	uint8_t part;
	uint8_t reserved;
	uint32_t material;
	uint32_t tag_groups;
	uint32_t point_first;
	uint32_t point_count;
	float point_power;
	uint32_t group;
	uint32_t anim_material;
} AeronFlightEmissiveEmitter;

/* A point where a screen emitter samples what the screen shows: its UV in
 * the material's TEXCOORD_0 space, and its P. */
typedef struct AeronFlightEmissivePoint {
	float u;
	float v;
	float power;
	uint32_t reserved;
} AeronFlightEmissivePoint;

/* The frame table of a material with lamp groups: rows [row_first,
 * row_first + row_count) of the table. Each row is one image of the
 * material: its static emission or a flipbook frame. It holds a u32 of
 * AERON_FLIGHT_EMISSIVE_LIGHT_ROW_* flags, then for each of the
 * group_count groups, the group's RGB light in that image divided by the
 * group's P (f32). The first row is the static emission. The renderer
 * multiplies rows with ROW_COLOUR_FRAME by the colour frames' emission
 * strength. The animated materials are sorted by material, and their rows
 * are stored one material after the other. */
typedef struct AeronFlightEmissiveAnimMaterial {
	uint32_t material;
	uint32_t row_first;
	uint32_t row_count;
	uint32_t group_count; /* 1 to AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS */
} AeronFlightEmissiveAnimMaterial;

/* A tile of 8 x 8 texels at (x, y) in tiles. Its entries are
 * [entry_first, entry_first + entry_count), one per emitter whose light
 * reaches it: first the rgb_count emitters with three channels, then those
 * with one, each sorted by emitter. The entries are stored one tile after
 * the other.
 *
 * Each entry's light is a tile of the BC6H tiles for an emitter with three
 * channels, or of the BC4 tiles for one with one channel. The entries of
 * each kind use these tiles in order: the first one tile 0, the next one
 * tile 1, and so on. So a tile's RGB entries use the BC6H tiles from
 * bc6h_first on, and its other entries the BC4 tiles from entry_first -
 * bc6h_first on (Aeron_FlightEmissiveLightSlot).
 *
 * The struct matches the block's layout on little-endian machines, so the
 * renderer can upload the tiles as they are. */
typedef struct AeronFlightEmissiveTile {
	uint16_t x;
	uint16_t y;
	uint32_t entry_first;
	uint16_t entry_count;
	uint16_t rgb_count;
	uint32_t bc6h_first;
} AeronFlightEmissiveTile;

/* One emitter's light on one tile. Its light is four 4 x 4 blocks: top
 * left, top right, bottom left, bottom right. `scale` is an fp16 above 0.
 * The light of a texel is:
 * - BC4: scale * d^2, with d the texel's value, from 0 to 1. The square root
 *   keeps more precision in the dark. In a static lightmap (the sky
 *   visibility), the light is d itself, at scale 1: the GPU filters these
 *   values directly, and filtering square roots, then squaring the result,
 *   would darken edges;
 * - BC6H: scale * rgb.
 *
 * The struct matches the block's layout on little-endian machines, so the
 * renderer can upload the entries as they are. */
typedef struct AeronFlightEmissiveEntry {
	uint16_t emitter;
	uint16_t scale;
} AeronFlightEmissiveEntry;

/* The light of entry `k` of `tile` (k < entry_count): a tile of the BC6H
 * tiles when k < rgb_count, else of the BC4 tiles. */
static inline uint32_t Aeron_FlightEmissiveLightSlot(const AeronFlightEmissiveTile* tile, uint32_t k) {
	return k < tile->rgb_count ? tile->bc6h_first + k
							   : tile->entry_first - tile->bc6h_first + (k - tile->rgb_count);
}

/* This is a level of detail that reads the lightmap. `error` and `ranges`
 * are the same as in AeronGltfLod. Its corners are the corner_count entries
 * of level_corners that start at corner_first. Each entry is a corner of
 * level 0, and the level's corner takes that corner's vertex and lightmap
 * UV. The corners of a class come from level 0's triangles of the same
 * class. */
typedef struct AeronFlightEmissiveLightLevel {
	float error;
	uint32_t corner_first;
	uint32_t corner_count;
	uint32_t ranges[6];
} AeronFlightEmissiveLightLevel;

/* A baked emissive light: every part of the block, in the block's order.
 * The writer takes it as it is, and the loader fills it. */
typedef struct AeronFlightEmissiveLight {
	uint32_t width;
	uint32_t height;
	float texel_size;
	uint32_t flags; /* AERON_FLIGHT_EMISSIVE_LIGHT_SKY_VISIBILITY, _STATIC, _WITH_PROBES, _STATIC_SKY and _LEVELS */
	/* The bake read each texture at its largest mip level that is at most
	 * this many texels wide (1024). The loader doesn't use it. */
	uint32_t decode_width;
	/* The count and the Aeron_FlightEmissiveLightFrameKeysHash of the
	 * model's flipbook frames at bake time. The loader drops a block that
	 * doesn't match the model. */
	uint32_t frame_count;
	uint32_t frame_keys_hash;
	/* The optional parts: parts that a profile can hide, by component row. */
	uint32_t part_count;
	uint32_t parts[AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS];
	uint32_t emitter_count;
	AeronFlightEmissiveEmitter* emitters;
	uint32_t point_count;
	AeronFlightEmissivePoint* points;
	uint32_t anim_material_count;
	AeronFlightEmissiveAnimMaterial* anim_materials;
	/* The rows of all frame tables: table_row_count rows in
	 * table_word_count u32 words. */
	uint32_t table_row_count;
	uint32_t table_word_count;
	uint32_t* table;
	/* For each of the model's flipbook frames, in order: its row in its
	 * material's frame table, or AERON_FLIGHT_EMISSIVE_LIGHT_NONE for a
	 * frame that gives no light. frame_count of them. */
	uint32_t* frame_rows;
	/* For each index of the model's render mesh (level 0), in order: the
	 * lightmap UV of that triangle corner, u in the low 16 bits and v in the
	 * high 16 bits, as unorm16 fractions of the lightmap's size, at most
	 * AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV. A triangle without texels has
	 * AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV at its three corners. */
	uint32_t corner_count;
	uint32_t* corner_uvs;
	uint32_t tile_count;
	AeronFlightEmissiveTile* tiles;
	uint32_t entry_count;
	AeronFlightEmissiveEntry* entries;
	/* The light of the entries: bc4_tile_count tiles of
	 * AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES, and bc6h_tile_count of
	 * AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES. */
	uint32_t bc4_tile_count;
	uint8_t* bc4_tiles;
	uint32_t bc6h_tile_count;
	uint8_t* bc6h_tiles;
	/* With the SKY_VISIBILITY flag: for each tile, its 64 texels in row
	 * order, how much of the sky each one sees (unorm8). NULL otherwise. */
	uint8_t* sky_visibility;
	/* With the LEVELS flag, these are the levels of detail that read the
	 * lightmap, from the most detailed to the coarsest, and their corners. */
	uint32_t level_count;
	AeronFlightEmissiveLightLevel levels[AERON_GLTF_MAX_LODS];
	uint32_t level_corner_count;
	uint32_t* level_corners;
} AeronFlightEmissiveLight;

/* The bytes of the entries' light. */
static inline uint64_t Aeron_FlightEmissiveLightDataBytes(const AeronFlightEmissiveLight* light) {
	return (uint64_t)light->bc4_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES +
		   (uint64_t)light->bc6h_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES;
}

/* FNV-1a (32 bits) over the model's flipbook frames, in the order of its
 * flipbook_frames: for each frame, its flipbook's library name, a zero
 * byte, its image name and a zero byte. */
uint32_t Aeron_FlightEmissiveLightFrameKeysHash(const AeronGltfModel* render);

typedef enum AeronFlightEmissiveLightResult {
	AERON_FLIGHT_EMISSIVE_LIGHT_OK,
	/* The block was baked for other flipbook frames. */
	AERON_FLIGHT_EMISSIVE_LIGHT_STALE,
	/* The block doesn't follow the format, or doesn't fit the model. */
	AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
	AERON_FLIGHT_EMISSIVE_LIGHT_OUT_OF_MEMORY,
} AeronFlightEmissiveLightResult;

/* Reads a block into `out` and checks it, on its own and against the
 * model's render arrays and component count. The caller checks the mesh
 * hash. On anything but AERON_FLIGHT_EMISSIVE_LIGHT_OK, `out` is left empty
 * and `detail` says why. Free `out` with Aeron_FlightEmissiveLightFree. */
AeronFlightEmissiveLightResult Aeron_FlightEmissiveLightRead(const void* bytes, size_t size,
															 const AeronGltfModel* render,
															 uint32_t component_count,
															 AeronFlightEmissiveLight* out, char* detail,
															 size_t detail_size);

/* Frees the arrays of a light that Aeron_FlightEmissiveLightRead filled, and
 * empties it. */
void Aeron_FlightEmissiveLightFree(AeronFlightEmissiveLight* light);

#ifdef __cplusplus
}
#endif

#endif
