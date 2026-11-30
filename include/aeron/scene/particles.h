#ifndef AERON_SCENE_PARTICLES_H
#define AERON_SCENE_PARTICLES_H

/*
 * Particles: many small sprites drawn from six-way flipbooks
 * (aeron/scene/sixway_effect.h), lit by the scene.
 *
 * A pool holds the flipbooks that particles draw from: their pages are
 * copied into shared texture arrays, so particles of any of them can be
 * drawn together. A ring belongs to a pool. It has a table of looks, each
 * a flipbook of the pool and how it's drawn: its tints, fire ramp, loop and
 * flow.
 *
 * The caller writes each particle once, when it's born: where and when, its
 * look, how it moves, and how its size, opacity, fire and roll change over
 * its life. The ring keeps these birth records on the GPU; a new particle
 * takes the place of the oldest when the ring is full. The vertex shader
 * works out each particle's place, size, roll, frame and light from its
 * record and its age, and drops the dead ones. So the CPU's work grows with
 * the births, not with the particles alive.
 *
 * The six-way sprites draw from a pool too (AeronSceneSixwayEffectDesc.pool).
 * Each view sorts a ring's particles together with its six-way sprites, on
 * the GPU, by their distance along the view, and draws them in that order in
 * one instanced draw, so a particle can be in front of a sprite and behind
 * another. That's for the first ring of the sprites' pool; the view's other
 * rings are each sorted and drawn after, on their own.
 *
 * A particle moves with the closed form for a constant acceleration a and a
 * drag k: at age t, x0 + v0·t + a·t²/2 without drag, and
 * x0 + (a/k)·t + (v0 − a/k)·(1 − e^(−k·t))/k with it. So it takes the same
 * path at any frame rate.
 *
 * Compared with the six-way sprites, a particle:
 *   - faces the camera, turned by its roll, or stretches along its motion;
 *   - is lit once, in the vertex shader: the sun, the ambient light and the
 *     point lights of the scene's light cluster at its centre, each on the
 *     responses on its side. It has no light grid;
 *   - has no depth map: its smoke is a slab as thick as the particle is
 *     wide, faded where it meets the scene's depth;
 *   - loops its flipbook without the loop's blend, and can play it without
 *     the flow between stored frames.
 * The particles and the sprites are drawn nearest first, each under the ones
 * before ("under"), into one image of the render's size. It's blended over
 * the opaque meshes and the volume effects, under everything transparent.
 * They fade by the fog and by the volume effects' smoke in front of them,
 * and write the explosion layer, so their smoke hides what's drawn after
 * them.
 *
 * Particles that move write their motion vectors where they're at least
 * half opaque.
 */

#include <stdint.h>

#include "aeron/scene/sixway_effect.h"

#ifdef __cplusplus
extern "C" {
#endif

struct AeronScene3D;

typedef struct AeronParticlePool AeronParticlePool;
typedef struct AeronParticleRing AeronParticleRing;

/* Makes a pool of the `count` flipbooks `flipbooks`, which are then its flipbooks 0 to count - 1. It copies their
 * textures on the GPU, so they can be released afterwards (AeronSixwayEffect_ReleasePages); the six-way sprites
 * still read the flipbooks themselves. Their maps must have the same formats and mip levels, and their flow pages
 * a quarter of their pages' size, as volume_bake sixway writes them (AeronParticlePool_Fits). NULL on failure,
 * with the reason logged. Needs the render device. */
AeronParticlePool* AeronParticlePool_Create(const AeronSixwayEffectAsset* const* flipbooks, int count);
/* Whether flipbook `flipbook` can be in a pool whose first flipbook is `first`: 1 or 0. */
int AeronParticlePool_Fits(const AeronSixwayEffectAsset* flipbook, const AeronSixwayEffectAsset* first);
/* Its rings must be destroyed first. */
void AeronParticlePool_Destroy(AeronParticlePool* pool);
/* How long flipbook `flipbook` of the pool lasts, in seconds; 0 when there's no such flipbook. */
float AeronParticlePool_Duration(const AeronParticlePool* pool, int flipbook);

/* The most particles a ring holds, and the most looks it has. */
#define AERON_PARTICLE_RING_MAX 65536
#define AERON_PARTICLE_LOOKS_MAX 256

/* A ring of `capacity` particles (1 to AERON_PARTICLE_RING_MAX) of pool `pool`, which must outlive it. NULL on
 * failure, with the reason logged. */
AeronParticleRing* AeronParticleRing_Create(AeronParticlePool* pool, uint32_t capacity);
void               AeronParticleRing_Destroy(AeronParticleRing* ring);
/* Drops every particle, as when the caller's clock goes back. */
void AeronParticleRing_Clear(AeronParticleRing* ring);

/* How a particle is drawn: a flipbook of the ring's pool and its look. */
typedef struct AeronParticleLook {
	int flipbook;
	/* the stretch of the flipbook that loops, all zero for none. Its blend isn't used: from the last stored
	 * frame before `to`, the picture cross-fades to the stored frame nearest `from`. */
	AeronSixwayEffectLoop loop;
	/* 1 moves the stored frames along their flow toward the moment shown, as the six-way sprites do; 0
	 * cross-fades them */
	int flow;
	/* multiplies the light on the smoke: the sun's, the point lights' and the ambient light (1: as fitted) */
	float smoke_lighting;
	/* tints, fire brightness and ramp, opacity, and the mirror, which flips every particle of the look */
	AeronSceneSixwayEffectLook look;
} AeronParticleLook;

/* Sets the ring's looks: a birth's `look` is an index into them. At most AERON_PARTICLE_LOOKS_MAX. They go to
 * the GPU with the next frame that draws the ring. Returns 0, and changes nothing, when one names a flipbook the
 * pool doesn't have. */
int AeronParticleRing_SetLooks(AeronParticleRing* ring, const AeronParticleLook* looks, uint32_t count);

typedef struct AeronParticleBirth {
	/* when it's born, in seconds on the ring's clock (the caller's) */
	double time;
	/* its look, an index into the ring's looks */
	int look;
	/* where it's born, relative to the ring's origin (AeronSceneParticlesDesc.origin), in scene units */
	float position[3];
	/* its velocity at birth, in scene units per second, its acceleration, in scene units per second squared,
	 * and its drag per second (0: none) */
	float velocity[3], acceleration[3], drag;
	/* how long it lives, in seconds; above 0 */
	float lifetime;
	/* its width at birth and at its death, in scene units, both above 0. In between it's
	 * size_start + (size_end − size_start) × f^size_power, f going from 0 to 1 over its life. */
	float size_start, size_end, size_power;
	/* its opacity and its fire's brightness at birth and at its death, linear in between */
	float opacity_start, opacity_end, fire_start, fire_end;
	/* its roll at birth, in radians, and how fast it turns, in radians per second */
	float roll, roll_rate;
	/* stretches it along its motion: its tail is where it was this many seconds before. 0: it faces the
	 * camera and the picture keeps its shape */
	float stretch;
	/* its flipbook's time at birth, in seconds, and how many seconds of the flipbook play per second of its
	 * life: 0 keeps that moment */
	float flipbook_time, flipbook_speed;
	/* flips its picture left to right, and its lighting with it */
	int mirror;
} AeronParticleBirth;

/* Adds `count` births to the ring. They go to the GPU with the next frame that draws the ring. Returns 0, and
 * adds none, when one has a value out of its range. Times are kept as floats from the first birth after the
 * ring was empty, so they keep their precision for a few hours of particles in a row. */
int AeronParticleRing_Add(AeronParticleRing* ring, const AeronParticleBirth* births, uint32_t count);
/* How many particles may still be alive at `time`: the ring's records from the oldest that is still alive to
 * the newest. A view sorts and draws this many. */
uint32_t AeronParticleRing_Count(AeronParticleRing* ring, double time);

typedef struct AeronSceneParticlesDesc {
	AeronParticleRing* ring;
	/* now, on the ring's clock, and on the previous frame, for the motion vectors (the same: no motion of
	 * the particles' own) */
	double time, prev_time;
	/* where the ring's origin is in the scene */
	float origin[3];
	/* the views that draw the ring, one bit for each view of AeronScene_SetViews; 0 for every view */
	uint32_t view_mask;
} AeronSceneParticlesDesc;

/* The most rings a frame draws. */
#define AERON_SCENE_MAX_PARTICLE_RINGS 64

/* Adds a ring to the frame being built (after AeronScene_Begin). Returns 0 when the frame has
 * AERON_SCENE_MAX_PARTICLE_RINGS already or the description is invalid. */
int AeronScene_AddParticles(struct AeronScene3D* scene, const AeronSceneParticlesDesc* desc);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_PARTICLES_H */
