#ifndef AERON_SCENE_VOLUME_EFFECT_H
#define AERON_SCENE_VOLUME_EFFECT_H

/*
 * Volume effects: explosions drawn from a simulation's density, temperature
 * and flames, ray-marched every frame.
 *
 * An asset is one pack (NAME.yaml and NAME.volume, written by OpenXWA's
 * effect_bake; the layout is in aeron/scene/volume_pack.h). The pack stays in
 * memory, compressed (about 70 MB for a 100-frame asset). Its coarse levels
 * (2 and coarser), the glow and the tables of every frame stay on the GPU
 * while it is loaded (about 42 MB). The two finest levels are streamed: a
 * worker thread unpacks the frames the explosions will show next, and they're
 * copied into a pool shared by all assets, spread over the display frames
 * before they're due (AeronVolumeEffect_SetStreaming).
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

/* Loads an asset and uploads its resident levels. NULL on failure, with the
 * reason logged. Needs the render device. */
AeronVolumeEffectAsset* AeronVolumeEffect_Load(AeronVfs* vfs, AeronVfsRoot root, const char* yaml_path,
											   const char* volume_path);
void                    AeronVolumeEffect_Release(AeronVolumeEffectAsset* asset);
/* Makes what drawing volume effects needs, for every scene: the shaders and
 * pipelines, and the streaming pool for the assets loaded so far. Call it
 * while loading, after AeronVolumeEffect_Load: otherwise they're made at the
 * first frame that draws an effect, which then takes longer (5 ms on an M4
 * Pro, much more when the shaders aren't in the system's cache yet). Returns
 * 0 if they can't be made, with the reason logged. */
int AeronVolumeEffect_PrepareGpu(void);
/* The stored frames, and how long each is shown, in seconds. */
int   AeronVolumeEffect_FrameCount(const AeronVolumeEffectAsset* asset);
float AeronVolumeEffect_FrameSeconds(const AeronVolumeEffectAsset* asset);
/* The longest side of the box the smoke fills, over all frames, in metres of
 * the simulation: to size an explosion that stands in for something else. */
float AeronVolumeEffect_Extent(const AeronVolumeEffectAsset* asset);

/* The light the explosion gives at `time` (in stored frames), from the light
 * curve its pack measured, in the colour of its fire: the illuminance per
 * channel one scene unit away for an explosion of scale 1 and brightness 1
 * (AeronScene_SetVolumeEffectBrightness). An explosion of scale s and
 * brightness b gives this times s^2 b, as an AeronSceneLight's colour. It's
 * in the units the explosion is drawn in (its fire's radiance times its
 * colour treatment's exposure, without the treatment's curves), so the
 * light matches the fire on screen. `radius`, if given, gets half the
 * longest side of the frame's smoke box, in metres of the simulation: the
 * light's size. Returns 0 when the pack has no light curve. */
int AeronVolumeEffect_Light(const AeronVolumeEffectAsset* asset, float time, float rgb[3], float* radius);

/* The most explosions a scene draws per frame. */
#define AERON_SCENE_MAX_VOLUME_EFFECTS 64

typedef struct AeronSceneVolumeEffectDesc {
	const AeronVolumeEffectAsset* asset;
	/* In stored frames: 3.4 shows frame 3. Frames aren't blended. The frame
	 * after the one shown is unpacked ahead, so an explosion should play
	 * forward at its frame rate; when a frame isn't on the GPU in time, the
	 * explosion keeps showing the one before. */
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
	float smoke_lighting;
	/* Stable over the explosion's life. */
	uint32_t id;
} AeronSceneVolumeEffectDesc;

/* Adds an explosion to the frame being built (after AeronScene_Begin).
 * Returns 0 when the list is full (AERON_SCENE_MAX_VOLUME_EFFECTS) or the
 * description is invalid. */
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

/* Kept until changed. `smoke_lighting` scales these lights too. */
void AeronScene_SetVolumeEffectLighting(struct AeronScene3D* scene, const AeronSceneVolumeEffectLighting* lighting);

/* The march's resolution, as a fraction of the render size along each axis
 * (0.5 by default, at most 1). 0 turns volume effects off. */
void AeronScene_SetVolumeEffectResolution(struct AeronScene3D* scene, float scale);

/* How the explosions trade detail for speed, for every scene.
 * - HIGH (the default): the march always runs at the resolution
 *   AeronScene_SetVolumeEffectResolution sets.
 * - AUTOMATIC: in heavy scenes, the march's pixels grow up to 4 render
 *   pixels wide (with the default resolution, a third or a quarter of the
 *   render's instead of half), so the frames keep up with the display. The
 *   GPU counts the march's work, and the last count predicts the next
 *   frame's: each frame takes the finest resolution whose work fits a
 *   budget. The budget starts at what an M4 Pro can take at 120 Hz, scaled
 *   to the refresh rate, and only falls: when frames come out late while
 *   the explosions are heavy enough to be the likely cause. So a GPU slower
 *   than that can drop a few frames in the session's first heavy scene, and
 *   a faster one lowers the resolution sooner than it would need to. The explosions keep the levels
 *   they have at the set resolution, so they only lose sharpness.
 * - PERFORMANCE: as AUTOMATIC, with half the budget, so the lower
 *   resolutions come sooner. */
typedef enum AeronVolumeEffectQuality {
	AERON_VOLUME_EFFECT_QUALITY_PERFORMANCE = 0,
	AERON_VOLUME_EFFECT_QUALITY_AUTOMATIC,
	AERON_VOLUME_EFFECT_QUALITY_HIGH,
} AeronVolumeEffectQuality;

void                     AeronScene_SetVolumeEffectQuality(AeronVolumeEffectQuality quality);
AeronVolumeEffectQuality AeronScene_VolumeEffectQuality(void);

/* Multiplies how bright the explosions are drawn, their fire and their lit
 * smoke, against the scene (1 by default: an asset's fitted look at an
 * exposure where 1 is shown as 1). Their light (AeronVolumeEffect_Light)
 * scales the same way. Kept until changed. */
void AeronScene_SetVolumeEffectBrightness(struct AeronScene3D* scene, float brightness);

/* How the streamed levels (0 and 1) are kept, for all assets. */
typedef struct AeronVolumeEffectStreaming {
	/* The GPU memory of the pool they're copied into, in MB (0: the default,
	 * 256). It's all made when the first explosion needs it. Changing it
	 * empties the pool. */
	int pool_mb;
	/* 1: each frame an explosion shows is unpacked and copied before it's
	 * drawn, on the render thread, so the picture never depends on timing
	 * (captures, tests). 0 (the default): a worker thread unpacks ahead. */
	int synchronous;
	/* The time between display frames, in seconds, to spread the copies
	 * over (0, the default: measured). For runs that don't draw in real
	 * time, such as benchmarks. */
	float display_seconds;
} AeronVolumeEffectStreaming;

void AeronVolumeEffect_SetStreaming(const AeronVolumeEffectStreaming* streaming);

/* For a debug display. */
typedef struct AeronVolumeEffectStreamingStats {
	/* The pool's atlases (BC4: level 0's density and both levels' flames;
	 * BC5: level 1's density and temperature): rows of slots in use and in
	 * all. */
	int rows_used[2], rows[2];
	/* The index regions: one per frame with a streamed level on the GPU. */
	int regions_used, regions;
	/* Streamed levels on the GPU, and asked for but not there yet. */
	int resident, waiting;
	/* Since the start: levels that didn't fit in the pool (drawn coarser
	 * meanwhile), and explosions shown late (held on the frame before). */
	uint64_t overflows, late;
	/* The last display frame's copies, and since the start. */
	uint32_t copies, copied_bytes;
	uint64_t copied_total;
} AeronVolumeEffectStreamingStats;

void AeronVolumeEffect_GetStreamingStats(AeronVolumeEffectStreamingStats* stats);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_VOLUME_EFFECT_H */
