#ifndef AERON_SCENE_VOLUME_EFFECT_H
#define AERON_SCENE_VOLUME_EFFECT_H

/*
 * Volume effects: explosions drawn from a simulation's density, temperature
 * and flames, ray-marched every frame.
 *
 * An asset is one pack (NAME.yaml and NAME.volume, written by OpenXWA's
 * volume_bake; the layout is in aeron/scene/volume_pack.h). All its frames
 * stay on the GPU while it is loaded: about 300 MB for a 100-frame asset.
 *
 * Each frame, the caller adds the explosions to draw. The scene then:
 *   - fills each explosion's light grid, laid out along the sun: the optical
 *     depth toward the sun, and the fire's glow, the point lights and the
 *     ambient light on the smoke (a compute pass);
 *   - marches every explosion at a reduced resolution, after the depth
 *     prepass, each ray stopping at the scene's depth, with its asset's
 *     colour treatment (its brightness and saturation curves), faded by
 *     the fog in front of it;
 *   - blends the result over the scene after the opaque meshes.
 * The scene runs its depth prepass on frames with volume effects.
 */

#include <stdint.h>

#include "aeron/vfs.h"

#ifdef __cplusplus
extern "C" {
#endif

struct AeronScene3D;

typedef struct AeronVolumeEffectAsset AeronVolumeEffectAsset;

/* Loads an asset and uploads all its frames. NULL on failure, with the
 * reason logged. Needs the render device. */
AeronVolumeEffectAsset* AeronVolumeEffect_Load(AeronVfs* vfs, AeronVfsRoot root, const char* yaml_path,
											   const char* volume_path);
void                    AeronVolumeEffect_Release(AeronVolumeEffectAsset* asset);
/* The stored frames, and how long each is shown, in seconds. */
int   AeronVolumeEffect_FrameCount(const AeronVolumeEffectAsset* asset);
float AeronVolumeEffect_FrameSeconds(const AeronVolumeEffectAsset* asset);

typedef struct AeronSceneVolumeEffectDesc {
	const AeronVolumeEffectAsset* asset;
	/* In stored frames: 3.4 shows frame 3. Frames aren't blended. */
	float time;
	/* Where the simulation's origin goes, in scene units. */
	float position[3];
	/* Volume to scene, a unit quaternion (w, x, y, z). The volume's axes are
	 * the simulation's grid axes. */
	float rotation[4];
	/* Scene units per metre of the simulation. */
	float scale;
	/* Multiplies the light on the smoke: the sun's, the point lights' and
	 * the ambient light (1: as fitted). */
	float smoke_brightness;
	/* Stable over the explosion's life. */
	uint32_t id;
} AeronSceneVolumeEffectDesc;

/* Adds an explosion to the frame being built (after AeronScene_Begin).
 * Returns 0 when the list is full or the description is invalid. */
int AeronScene_AddVolumeEffect(struct AeronScene3D* scene, const AeronSceneVolumeEffectDesc* desc);

/* The sun that lights the volume effects: `to_sun` points from the scene
 * toward the sun, in world space; `color` is its light relative to the
 * light the asset was fitted under (1, 1, 1: as fitted). Kept until changed.
 * A zero colour leaves only the fire. */
void AeronScene_SetVolumeEffectSun(struct AeronScene3D* scene, const float to_sun[3], const float color[3]);

/* How the scene's point lights and its environment light the smoke of the
 * volume effects. Both are added in the light grids, where there is smoke,
 * times its albedo, and the smoke scatters them equally in every direction.
 * Each explosion takes up to 16 point lights, those giving the most light
 * at its centre. It skips a light placed exactly at its position (within
 * 0.01% of its size): put the explosion's own light there. That light is
 * for ships; the fire's glow already lights the smoke. */
typedef struct AeronSceneVolumeEffectLighting {
	/* The illuminance, in the scene's units, of the light the assets were
	 * fitted under. It turns the scene's lights into the assets' units: a
	 * light giving this illuminance lights the smoke as the fitted sun does,
	 * shadows aside. Default 1. */
	float fitted_illuminance;
	/* Scales the point lights on the smoke: 1 as physically correct (the
	 * default), 0 turns them off. */
	float point_lights;
	/* Scales the light of the scene's diffuse environment on the smoke
	 * (AeronScene_SetPbrEnvironment, with its diffuse strength): 1 as
	 * physically correct (the default), 0 turns it off. */
	float ambient;
	/* The smoke between a point of the explosion and each point light dims
	 * the light, sampled at this many points (0, the default: no shadows; at
	 * most 16).
	 * How much gets through is computed on a grid half as fine as the light
	 * grid, so the shadows are a little softer. */
	int shadow_steps;
	/* With shadows, how many lights get them per explosion: the ones giving
	 * the most light at its centre. The others light it without shadows.
	 * Default 4; each costs about as much as the others together. */
	int shadowed_lights;
	/* Point lights are skipped where their illuminance falls under this
	 * share of fitted_illuminance, after point_lights' scale, and an
	 * explosion doesn't take a light that is that weak everywhere in it.
	 * Default 0.01; 0 keeps them up to their range. */
	float weak_light;
} AeronSceneVolumeEffectLighting;

/* Kept until changed. `smoke_brightness` scales these lights too. */
void AeronScene_SetVolumeEffectLighting(struct AeronScene3D* scene, const AeronSceneVolumeEffectLighting* lighting);

/* The march's resolution, as a fraction of the render size along each axis
 * (0.5 by default, at most 1). 0 turns volume effects off. */
void AeronScene_SetVolumeEffectResolution(struct AeronScene3D* scene, float scale);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_VOLUME_EFFECT_H */
