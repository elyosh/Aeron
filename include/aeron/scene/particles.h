#ifndef AERON_SCENE_PARTICLES_H
#define AERON_SCENE_PARTICLES_H

/*
 * Particles: many small sprites drawn from a six-way flipbook
 * (aeron/scene/sixway_effect.h), lit by the scene.
 *
 * The caller writes each particle once, when it's born: where and when, how
 * it moves, and how its size, opacity, fire and roll change over its life.
 * The particles of one flipbook go into a ring of these birth records, which
 * stays on the GPU; a new particle takes the place of the oldest when the
 * ring is full. Each view draws a whole ring in one instanced draw. The
 * vertex shader works out each particle's place, size, roll, frame and light
 * from its record and its age, and drops the dead ones. So the CPU's work
 * grows with the births, not with the particles alive.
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
 *   - isn't sorted. The particles are drawn with weighted blended
 *     order-independent transparency into an image of the render's size,
 *     which is blended over the scene after the transparent meshes, before
 *     the overlay billboards. They fade by the fog and by the explosions'
 *     smoke in front of them (the explosion layer), and don't write it;
 *   - loops its flipbook without the loop's blend, and can play it without
 *     the flow between stored frames.
 * Particles that move write their motion vectors where they're at least
 * half opaque.
 */

#include <stdint.h>

#include "aeron/scene/sixway_effect.h"

#ifdef __cplusplus
extern "C" {
#endif

struct AeronScene3D;

typedef struct AeronParticleRing AeronParticleRing;

/* The most particles a ring holds. */
#define AERON_PARTICLE_RING_MAX 65536

/* A ring of `capacity` particles (1 to AERON_PARTICLE_RING_MAX) drawn with
 * flipbook `asset`, which must outlive it. NULL on failure, with the reason
 * logged. Needs the render device. */
AeronParticleRing* AeronParticleRing_Create(const AeronSixwayEffectAsset* asset, uint32_t capacity);
void               AeronParticleRing_Destroy(AeronParticleRing* ring);
/* Drops every particle, as when the caller's clock goes back. */
void AeronParticleRing_Clear(AeronParticleRing* ring);

typedef struct AeronParticleBirth {
	/* when it's born, in seconds on the ring's clock (the caller's) */
	double time;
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
 * the newest. A view draws this many. */
uint32_t AeronParticleRing_Count(AeronParticleRing* ring, double time);

typedef struct AeronSceneParticlesDesc {
	AeronParticleRing* ring;
	/* now, on the ring's clock, and on the previous frame, for the motion vectors (the same: no motion of
	 * the particles' own) */
	double time, prev_time;
	/* where the ring's origin is in the scene */
	float origin[3];
	/* multiplies the light on the smoke: the sun's, the point lights' and the ambient light (1: as fitted) */
	float smoke_lighting;
	/* the stretch of the flipbook that loops, all zero for none. Its blend isn't used: from the last stored
	 * frame before `to`, the picture cross-fades to the stored frame nearest `from`. */
	AeronSixwayEffectLoop loop;
	/* 1 moves the stored frames along their flow toward the moment shown, as the six-way sprites do; 0
	 * cross-fades them */
	int flow;
	/* the particles' look, or NULL to draw the flipbook as baked. Its mirror flips every particle. */
	const AeronSceneSixwayEffectLook* look;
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
