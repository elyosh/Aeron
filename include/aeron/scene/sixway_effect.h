#ifndef AERON_SCENE_SIXWAY_EFFECT_H
#define AERON_SCENE_SIXWAY_EFFECT_H

/*
 * Six-way effects: explosions drawn as sprites that face the camera, lit by
 * the scene.
 *
 * An asset is a six-way flipbook (NAME_sixway.yaml and its six KTX2 texture
 * arrays, written by OpenXWA's volume_bake sixway). Each stored frame is a
 * picture of the explosion seen from one side. For each pixel it holds:
 *   - how the smoke responds to a white light from each of six directions
 *     (right, left, up, down, from the viewer's side, from behind), in grey;
 *   - one colour, which multiplies every response;
 *   - the fire, which the scene's lights don't change;
 *   - the opacity, and where the smoke starts and ends along the view;
 * and each frame has the motion to the next one (its flow). The frames are
 * cropped to their smoke and packed into pages, which stay on the GPU while
 * the asset is loaded.
 *
 * Each frame, the caller adds the sprites to draw. The scene then, after its
 * depth prepass, draws them into an image of the render's size:
 *   - the two stored frames around the moment shown, each moved along the
 *     flow toward that moment, blended;
 *   - lit by the sun, the ambient light of the scene's diffuse environment
 *     and its point lights, each mixing the six responses by where the light
 *     comes from (the squares of its direction's components). Point lights
 *     are taken at the middle of the smoke along each pixel's ray;
 *   - plus the fire, then the asset's colour treatment, as for the volume
 *     effects, faded by the fog in front of the smoke;
 *   - faded where the scene's depth is inside the smoke, which is taken as
 *     even between its start and its end;
 *   - writing the explosion layer, which what is drawn after them reads.
 * The image is blended over the scene after the opaque meshes, where the
 * volume effects are.
 *
 * The lighting settings are the volume effects': AeronScene_SetVolumeEffectSun,
 * AeronScene_SetVolumeEffectLighting (its fitted illuminance, and the
 * strengths of the point lights and the ambient light; not its shadow
 * settings, as the responses are always shadowed) and
 * AeronScene_SetVolumeEffectBrightness. While a view draws volume effects,
 * the explosion layer is theirs: six-way sprites don't add to it.
 */

#include <stdint.h>

#include "aeron/vfs.h"

#ifdef __cplusplus
extern "C" {
#endif

struct AeronScene3D;

typedef struct AeronSixwayEffectAsset AeronSixwayEffectAsset;

/* Loads a six-way flipbook: the YAML file, and its texture arrays from the
 * same folder. Uploads them to the GPU. NULL on failure, with the reason
 * logged. Needs the render device. */
AeronSixwayEffectAsset* AeronSixwayEffect_Load(AeronVfs* vfs, AeronVfsRoot root, const char* yaml_path);
void                    AeronSixwayEffect_Release(AeronSixwayEffectAsset* asset);
/* How long the explosion lasts as it plays, in seconds, to the end of its
 * last frame. */
float AeronSixwayEffect_Duration(const AeronSixwayEffectAsset* asset);
/* The width the pictures cover, and the largest side of the smoke's box over
 * all frames, in metres of the simulation. */
float AeronSixwayEffect_PictureSize(const AeronSixwayEffectAsset* asset);
float AeronSixwayEffect_BoxSize(const AeronSixwayEffectAsset* asset);

/* The light the explosion casts at `time` (in seconds from its start), as
 * AeronVolumeEffect_Light gives it: the illuminance per channel one scene
 * unit away for an explosion of scale 1 and brightness 1, in the colour of
 * its fire and the units the sprite is drawn in. `radius`, if given, gets
 * half the largest side of the frame's smoke box, in metres of the
 * simulation: the light's size. Returns 0 when the asset has no light
 * curve. */
int AeronSixwayEffect_Light(const AeronSixwayEffectAsset* asset, float time, float rgb[3], float* radius);

/* The most six-way sprites a view draws per frame. A scene's list holds this
 * many for each of its views (AERON_MAX_VIEWS). */
#define AERON_SCENE_MAX_SIXWAY_EFFECTS 128

typedef struct AeronSceneSixwayEffectDesc {
	const AeronSixwayEffectAsset* asset;
	/* In seconds from the explosion's start, as it plays. Any value: the
	 * frames around it are blended along their flow. */
	float time;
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
} AeronSceneSixwayEffectDesc;

/* Adds a sprite to the frame being built (after AeronScene_Begin), drawn
 * in the order added, so add them from the farthest to the nearest. Each
 * view draws at most AERON_SCENE_MAX_SIXWAY_EFFECTS of them: past that, the
 * smallest on screen are dropped. Returns 0 when the list is full or the
 * description is invalid. */
int AeronScene_AddSixwayEffect(struct AeronScene3D* scene, const AeronSceneSixwayEffectDesc* desc);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_SIXWAY_EFFECT_H */
