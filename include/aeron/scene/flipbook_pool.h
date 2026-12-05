#ifndef AERON_SCENE_FLIPBOOK_POOL_H
#define AERON_SCENE_FLIPBOOK_POOL_H

/*
 * A pool of flipbooks: where their pages live on the GPU. A flipbook is of
 * one of two kinds:
 *   - a six-way flipbook (aeron/scene/sixway_flipbook.h), lit by the scene;
 *   - a flat flipbook: pictures of premultiplied colour and alpha, unlit.
 * A flat flipbook comes from a flat flipbook file, or from memory, as an
 * image group does:
 *   - A flat flipbook file (NAME.yaml with `kind: flat`, written by
 *     effect_bake flipbook) has frame times and a duration, as a
 *     six-way flipbook has. Its pictures all have one size, and each frame is
 *     a crop of its picture. It gives the largest side of the box of its
 *     visible pixels (`box_px`). It can have a flow from each frame to the
 *     next, so that the frames are blended along it at any speed, and a
 *     `brightness` that its colour is multiplied by.
 *   - A flat flipbook in memory (AeronFlatFlipbook) has pictures of any size,
 *     each a rectangle on one of its pages, without times or flows: each
 *     picture shows whole until the next.
 * Loading a pool reads each flipbook file's description, then uploads the
 * six-way flipbooks' pages straight from their files into texture arrays
 * that all its six-way flipbooks share, one per map. The pages of the flat
 * flipbooks go into one more array, BC7 in sRGB, packed into its layers, and
 * their flows into another. Sprites (aeron/scene/sprites.h) and particles
 * (aeron/scene/particles.h) draw from these arrays, so no page is stored
 * twice, and particles of any of its flipbooks, of either kind, can be drawn
 * in one draw.
 *
 * The pool owns its flipbooks. A six-way sprite names a six-way flipbook
 * (AeronSceneSixwaySpriteDesc.asset); a flat sprite, a particle look and a
 * ribbon name a flipbook by its index.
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

/* Where a flipbook of a pool is read from: a flipbook file in a VFS, a six-way or a flat flipbook as its
 * `kind` says; or, when `flat` isn't NULL, a flat flipbook in memory. */
typedef struct AeronFlipbookPoolSource {
	AeronVfs*                vfs;
	AeronVfsRoot             root;
	const char*              yaml_path;
	const AeronFlatFlipbook* flat;
} AeronFlipbookPoolSource;

/* Loads the `count` flipbooks `sources` into a new pool, as its flipbooks 0 to count - 1. Their pages go
 * straight into the pool's texture arrays, with no other copy, and sprites and particles both draw from
 * there. The pool owns the flipbooks (AeronFlipbookPool_Flipbook gives the six-way ones). An empty source,
 * with neither a file nor a flat flipbook, gets no flipbook, and nothing is logged. A flipbook that can't be
 * loaded gets none either, and the reason is logged. That includes a six-way flipbook whose mip levels or map
 * formats differ from the first one's, or whose flow pages aren't a quarter of its page size as effect_bake
 * sixway writes them, and a flat flipbook with a page that isn't BC7 sRGB or flows that aren't BC5. A flat
 * page keeps only its first AERON_FLAT_PAGE_LEVELS levels. Returns NULL when none can be loaded or the arrays
 * can't be made. Needs the render device. */
AeronFlipbookPool* AeronFlipbookPool_Load(const AeronFlipbookPoolSource* sources, int count);
/* Loads the pool's flat flipbooks again, from `sources`: the same `count` as the pool's. It reads the
 * flipbooks in memory from `sources` again, and the pool's flat flipbook files from their files again; the
 * six-way flipbooks don't change. The flat arrays are made again. The rings of the pool
 * take their looks' new pictures at their next upload. Returns 0, after logging why, when the flat arrays
 * can't be made: the pool then has no flat flipbooks. Needs the render device. */
int AeronFlipbookPool_LoadFlat(AeronFlipbookPool* pool, const AeronFlipbookPoolSource* sources, int count);
/* Six-way flipbook `flipbook` of the pool, or NULL when it was left out or is flat. */
const AeronSixwayFlipbook* AeronFlipbookPool_Flipbook(const AeronFlipbookPool* pool, int flipbook);
/* Whether flipbook `flipbook` of the pool is a flat flipbook that was loaded: a flat flipbook file, or one
 * in memory. */
int AeronFlipbookPool_IsFlat(const AeronFlipbookPool* pool, int flipbook);
/* How many pictures flat flipbook `flipbook` has, or stored frames a six-way one has; 0 when there's no such
 * flipbook. */
int AeronFlipbookPool_FrameCount(const AeronFlipbookPool* pool, int flipbook);
/* Its particle rings (aeron/scene/particles.h) must be destroyed first, and its flipbooks no longer drawn.
 * Releases its flipbooks. */
void AeronFlipbookPool_Destroy(AeronFlipbookPool* pool);
/* How long flipbook `flipbook` of the pool lasts at speed 1, in seconds: a six-way flipbook or a flat
 * flipbook file. 0 for a flipbook without times, such as an image group, or when there's no such
 * flipbook. */
float AeronFlipbookPool_Duration(const AeronFlipbookPool* pool, int flipbook);
/* The size of picture `picture` (from 0) of flat flipbook `flipbook`, in pixels. All the pictures of a flat
 * flipbook file have the same size. Returns 0 when there's no such picture. */
int AeronFlipbookPool_PictureSize(const AeronFlipbookPool* pool, int flipbook, int picture, int* width,
								  int* height);
/* Returns the largest side of the box of the visible pixels of flat flipbook file `flipbook`, in the picture
 * where that box is largest, in pixels: its `box_px`. Returns 0 for a flipbook in memory, a six-way one, or
 * when there's no such flipbook. */
int AeronFlipbookPool_BoxSize(const AeronFlipbookPool* pool, int flipbook);
/* What flat flipbook `flipbook`'s colour is multiplied by when it's drawn: a flat flipbook file's
 * `brightness`, 1 for the others. */
float AeronFlipbookPool_Brightness(const AeronFlipbookPool* pool, int flipbook);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_FLIPBOOK_POOL_H */
