#ifndef AERON_SCENE_SPRITES_H
#define AERON_SCENE_SPRITES_H
/*
 * Effect sprites: six-way sprites, pictures of a six-way flipbook
 * (aeron/scene/sixway_flipbook.h) lit by the scene, and flat sprites,
 * unlit pictures of a flat flipbook. Both come from a pool of flipbooks
 * (aeron/scene/flipbook_pool.h), face the camera or lie in a plane, and are
 * drawn one by one, in one list, so the two kinds hide each other. Small lit
 * sprites in large numbers are particles instead (aeron/scene/particles.h).
 *
 * Each frame, the caller adds the sprites to draw. After its depth prepass,
 * the scene draws them into an off-screen buffer the size of the render. A
 * six-way sprite shows:
 *   - the two stored frames around the moment shown, each moved along the
 *     flow toward that moment, blended. A sprite can loop over a stretch of
 *     its flipbook (AeronSixwayFlipbookLoop);
 *   - lit by the sun, the ambient light of the scene's diffuse environment
 *     and its point lights, each mixing the six responses by where the light
 *     comes from (the squares of its direction's components). Point lights
 *     are taken at the middle of the smoke along each pixel's ray;
 *   - plus the fire, then the asset's colour treatment, as for the volume
 *     effects, faded by the fog in front of the smoke;
 *   - changed by the sprite's look, if it has one: tints, fire brightness,
 *     fire colour ramp, opacity and mirroring;
 *   - faded where the scene's depth is inside the smoke, which is taken as
 *     even between its start and its end;
 *   - and it writes the sprites' opacity target, which later passes read.
 * The nearest sprites, when their pictures' texels each cover at least two
 * pixels across, are drawn at half resolution, into a second buffer that is
 * then scaled up over the others.
 * The sprites are drawn farthest first, each over what's drawn, into a colour
 * target that they share with the particles, which is blended over the scene
 * after the opaque meshes and the volume effects.
 *
 * The lighting settings are the volume effects': AeronScene_SetVolumeEffectSun,
 * AeronScene_SetVolumeEffectLighting (its fitted illuminance, and the
 * strengths of the point lights and the ambient light; not its shadow
 * settings, as the responses are always shadowed) and
 * AeronScene_SetVolumeEffectBrightness. When a view also draws volume
 * effects, the volumes' smoke in front of a sprite hides it, and what is drawn
 * later reads both opacity targets. A sprite in front of a volume doesn't hide
 * it, but is drawn over it.
 *
 * Each view builds a light grid for each sprite that a point light reaches.
 * Sprites that are larger on screen get a finer grid.
 *
 * Flat sprites (AeronScene_AddFlatSprite) are drawn into the same buffer,
 * unlit, in the same list as the six-way sprites. Like the six-way sprites,
 * they blend the two stored frames around the moment shown, moved along the
 * flow when the flipbook has one, and they loop the same way.
 */

#include <stdint.h>

#include "aeron/scene/sixway_flipbook.h"

#ifdef __cplusplus
extern "C" {
#endif

struct AeronScene3D;
struct AeronFlipbookPool;

/* The most six-way sprites a view draws per frame. A scene's list holds this
 * many for each of its views (AERON_MAX_VIEWS). */
#define AERON_SCENE_MAX_SPRITES 2048

/* The most stops of a fire ramp. */
#define AERON_SIXWAY_FIRE_RAMP_MAX 8

/* Changes that a sprite makes to its flipbook's look. */
typedef struct AeronSceneSixwaySpriteLook {
	/* Multiply the colour of the smoke and of the fire (linear RGB). */
	float smoke_tint[3];
	float fire_tint[3];
	/* Multiplies the fire. */
	float fire_brightness;
	/* Multiplies the opacity of the smoke and of the fire. */
	float opacity;
	/* Flips the picture left to right. The lighting is flipped too: a light
	 * on the right lights the side that was baked as the left side. */
	int mirror;
	/* Recolours the fire. The fire's brightness divided by the flipbook's
	 * brightest fire (AeronSixwayFlipbook_FirePeak) gives a place from 0 to 1,
	 * and the colour is interpolated between the stops around it. The fire
	 * keeps its brightness. The stops' places go up from 0 to 1. The ramp
	 * isn't used when it has 0 stops, or when the flipbook has no fire_peak. */
	int   fire_ramp_count;
	float fire_ramp_at[AERON_SIXWAY_FIRE_RAMP_MAX];
	float fire_ramp_color[AERON_SIXWAY_FIRE_RAMP_MAX][3];
} AeronSceneSixwaySpriteLook;

/* Sets the look that draws the flipbook as baked: tints, brightness and
 * opacity of 1, no mirroring and no ramp. */
void AeronSceneSixwaySpriteLook_Default(AeronSceneSixwaySpriteLook* look);

typedef struct AeronSceneSixwaySpriteDesc {
	const AeronSixwayFlipbook* asset;
	/* In seconds from the explosion's start, as it plays. Any value: the
	 * frames around it are blended along their flow. With a loop, pass the
	 * time without wrapping it: the sprite wraps it. */
	float time;
	/* The stretch of the flipbook that loops; all zero for none, and then
	 * the last frame stays. */
	AeronSixwayFlipbookLoop loop;
	/* The corners of the picture, in world space: its top left, top right,
	 * bottom right and bottom left. Build them on the camera's right and up
	 * axes, as for a billboard, so the sprite faces the camera; the picture's
	 * width is AeronSixwayFlipbook_PictureSize metres of the simulation. */
	float corners[4][3];
	/* The same corners on the previous frame, for the motion vectors; NULL
	 * for none. */
	const float (*prev_corners)[3];
	/* Multiplies the light on the smoke: the sun's, the point lights' and
	 * the ambient light (1: as fitted). */
	float smoke_lighting;
	/* The views that draw the sprite, one bit for each view of
	 * AeronScene_SetViews; 0 for every view. */
	uint32_t view_mask;
	/* The sprites of one effect share a light list, chosen for all of their
	 * smoke: give them the same nonzero group. 0: the sprite has its own. */
	uint32_t group;
	/* The id of the sprite's own effect (AeronSceneLight.effect). That
	 * effect's lights don't light the sprite's smoke, because the fire's
	 * glow already does. The sprites of a group use their first sprite's
	 * value. With 0, a light at the sprite's centre counts as its own. */
	uint32_t own_light;
	/* The sprite's look, or NULL to draw the flipbook as baked. */
	const AeronSceneSixwaySpriteLook* look;
} AeronSceneSixwaySpriteDesc;

/* Adds a sprite to the frame being built (after AeronScene_Begin), drawn
 * in the order added, so add them from the farthest to the nearest. Each
 * view draws at most AERON_SCENE_MAX_SPRITES of them: past that, the
 * smallest on screen are dropped. Returns 0 when the list is full or the
 * description is invalid. */
int AeronScene_AddSixwaySprite(struct AeronScene3D* scene, const AeronSceneSixwaySpriteDesc* desc);

/* A flat sprite: a flat flipbook of a pool (aeron/scene/flipbook_pool.h) at a
 * moment, drawn into the six-way sprites' buffer. It shows the picture of that
 * moment, premultiplied, times its colour and the flipbook's brightness
 * (AeronFlipbookPool_Brightness). It isn't lit: a texel of 1 times a colour of
 * 1 is as bright as the scene's other unlit images
 * (AeronScene_SetImageRadiance, times AeronScene_EmissiveScale). It's a card:
 * what's in front of its plane hides it, as it hides a billboard, with a short
 * soft edge centred on the plane. The fog and the volumes' smoke in front of it
 * fade it, and it writes the sprites' opacity target, from a twentieth of its width
 * around its plane. */
typedef struct AeronSceneFlatSpriteDesc {
	const struct AeronFlipbookPool* pool;
	/* a flat flipbook of the pool */
	int flipbook;
	/* In seconds of the flipbook, as AeronSceneSixwaySpriteDesc.time. A
	 * flipbook without times, such as an image group, shows its picture i
	 * from i / frames_per_s until the next. */
	float time;
	/* The stretch that loops, as AeronSceneSixwaySpriteDesc.loop, in the
	 * same seconds as `time`; all zero for none. Without flows, the loop's
	 * last frame shows until `to`, then its first. */
	AeronSixwayFlipbookLoop loop;
	/* For a flipbook without times: its pictures per second, above 0. */
	float frames_per_s;
	/* The corners of the picture, as AeronSceneSixwaySpriteDesc.corners: its
	 * top left, top right, bottom right and bottom left, in world space. */
	float corners[4][3];
	/* The same corners on the previous frame, for the motion vectors; NULL
	 * for none. */
	const float (*prev_corners)[3];
	/* rgb: the linear colour that multiplies the picture, already multiplied
	 * by the opacity; a: the opacity. */
	float color[4];
	/* Flips the picture left to right. */
	int mirror;
	/* The views that draw the sprite, as AeronSceneSixwaySpriteDesc.view_mask. */
	uint32_t view_mask;
} AeronSceneFlatSpriteDesc;

/* Adds a flat sprite to the frame being built, in the same list as the six-way
 * sprites (AeronScene_AddSixwaySprite): drawn in the order added, and counted
 * in AERON_SCENE_MAX_SPRITES. Returns 0 when the list is full or the
 * description is invalid, as when the pool has no such flat flipbook. */
int AeronScene_AddFlatSprite(struct AeronScene3D* scene, const AeronSceneFlatSpriteDesc* desc);

/* Makes the sprites' shaders and pipelines for the scene now, so that the
 * first frame that draws a sprite doesn't wait for them. One of them depends
 * on the scene's colour format and sample count, so a new scene needs them
 * again. Call it in a frame that is already a transition, such as a loading
 * screen. AeronScene_PrepareResources makes them too. Returns 0 if they can't
 * be made. */
int AeronScene_PrepareSprites(struct AeronScene3D* scene);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_SPRITES_H */
