#ifndef AERON_SCENE_SIXWAY_EFFECT_H
#define AERON_SCENE_SIXWAY_EFFECT_H

/*
 * Six-way effects: explosions drawn as sprites that face the camera, lit by
 * the scene.
 *
 * An asset is a six-way flipbook (NAME_sixway.yaml and its five KTX2
 * texture arrays, written by OpenXWA's volume_bake sixway). Each stored frame
 * is a picture of the explosion seen from one side. For each pixel it holds:
 *   - the smoke's responses to a white light from each of six directions
 *     (right, left, up, down, from the viewer's side, from behind), added
 *     up, in colour: the light map;
 *   - each direction's share of that light: the shares map, and the first
 *     value of the shape map; the share from behind is the rest;
 *   - the fire, which the scene's lights don't change;
 *   - the opacity, and where the smoke starts and ends along the view: the
 *     rest of the shape map;
 * and each frame has the motion to the next one (its flow). The frames are
 * cropped to their smoke and packed into pages.
 *
 * Flipbooks are loaded into a pool (aeron/scene/flipbook_pool.h), whose
 * shared texture arrays hold the pages of all its flipbooks, for the six-way
 * sprites and the particles alike. The pool owns them.
 *
 * Each frame, the caller adds the sprites to draw. The scene then, after its
 * depth prepass, draws them into an off-screen buffer of the render's size:
 *   - the two stored frames around the moment shown, each moved along the
 *     flow toward that moment, blended. A sprite can loop over a stretch of
 *     its flipbook (AeronSixwayEffectLoop);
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
 *   - writing the explosion layer, which what is drawn after them reads.
 * The nearest sprites, when their pictures' texels each cover at least two
 * pixels across, are drawn at half resolution, into a second buffer that the
 * composite scales up over the first.
 * The buffer is blended over the scene after the opaque meshes, where the
 * volume effects are.
 *
 * The lighting settings are the volume effects': AeronScene_SetVolumeEffectSun,
 * AeronScene_SetVolumeEffectLighting (its fitted illuminance, and the
 * strengths of the point lights and the ambient light; not its shadow
 * settings, as the responses are always shadowed) and
 * AeronScene_SetVolumeEffectBrightness. When a view also draws volume
 * effects, the volumes' smoke in front of a sprite hides it, and the
 * sprites' explosion layer is merged with the volumes' layer. A sprite in
 * front of a volume doesn't hide it, but is drawn over it.
 *
 * Each view builds a light grid for each sprite that a point light reaches.
 * Sprites that are larger on screen get a finer grid.
 *
 * Flat sprites (AeronScene_AddFlatSprite), pictures of a flat flipbook of a
 * pool, unlit, are drawn into the same buffer, in one list with the six-way
 * sprites, so the two kinds hide each other.
 */

#include <stdint.h>


#ifdef __cplusplus
extern "C" {
#endif

struct AeronScene3D;
struct AeronFlipbookPool;

typedef struct AeronSixwayEffectAsset AeronSixwayEffectAsset;

/* How long the explosion lasts as it plays, in seconds, to the end of its
 * last frame. */
float AeronSixwayEffect_Duration(const AeronSixwayEffectAsset* asset);
/* The width the pictures cover, and the largest side of the smoke's box over
 * all frames, in metres of the simulation. */
float AeronSixwayEffect_PictureSize(const AeronSixwayEffectAsset* asset);
float AeronSixwayEffect_BoxSize(const AeronSixwayEffectAsset* asset);

/* A stretch of a flipbook that plays over and over, in seconds of flipbook
 * time. Past `to`, the time goes back to `from`. `to` must be after `from`;
 * a `to` past the end of the flipbook counts as its end. The flipbook stores
 * the motion from each frame to the next, but none from the loop's end back
 * to its start, so:
 *   - With `blend` 0, `from` moves to the nearest stored frame. From the
 *     last stored frame before `to` until `to`, the picture cross-fades to
 *     the frame at `from`, without motion. This is for flipbooks made to
 *     loop.
 *   - With `blend`, over the loop's last `blend` seconds the picture fades
 *     toward the moment one loop length earlier, so that at `to` it shows
 *     the picture at `from`. Any stretch then loops without a seam, but the
 *     sprite costs about 1.5 times as much while it fades. The fade uses
 *     the part of the flipbook just before `from`, so a `blend` longer than
 *     `from` or than the loop is cut.
 * All zero: no loop. */
typedef struct AeronSixwayEffectLoop {
	float from, to, blend;
} AeronSixwayEffectLoop;

/* The light the explosion casts at `time` (in seconds from its start), as
 * AeronVolumeEffect_Light gives it: the illuminance per channel one scene
 * unit away for an explosion of scale 1 and brightness 1, in the colour of
 * its fire and the units the sprite is drawn in. `loop` is the sprite's loop,
 * or NULL for none. `radius`, if given, gets half the largest side of the
 * frame's smoke box, in metres of the simulation: the light's size. Returns
 * 0 when the asset has no light curve. */
int AeronSixwayEffect_Light(const AeronSixwayEffectAsset* asset, float time,
							const AeronSixwayEffectLoop* loop, float rgb[3], float* radius);
/* The luminance of the brightest fire over all frames, in the units the
 * fire is stored in. Fire ramps are relative to it. Returns 0 when the file
 * has no `fire_peak`, as with older bakes. */
float AeronSixwayEffect_FirePeak(const AeronSixwayEffectAsset* asset);

/* The most six-way sprites a view draws per frame. A scene's list holds this
 * many for each of its views (AERON_MAX_VIEWS). */
#define AERON_SCENE_MAX_SIXWAY_EFFECTS 2048

/* The most stops of a fire ramp. */
#define AERON_SIXWAY_FIRE_RAMP_MAX 8

/* Changes that a sprite makes to its flipbook's look. */
typedef struct AeronSceneSixwayEffectLook {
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
	 * brightest fire (AeronSixwayEffect_FirePeak) gives a place from 0 to 1,
	 * and the colour is interpolated between the stops around it. The fire
	 * keeps its brightness. The stops' places go up from 0 to 1. The ramp
	 * isn't used when it has 0 stops, or when the flipbook has no fire_peak. */
	int   fire_ramp_count;
	float fire_ramp_at[AERON_SIXWAY_FIRE_RAMP_MAX];
	float fire_ramp_color[AERON_SIXWAY_FIRE_RAMP_MAX][3];
} AeronSceneSixwayEffectLook;

/* Sets the look that draws the flipbook as baked: tints, brightness and
 * opacity of 1, no mirroring and no ramp. */
void AeronSceneSixwayEffectLook_Default(AeronSceneSixwayEffectLook* look);

typedef struct AeronSceneSixwayEffectDesc {
	const AeronSixwayEffectAsset* asset;
	/* In seconds from the explosion's start, as it plays. Any value: the
	 * frames around it are blended along their flow. With a loop, pass the
	 * time without wrapping it: the sprite wraps it. */
	float time;
	/* The stretch of the flipbook that loops; all zero for none, and then
	 * the last frame stays. */
	AeronSixwayEffectLoop loop;
	/* The corners of the picture, in world space: its top left, top right,
	 * bottom right and bottom left. Build them on the camera's right and up
	 * axes, as for a billboard, so the sprite faces the camera; the picture's
	 * width is AeronSixwayEffect_PictureSize metres of the simulation. */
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
	const AeronSceneSixwayEffectLook* look;
} AeronSceneSixwayEffectDesc;

/* Adds a sprite to the frame being built (after AeronScene_Begin), drawn
 * in the order added, so add them from the farthest to the nearest. Each
 * view draws at most AERON_SCENE_MAX_SIXWAY_EFFECTS of them: past that, the
 * smallest on screen are dropped. Returns 0 when the list is full or the
 * description is invalid. */
int AeronScene_AddSixwayEffect(struct AeronScene3D* scene, const AeronSceneSixwayEffectDesc* desc);

/* A flat sprite: a picture of a flat flipbook of a pool
 * (aeron/scene/flipbook_pool.h), drawn into the six-way sprites' buffer. It
 * shows its picture, premultiplied, times its colour. It isn't lit: a texel of
 * 1 times a colour of 1 is as bright as the scene's other unlit images
 * (AeronScene_SetImageRadiance, times AeronScene_EmissiveScale). It's a card:
 * what's in front of its plane hides it, as it hides a billboard, with a short
 * soft edge centred on the plane. The fog and the volumes' smoke in front of it
 * fade it, and it writes the explosion layer, from a twentieth of its width
 * around its plane. */
typedef struct AeronSceneFlatSpriteDesc {
	const struct AeronFlipbookPool* pool;
	/* a flat flipbook of the pool, and its picture, from 0 */
	int flipbook, picture;
	/* The corners of the picture, as AeronSceneSixwayEffectDesc.corners: its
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
	/* The views that draw the sprite, as AeronSceneSixwayEffectDesc.view_mask. */
	uint32_t view_mask;
} AeronSceneFlatSpriteDesc;

/* Adds a flat sprite to the frame being built, in the same list as the six-way
 * sprites (AeronScene_AddSixwayEffect): drawn in the order added, and counted
 * in AERON_SCENE_MAX_SIXWAY_EFFECTS. Returns 0 when the list is full or the
 * description is invalid, as when the pool has no such picture. */
int AeronScene_AddFlatSprite(struct AeronScene3D* scene, const AeronSceneFlatSpriteDesc* desc);

/* Makes the sprites' shaders and pipelines for the scene now, so that the
 * first frame that draws a sprite doesn't wait for them. One of them depends
 * on the scene's colour format and sample count, so a new scene needs them
 * again. Call it in a frame that is already a transition, such as a loading
 * screen. AeronScene_PrepareResources makes them too. Returns 0 if they can't
 * be made. */
int AeronScene_PrepareSixwayEffects(struct AeronScene3D* scene);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_SIXWAY_EFFECT_H */
