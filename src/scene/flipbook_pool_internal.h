#ifndef AERON_SCENE_FLIPBOOK_POOL_INTERNAL_H
#define AERON_SCENE_FLIPBOOK_POOL_INTERNAL_H

/* A pool of flipbooks (aeron/scene/flipbook_pool.h) as flipbook_pool.c loads it, for the six-way sprites
 * (sixway_effect.c) and the particles (particles.c), which both draw from it. */

#include "sixway_internal.h"

#include "aeron/scene/flipbook_pool.h"

/* ParticleFrame in scene_particles_data.hlsli: a stored frame's crop, its fire's crop and its flow's crop in the
 * pool's pages, 4 floats each as the six-way sprites' shaders take them too, and its time. A flat flipbook's
 * picture has only its crop, in the flat array: its first texel and layer, and in w the levels of its page; and its
 * box: 0, 0, its width and height. */
typedef struct FlipbookFrameGPU {
	float crop[4], box[4], fire[4], fire_box[4], flow[4], flow_box[4], time[4];
} FlipbookFrameGPU;

/* ParticleFlipbook in scene_particles_data.hlsli */
typedef struct FlipbookGPU {
	/* x its first frame in the pool's frames, y how many, z the pictures' width in pixels, w its layer of the
	 * colour treatment's tables */
	uint32_t frames[4];
	/* x the motion a stored 1 is, in the picture's pixels; y 1 when the colour treatment applies; z its
	 * exposure */
	float values[4];
	float treatment_weights[4], treatment_range[4];
} FlipbookGPU;

/* What the pool keeps of each flipbook on the CPU: a six-way flipbook, which it owns (NULL when it was left out or
 * is flat), or whether a flat flipbook was loaded; its first frame in the pool's frames and how many. */
typedef struct PoolBook {
	AeronSixwayEffectAsset* asset;
	int                     flat;
	int                     first_frame, frames, pixels;
	float                   duration, fire_peak;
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
	 * nothing */
	AeronTexture* flat;
	int           flat_size;
	AeronBuffer * frames, *flipbooks;
	PoolBook*     books;
	/* every frame's crops, as the GPU has them, which the six-way sprites also take for their blocks: the six-way
	 * flipbooks' first, `sixway_frames` of them, then the flat flipbooks', `frame_count` in all; and every six-way
	 * frame's time, for the particles' looks' loops */
	FlipbookFrameGPU* frame_crops;
	int               sixway_frames, frame_count;
	float*            times;
	/* goes up each time the flat flipbooks are loaded again, so that the rings make their looks again */
	uint32_t generation;
};

#endif /* AERON_SCENE_FLIPBOOK_POOL_INTERNAL_H */
