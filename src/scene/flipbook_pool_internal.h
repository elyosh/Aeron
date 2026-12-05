#ifndef AERON_SCENE_FLIPBOOK_POOL_INTERNAL_H
#define AERON_SCENE_FLIPBOOK_POOL_INTERNAL_H

/* A pool of flipbooks (aeron/scene/flipbook_pool.h) as flipbook_pool.c loads it, for the six-way sprites
 * (sprites.c) and the particles (particles.c), which both draw from it. */

#include "sixway_flipbook_internal.h"

#include "aeron/scene/flipbook_pool.h"

/* ParticleFrame in scene_particles_data.hlsli: a stored frame's crop, its fire's crop and its flow's crop in
 * the pool's pages, 4 floats each as the six-way sprites' shaders take them too, and its time. A flat
 * flipbook's frame has no fire. Its crop is in the flat array: its first texel and its layer, and in w its
 * page's mip levels (0 for a frame without a crop). Its box is where the crop starts in the picture, and the
 * crop's size.
 * Its flow is in the flat flows' array. In `time`, y and z are its picture's width and height. A flat
 * flipbook without times, such as an image group, has the times 0, 1, 2..., and each picture's crop is the
 * whole picture. */
typedef struct FlipbookFrameGPU {
	float crop[4], box[4], fire[4], fire_box[4], flow[4], flow_box[4], time[4];
} FlipbookFrameGPU;

/* ParticleFlipbook in scene_particles_data.hlsli */
typedef struct FlipbookGPU {
	/* x its first frame in the pool's frames, y how many, z the pictures' width in pixels, w its layer of the
	 * colour treatment's tables */
	uint32_t frames[4];
	/* x the flows' scale (the motion of a stored 1, in the picture's pixels); y 1 when the colour treatment
	 * applies; z its exposure; w a flat flipbook's brightness, which multiplies its colour */
	float values[4];
	float treatment_weights[4], treatment_range[4];
} FlipbookGPU;

/* What the pool keeps of each flipbook on the CPU: a six-way flipbook, which it owns (NULL when it was left
 * out or is flat), or whether a flat flipbook was loaded; its first frame in the pool's frames and how many,
 * its pictures' size (0 for a flat flipbook without times, whose pictures each have their own), and whether
 * it has times and flows. A flat flipbook without times, such as an image group, counts its time in pictures
 * when its frames are picked. */
typedef struct PoolBook {
	AeronSixwayFlipbook* asset;
	/* a flat flipbook file as it was read, kept to load its pages again (AeronFlipbookPool_LoadFlat), and
	 * the files of its colour pages and of its flows ("" without flows); NULL for the other flipbooks */
	AeronSixwayFlipbook* flat_file;
	char*                flat_maps[2];
	int                  flat;
	int                  first_frame, frames, pixels, height;
	/* a flat flipbook file's `box_px`; 0 for the others */
	int                  box_px;
	int                  timed, flows;
	/* how long it lasts in seconds (0 without times), its brightest fire, and for a flat flipbook its
	 * brightness and its flows' scale: the motion of a stored 1, in its pictures' pixels */
	float duration, fire_peak, brightness, flow_scale;
} PoolBook;

struct AeronFlipbookPool {
	int count;
	/* the size of the layers of the pages and of the flow's pages, and the mip levels */
	int page_size, flow_size, levels;
	/* an array for each of the six-way flipbooks' maps (MAP_*): the pages' maps, the fire's pages and the flow's
	 * pages. Without a six-way flipbook, a page of nothing each. */
	AeronTexture* maps[MAP_COUNT];
	AeronTexture *grade, *saturation;
	/* the flat flipbooks' pages, BC7 in sRGB, and the size of its layers; without a flat flipbook, a page of
	 * nothing. The same for their flows, BC5. */
	AeronTexture* flat;
	int           flat_size;
	AeronTexture* flat_flows;
	int           flat_flow_size;
	AeronBuffer * frames, *flipbooks;
	PoolBook*     books;
	/* every frame's crops, as the GPU has them, which the sprites also take for their blocks: the six-way
	 * flipbooks' first, `sixway_frames` of them, then the flat flipbooks', `frame_count` in all; and every
	 * frame's time, for picking the frames on the CPU */
	FlipbookFrameGPU* frame_crops;
	int               sixway_frames, frame_count;
	float*            times;
	/* goes up each time the flat flipbooks are loaded again, so that the rings make their looks again */
	uint32_t generation;
};

/* The frames of flipbook `flipbook` of the pool, which must be loaded, for picking the frames it shows
 * (sixway_flipbook_internal.h). */
SixTimes AeronFlipbookPoolInternal_Times(const struct AeronFlipbookPool* pool, int flipbook);

#endif /* AERON_SCENE_FLIPBOOK_POOL_INTERNAL_H */
