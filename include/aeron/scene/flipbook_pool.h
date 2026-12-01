#ifndef AERON_SCENE_FLIPBOOK_POOL_H
#define AERON_SCENE_FLIPBOOK_POOL_H

/*
 * A pool of flipbooks: where their pages live on the GPU. A flipbook is of
 * one of two kinds:
 *   - a six-way flipbook (aeron/scene/sixway_flipbook.h), lit by the scene;
 *   - a flat flipbook: pictures of premultiplied colour and alpha, unlit,
 *     each a rectangle on one of its pages.
 * Loading a pool reads each six-way flipbook's description, then uploads its
 * pages straight from their files into texture arrays that all its six-way
 * flipbooks share, one per map. The pages of the flat flipbooks go into one
 * more array, BC7 in sRGB, packed into its layers. Six-way sprites of its
 * flipbooks and particles (aeron/scene/particles.h) draw from these arrays,
 * so no page is stored twice, and particles of any of its flipbooks, of
 * either kind, can be drawn in one draw.
 *
 * The pool owns its six-way flipbooks. A six-way sprite names one of them
 * (AeronSceneSixwaySpriteDesc.asset), and a particle look names a flipbook of
 * either kind by its index (AeronParticleLook.flipbook).
 */

#include "aeron/scene/sixway_flipbook.h"
#include "aeron/vfs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AeronFlipbookPool AeronFlipbookPool;

/* The most mip levels of a flat flipbook's page that the pool keeps. */
#define AERON_FLAT_PAGE_LEVELS 4

/* A page of a flat flipbook, BC7 in sRGB with premultiplied alpha: a KTX2 file, or its levels in memory. */
typedef struct AeronFlatPage {
	/* the file, in `vfs` at `root`; NULL for a page in memory */
	AeronVfs*    vfs;
	AeronVfsRoot root;
	const char*  ktx2_path;
	/* in memory: the page's size, and its first `levels` levels' blocks, level 0 at that size */
	int            width, height, levels;
	const uint8_t* level_data[AERON_FLAT_PAGE_LEVELS];
	uint32_t       level_size[AERON_FLAT_PAGE_LEVELS];
} AeronFlatPage;

/* A picture of a flat flipbook: its page, and its rectangle there in texels. */
typedef struct AeronFlatFrame {
	int page;
	int x, y, width, height;
} AeronFlatFrame;

/* A flat flipbook: its pages and its pictures, in the order they play. */
typedef struct AeronFlatFlipbook {
	const char*           name; /* for messages */
	const AeronFlatPage*  pages;
	int                   page_count;
	const AeronFlatFrame* frames;
	int                   frame_count;
} AeronFlatFlipbook;

/* Where a flipbook of a pool is read from: a six-way flipbook's YAML file, in a VFS at its root; or, when `flat`
 * isn't NULL, a flat flipbook. */
typedef struct AeronFlipbookPoolSource {
	AeronVfs*                vfs;
	AeronVfsRoot             root;
	const char*              yaml_path;
	const AeronFlatFlipbook* flat;
} AeronFlipbookPoolSource;

/* Loads the `count` flipbooks `sources` into a new pool, as its flipbooks 0 to count - 1. Their pages go straight
 * into the pool's texture arrays and nowhere else; six-way sprites of these flipbooks and particles both draw from
 * there. The pool owns the six-way flipbooks (AeronFlipbookPool_Flipbook). A flipbook that can't be loaded is left
 * out, with the reason logged, and its index stays without a flipbook. So is a six-way flipbook whose mip levels or
 * map formats differ from the first one's, or whose flow pages aren't a quarter of its pages' size, as volume_bake
 * sixway writes them, and a flat flipbook with a page that isn't BC7 in sRGB. A flat page keeps its first
 * AERON_FLAT_PAGE_LEVELS levels. NULL when none can be loaded or the arrays can't be made. Needs the render device.
 */
AeronFlipbookPool* AeronFlipbookPool_Load(const AeronFlipbookPoolSource* sources, int count);
/* Loads the pool's flat flipbooks again, from `sources`: the same `count` as the pool's, of which only the flat
 * ones are read; a source without `flat` leaves its flipbook as it is. The flat array is made again. The rings of
 * the pool take their looks' new pictures at their next upload. Returns 0, after logging why, when the flat array
 * can't be made: the pool then has no flat flipbooks. Needs the render device. */
int AeronFlipbookPool_LoadFlat(AeronFlipbookPool* pool, const AeronFlipbookPoolSource* sources, int count);
/* Six-way flipbook `flipbook` of the pool, or NULL when it was left out or is flat. */
const AeronSixwayFlipbook* AeronFlipbookPool_Flipbook(const AeronFlipbookPool* pool, int flipbook);
/* Whether flipbook `flipbook` of the pool is a flat flipbook that was loaded. */
int AeronFlipbookPool_IsFlat(const AeronFlipbookPool* pool, int flipbook);
/* How many pictures flat flipbook `flipbook` has, or stored frames a six-way one has; 0 when there's no such
 * flipbook. */
int AeronFlipbookPool_FrameCount(const AeronFlipbookPool* pool, int flipbook);
/* Its particle rings (aeron/scene/particles.h) must be destroyed first, and its flipbooks no longer drawn.
 * Releases its flipbooks. */
void AeronFlipbookPool_Destroy(AeronFlipbookPool* pool);
/* How long six-way flipbook `flipbook` of the pool lasts, in seconds; 0 when there's no such flipbook. */
float AeronFlipbookPool_Duration(const AeronFlipbookPool* pool, int flipbook);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_FLIPBOOK_POOL_H */
