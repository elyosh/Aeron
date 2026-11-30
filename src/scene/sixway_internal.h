#ifndef AERON_SCENE_SIXWAY_INTERNAL_H
#define AERON_SCENE_SIXWAY_INTERNAL_H

/* A six-way flipbook (aeron/scene/sixway_effect.h) as sixway_effect.c loads it. The particles (particles.c)
 * draw from the same flipbooks. */

#include "internal.h"

#include "colour_treatment.h"

enum { MAP_RESPONSES_A, MAP_RESPONSES_B, MAP_FIRE, MAP_COLOUR, MAP_DEPTH, MAP_FLOW, MAP_COUNT };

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

/* A frame as the particles' vertex shader reads it from AeronSixwayEffectAsset.frame_table (ParticleFrame in
 * scene_particles.hlsli): its crop, its fire's crop and its flow's crop, each as the six-way sprites' shaders
 * take them (sixway_effect.c crop_gpu, fire_gpu, flow_gpu), and its time. */
typedef struct SixFrameGPU {
	float crop[4], box[4], fire[4], fire_box[4], flow[4], flow_box[4], time[4];
} SixFrameGPU;

struct AeronSixwayEffectAsset {
	int frames, pixels, page_size, pages, levels, flow_size, flow_pages, fire_pages;
	/* the cells' rectangles (NAME_cells.bin), for the vertex shader, and a cell's width in pixels */
	AeronBuffer* cells;
	int          cell_size;
	/* the frames for the particles (SixFrameGPU) */
	AeronBuffer*               frame_table;
	float                      picture_m, box_m, duration, flow_range;
	SixFrame*                  frame;
	AeronTexture*              maps[MAP_COUNT];
	int                        has_light;
	float                      light_peak, fire_peak;
	AeronColourTreatment       treatment;
	AeronColourTreatmentTables treatment_tables;
};

/* The stretch of `asset` that loop `loop` plays, as the six-way sprites play it without a blend: from `from`,
 * moved to its nearest stored frame `from_frame`, to `to`. From the last stored frame before `to`,
 * `last_frame`, the picture cross-fades to `from_frame`. Returns 0 when it doesn't loop. */
int AeronSixwayInternal_Loop(const AeronSixwayEffectAsset* asset, const AeronSixwayEffectLoop* loop, float* from,
							 float* to, int* last_frame, int* from_frame);

#endif /* AERON_SCENE_SIXWAY_INTERNAL_H */
