#ifndef AERON_SCENE_PARTICLES_H
#define AERON_SCENE_PARTICLES_H

/*
 * Particles: many small sprites drawn from the flipbooks of a pool
 * (aeron/scene/flipbook_pool.h): six-way flipbooks
 * (aeron/scene/sixway_flipbook.h), lit by the scene, and flat flipbooks,
 * pictures that aren't lit.
 *
 * The pool's shared texture arrays hold all its flipbooks' pages, so
 * particles of any of them, of either kind, can be drawn together and sorted
 * against each other. A ring belongs to a pool. It has a table of looks, each
 * a flipbook of the pool and how it's drawn: its loop and flow, and for a
 * six-way flipbook its tints and fire ramp. A flat flipbook without times,
 * such as an image group, can play its pictures again after the last one.
 *
 * The caller writes each particle once, when it's born: where and when, its
 * look, how it moves, and how its size, opacity, fire and roll change over
 * its life. The ring keeps these birth records on the GPU; a new particle
 * takes the place of the oldest when the ring is full. The vertex shader
 * works out each particle's place, size, roll, frame and light from its
 * record and its age, and drops the dead ones. So the CPU's work grows with
 * the births, not with the particles alive.
 *
 * Each view sorts a ring's particles on the GPU by their distance along the
 * view, and draws them in that order in one instanced draw. The rings of a
 * frame are drawn one after the other: a later ring's particles go behind an
 * earlier one's.
 *
 * A particle moves with the closed form for a constant acceleration a and a
 * drag k: at age t, x0 + v0·t + a·t²/2 without drag, and
 * x0 + (a/k)·t + (v0 − a/k)·(1 − e^(−k·t))/k with it. So it takes the same
 * path at any frame rate.
 *
 * A particle of a flat look shows its flipbook's picture of the moment, times
 * its colour, its opacity and the flipbook's brightness. The colour and the
 * opacity go linearly from their start to their end over its life. A texel of
 * 1 times a colour of 1 is as bright as the scene's other unlit images
 * (AeronScene_SetImageRadiance, times AeronScene_EmissiveScale), as for a
 * flat sprite. A picture that isn't square keeps its shape: the particle's
 * width is the picture's.
 *
 * Compared with the six-way sprites, a particle:
 *   - faces the camera, turned by its roll, or stretches along its motion.
 *     Its roll can be measured from a direction in the world, so it
 *     doesn't turn when the camera rolls;
 *   - is lit once, in the vertex shader: the sun, the ambient light and the
 *     point lights of the scene's light cluster at its centre, each on the
 *     responses on its side. It has no light grid;
 *   - has no depth map: its smoke is a slab as thick as the particle is
 *     wide, faded where it meets the scene's depth;
 *   - loops its flipbook without the loop's blend, and can play it without
 *     the flow between stored frames.
 * A flat look plays its flipbook as a flat sprite does, without the loop's
 * blend.
 * The particles are drawn farthest first, each over the ones before ("over"),
 * into the colour target they share with the six-way sprites, over them. It's
 * blended over the scene after the opaque meshes and the volume effects, under
 * everything transparent. Each pixel of a particle fades by the fog and by the
 * effects in front of it: the volume effects' and the six-way sprites' opacity
 * targets. So a particle inside a six-way sprite's smoke shows only where the
 * smoke in front of it is thin. A particle behind thin six-way smoke is faded
 * by it, but still drawn over it. The particles write their own opacity
 * target, so their smoke hides what's drawn after them.
 *
 * Particles that move write their motion vectors where they're at least
 * half opaque.
 */

#include <stdint.h>

#include "aeron/scene/flipbook_pool.h"
#include "aeron/scene/sprites.h"

#ifdef __cplusplus
extern "C" {
#endif

struct AeronScene3D;

typedef struct AeronParticleRing AeronParticleRing;


/* The most particles a ring holds, and the most looks it has. */
#define AERON_PARTICLE_RING_MAX 65536
#define AERON_PARTICLE_LOOKS_MAX 256

/* A ring of `capacity` particles (1 to AERON_PARTICLE_RING_MAX) of pool `pool`, which must outlive it. NULL on
 * failure, with the reason logged. */
AeronParticleRing* AeronParticleRing_Create(AeronFlipbookPool* pool, uint32_t capacity);
void               AeronParticleRing_Destroy(AeronParticleRing* ring);
/* Drops every particle, as when the caller's clock goes back. */
void AeronParticleRing_Clear(AeronParticleRing* ring);

/* How a particle is drawn: a flipbook of the ring's pool and its look. */
typedef struct AeronParticleLook {
	int flipbook;
	/* a flipbook with times (AeronFlipbookPool_Duration): the stretch of the flipbook that loops, all zero
	 * for none. Its blend isn't used: from the last stored frame before `to`, the picture cross-fades to the
	 * stored frame nearest `from`; without flows, the last frame shows until `to`. */
	AeronSixwayFlipbookLoop loop;
	/* 1 moves the stored frames along their flow toward the moment shown, as the sprites do; 0 cross-fades
	 * them. A flat flipbook without flows holds each frame until the next. */
	int flow;
	/* six-way: multiplies the light on the smoke: the sun's, the point lights' and the ambient light (1: as
	 * fitted) */
	float smoke_lighting;
	/* six-way: tints, fire brightness and ramp; both kinds: the opacity, and the mirror, which flips every
	 * particle of the look */
	AeronSceneSixwaySpriteLook look;
	/* a flat flipbook without times: 1 plays the pictures again from the first after the last; 0 keeps the
	 * last */
	int repeat;
} AeronParticleLook;

/* Sets the ring's looks: a birth's `look` is an index into them. At most AERON_PARTICLE_LOOKS_MAX. They go to
 * the GPU with the next frame that draws the ring, and again when the pool's flat flipbooks are loaded again.
 * Returns 0, and changes nothing, when one names a flipbook the pool doesn't have. */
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
	/* its opacity, and for a six-way look its fire's brightness, at birth and at its death, linear in between */
	float opacity_start, opacity_end, fire_start, fire_end;
	/* a flat look: the linear colour that multiplies its picture, at birth and at its death, linear in between.
	 * Above 1 makes it brighter, for the bloom. */
	float color_start[3], color_end[3];
	/* its roll at birth, in radians, and how fast it turns, in radians per second */
	float roll, roll_rate;
	/* The direction its roll is measured from, in the ring's axes, usually the camera's up at its birth. The
	 * particle then keeps its roll in the world and doesn't turn when the camera rolls. When the view looks almost
	 * straight along `up`, the roll is measured from the camera's up, and the particle turns quickly as the view
	 * passes that direction. When `up` is zero, the roll is always measured from the camera's up, so the particle
	 * turns with the camera. */
	float up[3];
	/* stretches it along its motion: its tail is where it was this many seconds before. 0: it faces the
	 * camera and the picture keeps its shape */
	float stretch;
	/* a look with times: its flipbook's time at birth, in seconds, and how many seconds of the flipbook play
	 * per second of its life: 0 keeps that moment. A flat look without times: its picture at birth, counted
	 * from 0, and how many pictures play per second of its life */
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
	/* The ring's axes in the scene, as rows: where its births' x, y and z go. All zero: the scene's own axes. A
	 * ring that moves with something, as a cockpit's does, sets `moves` and gives its origin and axes on the
	 * frame before too, for the motion vectors; without `moves`, they're this frame's. */
	float axes[3][3];
	int   moves;
	float prev_origin[3], prev_axes[3][3];
	/* the views that draw the ring, one bit for each view of AeronScene_SetViews; 0 for every view */
	uint32_t view_mask;
} AeronSceneParticlesDesc;

/* The most rings a frame draws. */
#define AERON_SCENE_MAX_PARTICLE_RINGS 64

/* Adds a ring to the frame being built (after AeronScene_Begin). Returns 0 when the frame has
 * AERON_SCENE_MAX_PARTICLE_RINGS already or the description is invalid. */
int AeronScene_AddParticles(struct AeronScene3D* scene, const AeronSceneParticlesDesc* desc);

/* Makes the particles' shaders and pipelines for the scene now, so that the
 * first frame that draws particles doesn't wait for them. One of them depends
 * on the scene's colour format and sample count, so a new scene needs them
 * again. Call it in a frame that is already a transition, such as a loading
 * screen. AeronScene_PrepareResources makes them too. Returns 0 if they can't
 * be made. */
int AeronScene_PrepareParticles(struct AeronScene3D* scene);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_PARTICLES_H */
