#ifndef AERON_SCENE_PARTICLES_INTERNAL_H
#define AERON_SCENE_PARTICLES_INTERNAL_H

/* The particles' pool and rings (aeron/scene/particles.h) as particles.c makes them, for the six-way sprites
 * (sixway_effect.c), which draw from the same pool, and for the explosions' image (explosions.c), which sorts
 * and draws both. The GPU layouts match scene_particles_data.hlsli and scene_particles.hlsli. */

#include "sixway_internal.h"

#include "aeron/scene/particles.h"

/* The pool's texture arrays: the pages' maps, then the fire's pages and the flow's pages. */
enum { POOL_RESPONSES_A, POOL_RESPONSES_B, POOL_COLOUR, POOL_DEPTH, POOL_FIRE, POOL_FLOW, POOL_MAPS };

/* ParticleRecord: 80 bytes. Halves are IEEE half floats, the first in the low 16 bits. */
typedef struct PartRecordGPU {
	/* xyz where it's born, relative to the ring's origin; w when, in seconds from the ring's epoch */
	float born[4];
	/* xyz its velocity at birth; w its lifetime */
	float velocity[4];
	/* xyz its acceleration; w its drag */
	float motion[4];
	/* halves: size start | end, size power | roll, roll rate | stretch, opacity start | end */
	uint32_t look_a[4];
	/* halves: fire start | end, flipbook time | speed; z 1 when mirrored; w its look */
	uint32_t look_b[4];
} PartRecordGPU;

/* ParticleFrame: a stored frame's crop, its fire's crop and its flow's crop in the pool's pages, each as the
 * six-way sprites' shaders take them (sixway_effect.c crop_gpu, fire_gpu, flow_gpu), and its time */
typedef struct PartFrameGPU {
	float crop[4], box[4], fire[4], fire_box[4], flow[4], flow_box[4], time[4];
} PartFrameGPU;

/* ParticleLook */
typedef struct PartLookGPU {
	/* x its flipbook, y 1 to move the frames along their flow + 2 to mirror, z the loop's last stored frame
	 * before `to`, w the stored frame at `from` (in the pool's frames) */
	uint32_t info[4];
	/* x the loop's from, y its to, z the smoke lighting, w 1 / the flipbook's brightest fire, for the ramp */
	float loop[4];
	float smoke_tint[4], fire_tint[4], ramp[AERON_SIXWAY_FIRE_RAMP_MAX][4];
	/* the flipbook's, as PartFlipbookGPU has them, for the vertex shaders: x its first frame in the pool's frames,
	 * y how many, z the pictures' width in pixels */
	uint32_t frames[4];
} PartLookGPU;

/* ParticleFlipbook */
typedef struct PartFlipbookGPU {
	/* x its first frame in the pool's frames, y how many, z the pictures' width in pixels, w its layer of the
	 * colour treatment's tables */
	uint32_t frames[4];
	/* x the motion a stored 1 is, in the picture's pixels; y 1 when the colour treatment applies; z its
	 * exposure */
	float values[4];
	float treatment_weights[4], treatment_range[4];
} PartFlipbookGPU;

/* What the pool keeps of each flipbook on the CPU. */
typedef struct PoolBook {
	int   first_frame, frames;
	/* its first cell in the pool's cells */
	uint32_t first_cell;
	float    duration, fire_peak;
	int      pixels;
	/* its colour treatment, as the shaders take it (PartFlipbookGPU) */
	int   treated;
	float treatment_weights[3], exposure, treatment_range[4];
} PoolBook;

struct AeronParticlePool {
	int count;
	/* the size of the layers of the pages and of the flow's pages, and the mip levels */
	int           page_size, flow_size, levels;
	AeronTexture* maps[POOL_MAPS];
	AeronTexture *grade, *saturation;
	AeronBuffer * frames, *flipbooks;
	/* every flipbook's cells, one rectangle per uint (sixway_effect.c load_cells) */
	AeronBuffer* cells;
	PoolBook*    books;
	/* every frame's crops in the pool, as the GPU has them, for the six-way sprites; and every frame's time, for
	 * the looks' loops */
	PartFrameGPU* frame_crops;
	float*        times;
};

struct AeronParticleRing {
	AeronParticlePool* pool;
	uint32_t           capacity;
	AeronBuffer *      buffer, *looks_buffer;
	PartRecordGPU*     records;
	/* when each slot's particle dies, in seconds from the epoch */
	float* death;
	double epoch;
	/* the slots that may be alive: `count` of them from `oldest`; the next birth goes after them */
	uint32_t oldest, count;
	/* the slots written since the last upload: `dirty_count` of them from `dirty_first` */
	uint32_t    dirty_first, dirty_count;
	PartLookGPU looks[AERON_PARTICLE_LOOKS_MAX];
	uint32_t    look_count;
	int         looks_dirty;
};

/* ParticlesVS in scene_particles.hlsli: the vertex shaders' block for a ring, also the six-way sprites' in the
 * explosions' vertex shader */
typedef struct PartVS {
	float view_proj[16], unjittered_view_proj[16], prev_view_proj[16];
	/* x 1 when the motion vectors include the camera's; y the previous frame's time, from the ring's epoch */
	float params[4];
	float camera[4];
	float camera_right[4], camera_up[4], camera_forward[4];
	/* xyz the ring's origin in the scene; w now, from the ring's epoch */
	float origin[4];
	/* x the first slot that may be alive, y the ring's capacity, z the particles drawn */
	float ring[4];
	float to_sun[4], sun[4];
	/* rgb the environment's radiance to light on a response; w a point light's illuminance to the asset's
	 * units (0: no point lights) */
	float ambient[4];
	float environment_basis[3][4];
} PartVS;

/* ParticlesFS in scene_particles_frag.hlsli: the fragment shaders' block for a view */
typedef struct PartFS {
	/* x 1 / the pool's pages' size, y 1 / its flow pages' size, z the explosions' brightness */
	float pages[4];
	/* xyz the camera, w its near plane */
	float camera[4];
	float forward[4];
	/* xy the viewport's first render pixel */
	float            viewport[4];
	AeronSceneFogGPU fog;
} PartFS;

typedef char PartVSFits[sizeof(PartVS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];
typedef char PartFSFits[sizeof(PartFS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];

/* A ring of the frame. */
typedef struct PartDraw {
	AeronSceneParticlesDesc desc;
	/* this frame: the first slot and the slots that may be alive, and the times from the ring's epoch */
	uint32_t first, count;
	float    now, before;
} PartDraw;

typedef struct AeronSceneParticlesFx {
	PartDraw list[AERON_SCENE_MAX_PARTICLE_RINGS];
	int      count;
	/* GPU objects, made at the first frame with particles; `failed` turns the particles off for good */
	int                    tried, failed;
	AeronShader *          vel_vs, *vel_fs;
	AeronGraphicsPipeline *vel_pipe, *temporal_vel_pipe;
	AeronSampler*          linear;
	/* this view: the rings it draws */
	int shown;
} AeronSceneParticlesFx;

/* Whether the view being rendered draws ring `draw`. */
int AeronSceneParticlesInternal_InView(const struct AeronScene3D* s, const PartDraw* draw);
/* The vertex shaders' block for ring `draw` (NULL: no ring) in this view, with the lights and the pool's most
 * cells left to the caller. */
void AeronSceneParticlesInternal_VertexBlock(const struct AeronScene3D* s, const PartDraw* draw, PartVS* block);
/* Binds what the vertex shaders read of ring `ring` and pool `pool` as vertex storage buffers `first` to
 * `first + 3`: the records, the frames, the looks and the cells. Without a ring, its buffers' slots hold the
 * pool's frames, which the shader then doesn't read. */
void AeronSceneParticlesInternal_BindRing(AeronRenderPass* pass, const AeronParticleRing* ring,
										  const AeronParticlePool* pool, uint32_t first);

/* The view's six-way sprites for the explosions' image (AeronSceneSixwayFx_Fill). */
typedef struct AeronSceneSixwayList {
	int                      count;
	const AeronParticlePool* pool;
	/* each sprite's values (SixwaySpriteVS, SixwaySprite and SixwayBlend in scene_sixway.hlsli), its light grid,
	 * and the rectangle around the sprites on screen */
	AeronBuffer * vertex, *fragment, *blend;
	/* nonzero when a sprite fades toward a second moment */
	int blending;
	/* the draw's instances for the sprites: one for each cell, or one for a sprite drawn as one rectangle */
	uint32_t      instances;
	AeronTexture* grids;
	AeronSampler* grid_sampler;
	AeronRectI    rect;
} AeronSceneSixwayList;

/* Builds the light grids of the view's six-way sprites and uploads their values, with `cmd`, outside any pass.
 * `out` gets them; its count is 0 when the view has none. Returns 0 when recording failed. */
int AeronSceneSixwayFx_Fill(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronSceneSixwayList* out);

#endif /* AERON_SCENE_PARTICLES_INTERNAL_H */
