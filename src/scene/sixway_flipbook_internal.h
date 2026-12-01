#ifndef AERON_SCENE_SIXWAY_FLIPBOOK_INTERNAL_H
#define AERON_SCENE_SIXWAY_FLIPBOOK_INTERNAL_H

/* A six-way flipbook (aeron/scene/sixway_flipbook.h) as sixway_flipbook.c reads it, for a pool of flipbooks
 * (flipbook_pool.c), which holds its pages for the six-way sprites and the particles. */

#include "internal.h"

#include "aeron/scene/ktx2_reader.h"
#include "colour_treatment.h"

struct AeronFlipbookPool;

/* a six-way flipbook's maps (aeron/scene/sixway_flipbook.h); the sprites' shaders read them in this order */
enum { MAP_LIGHT, MAP_SHARES, MAP_FIRE, MAP_SHAPE, MAP_FLOW, MAP_COUNT };

typedef struct SixFrame {
	float time, smoke_m;
	/* the crop: its page (-1 without smoke), its rectangle there (x, y, width, height), where it starts in the
	 * picture; its flow to the next frame, the same at a quarter of the size (page -1: none) */
	int page, rect[4], at[2];
	int flow_page, flow_rect[4], flow_at[2];
	/* the fire's own crop, where it shows (page -1: none) */
	int fire_page, fire_rect[4], fire_at[2];
	/* the cells its step to the next frame draws: its first rectangle in the asset's cells and how many */
	uint32_t cell_first, cell_count;
	/* the box around those cells, in cells: x0, y0, x1, y1, the ends excluded */
	int   cell_box[4];
	float light[3];
} SixFrame;

struct AeronSixwayFlipbook {
	int frames, pixels, page_size, pages, levels, flow_size, flow_pages, fire_pages;
	/* the cells' rectangles (NAME_cells.bin), for the vertex shader, and a cell's width in pixels */
	AeronBuffer* cells;
	int          cell_size;
	float        picture_m, box_m, duration, flow_range;
	SixFrame*    frame;
	/* the pool that holds its pages, which owns it, and its index there */
	const struct AeronFlipbookPool* pool;
	int                             pool_index;
	int                        has_light;
	float                      light_peak, fire_peak;
	AeronColourTreatment       treatment;
	AeronColourTreatmentTables treatment_tables;
};

/* A moment of a flipbook: frame A blended toward frame B, `s` of the way. B is A's next frame, reached along
 * A's flow, except in the step that wraps a loop: there `flow` is 0 and the frames are cross-faded. */
typedef struct SixMoment {
	int   a, b, flow;
	float s;
} SixMoment;

/* What a sprite shows at `time` with `loop` (AeronSixwayFlipbookLoop): moment *now, and for a loop's blend
 * moment *earlier, one loop length before. Returns how much of *earlier shows over *now (0: none). */
float AeronSixwayInternal_Picture(const AeronSixwayFlipbook* a, float time, const AeronSixwayFlipbookLoop* loop,
								  SixMoment* now, SixMoment* earlier);

/* The stretch of a flipbook that loop `loop` plays, as the six-way sprites play it without a blend: from `from`,
 * moved to its nearest stored frame `from_frame`, to `to`. From the last stored frame before `to`,
 * `last_frame`, the picture cross-fades to `from_frame`. Returns 0 when it doesn't loop. The flipbook lasts
 * `duration` and has `frames` stored frames, whose times are `stride` bytes apart from `times`. */
int AeronSixwayInternal_Loop(const float* times, size_t stride, int frames, float duration,
							 const AeronSixwayFlipbookLoop* loop, float* from, float* to, int* last_frame,
							 int* from_frame);

/* Reads flipbook `yaml_path` without its texture arrays: its description, frames, light, colour treatment and
 * cells (uploaded with `cmd`). `map_paths` gets the path of each map's KTX2 file (MAP_*). NULL on failure, with the
 * reason logged. */
AeronSixwayFlipbook* AeronSixwayInternal_Read(AeronVfs* vfs, AeronVfsRoot root, const char* yaml_path,
												 AeronCommandBuffer* cmd, char map_paths[MAP_COUNT][512]);
/* Opens map `map`'s KTX2 file `path` of flipbook `a` and checks it against the flipbook's description: its format
 * for that map, and its pages' size, count and levels. NULL on failure, with the reason logged; else the caller
 * closes it (ktx2_close) and frees *bytes. */
Ktx2* AeronSixwayInternal_OpenMap(AeronVfs* vfs, AeronVfsRoot root, const char* path, int map,
								  const AeronSixwayFlipbook* a, uint8_t** bytes);
/* Frees flipbook `a`. */
void AeronSixwayInternal_Free(AeronSixwayFlipbook* a);

#endif /* AERON_SCENE_SIXWAY_FLIPBOOK_INTERNAL_H */
