#ifndef AERON_SCENE_CAPTURE_H
#define AERON_SCENE_CAPTURE_H

#include "aeron/aeron.h"
#include "aeron/scene/bloom.h"
#include "aeron/scene/draw_list2d.h"
#include "aeron/scene/lens_flare.h"
#include "aeron/scene/present.h"
#include "aeron/scene/scene3d.h"
#include "aeron/scene/settings.h"
#include "aeron/scene/sprites.h"
#include "aeron/scene/volume_effect.h"
#include "aeron/temporal.h"

#define CAPTURE_MAX_MODELS 16
/* game_scene instances; Scene3D holds up to 32767 (AERON_SCENE_MAX_INSTANCES). */
#define CAPTURE_MAX_INSTANCES 1024
#define CAPTURE_MAX_LIGHTS AERON_SCENE_POINT_LIGHT_CAPACITY

int Capture_Compare(const char* baseline, const char* candidate);

typedef struct CaptureBenchmarkConfig {
	double warmup_seconds, sample_seconds;
	int    samples, min_frames, frames_in_flight;
	/* real_time: each frame starts no sooner than 1 / fps after the one
	 * before, as in the game (for work spread over real time, such as the
	 * explosions' streaming); the timings then measure the pacing */
	int real_time;
} CaptureBenchmarkConfig;

/* game_scene instance roles: a lit ship, the cockpit at the screen_test eye
 * (its own receiver-local shadow, casts none), or the craft's exterior at
 * the same place, hidden and casting only (as in the game's cockpit view). */
enum { CAPTURE_ROLE_SHIP, CAPTURE_ROLE_COCKPIT, CAPTURE_ROLE_EXTERIOR, CAPTURE_ROLE_HANGAR };

/* Highest game_scene instance markings value. */
#define CAPTURE_MAX_MARKINGS 255

typedef struct CaptureInstance {
	int   model, role;
	int   markings;                 /* XWAU markings value (variant index), -1 when not given */
	float position[3], rotation[3]; /* metres, camera axes; yaw/pitch/roll degrees */
	float velocity[3];              /* metres per second, the same axes */
	/* A probes bake folder (bake.json, probes.ktx2, grid.ktx2). The instance
	 * owns these probes instead of its model's. Empty to use the model's own
	 * probes. */
	char probes[1024];
	/* The instance takes its model's emissive light
	 * (AeronSceneMeshInstance.emissive_light); always on for a cockpit. */
	int emissive_light;
} CaptureInstance;

/* A game light: position in metres and intensity (the linear illuminance
 * 1 m away), drawn as the game's physical point lights; a non-zero half
 * axis (metres) makes it a tube along position +- half_axis, as the game's
 * laser streaks, and a non-zero direction (camera axes) makes it one-sided
 * (AeronSceneLight.direction). A non-zero outer cone angle makes a light
 * with a direction a spot light: `cone_degrees` holds its inner and outer
 * half angles in degrees. */
/* game_scene.bolts: `count` bolts of the `models` given (indices into
 * models), drawn as the game draws laser bolts, at random places in the box
 * `center` +- `extent` (metres, camera axes) with random headings. `seed`
 * picks the places; every frame shows the same bolts. `min_width_px` is
 * the scene's AeronScene_SetEmissionMinWidth, and `fade_width_px` and
 * `fade_power` its AeronScene_SetEmissionFade, in render pixels (0, off,
 * by default). */
#define CAPTURE_MAX_BOLTS 8192
#define CAPTURE_MAX_BOLT_MODELS 8

typedef struct CaptureBolts {
	int      models[CAPTURE_MAX_BOLT_MODELS];
	int      model_count;
	int      count;
	float    center[3], extent[3];
	uint32_t seed;
	float    min_width_px;
	float    fade_width_px, fade_power;
} CaptureBolts;

typedef struct CaptureLight {
	float position[3], intensity[3], half_axis[3], direction[3], cone_degrees[2];
} CaptureLight;

/* suns: procedural stars on the sky (AeronSceneBillboardStar), as the game
 * draws backdrop suns. `direction` points toward the sun in camera axes
 * (+X right, +Y down, +Z forward), `color` is the sun's sRGB colour, and the
 * star's quad is `size_degrees` wide. `radiance` is the radiance of a white
 * texel; the core adds `core_brightness` times it. At most one sun has
 * `flare`, which draws the procedural lens flare of `lens_flare`. */
#define CAPTURE_MAX_SUNS 4

typedef struct CaptureSun {
	float direction[3], color[3];
	float size_degrees, radiance, core_brightness;
	int   flare;
} CaptureSun;

/* volume_effects: explosions (aeron/scene/volume_effect.h). Each is a pack,
 * `name`.yaml and `name`.volume in `dir`, shown at stored frame `time`,
 * placed at `position` (camera axes, scene units), turned by `rotation`
 * (a quaternion w, x, y, z, from the volume's axes to the camera's), and
 * `scale` scene units per metre of the simulation. The sun points from the
 * scene toward the sun (camera axes); its colour is relative to the light the
 * look was fitted under. `resolution` is the march's fraction of the render
 * size. `alone` draws the explosions over black, without the fixture's
 * shapes. */
#define CAPTURE_MAX_EXPLOSIONS 2048

typedef struct CaptureExplosion {
	char  dir[1024], name[256];
	float time, position[3], rotation[4], scale, smoke_lighting;
	/* play: the explosion plays from `time` at its pack's rate as the
	 * capture's time goes on, looping */
	int play;
	/* sixway: a six-way flipbook (aeron/scene/sixway_flipbook.h), `name`.yaml in `dir`, instead of a pack:
	 * `time` is in seconds, `scale` scene units per metre of the simulation, and the sprite faces the camera,
	 * turned by `roll` degrees; `rotation` doesn't apply */
	int   sixway;
	float roll;
	/* six-way only: the sprite's look, read from smoke_tint, fire_tint, fire_brightness, opacity, mirror and
	 * fire_ramp */
	AeronSceneSixwaySpriteLook look;
	/* six-way only: `loop: {from_s, to_s, blend_s}`, the stretch that plays over and over (all zero: none).
	 * With a loop, `play` doesn't wrap the time over the duration: the sprite wraps it. */
	AeronSixwayFlipbookLoop loop;
	/* six-way only: drawn as a particle (aeron/scene/particles.h) instead of a six-way sprite */
	int small;
	/* flat: a flat flipbook, the atlas `name`.yaml in `dir` with its pages `name`.ktx2, `name`_p1.ktx2 and so on,
	 * drawn as a particle: `time` is its picture (from 0), played on at 15.625 pictures a second with `play`, over
	 * and over; `scale` scene units per pixel of its pictures; its colour is smoke_tint, its opacity `opacity` */
	int flat;
} CaptureExplosion;

/* volume_effects.lights: point lights for the explosions' tests, in scene
 * units and camera axes. `intensity` is the illuminance 1 unit away; the
 * light is at `position` + `velocity` x the capture time, ends at `range`,
 * and is a tube with `half_axis`. */
#define CAPTURE_MAX_VOLUME_LIGHTS 16

typedef struct CaptureVolumeLight {
	float position[3], velocity[3], intensity[3], half_axis[3], range, radius;
} CaptureVolumeLight;

/* volume_effects.sprites: stand-ins for laser bolts, for the explosions'
 * fade: additive OVERLAY billboards from `from` to `to`, `width` wide, in
 * linear `color` (scene units, camera axes), moving at `velocity`. */
#define CAPTURE_MAX_VOLUME_SPRITES 1024

typedef struct CaptureVolumeSprite {
	float from[3], to[3], velocity[3], color[3], width;
} CaptureVolumeSprite;

typedef struct CaptureVolumeEffects {
	CaptureExplosion explosions[CAPTURE_MAX_EXPLOSIONS];
	int              count;
	float            resolution, sun_direction[3], sun_color[3];
	/* alone: only the explosions, without the fixture's shapes, over `background`, a linear grey (0 by default). Two
	 * captures over different greys give the explosions' colour and alpha: a flipbook's frames. */
	int   alone;
	float background;
	/* streaming: the streamed levels are unpacked ahead on a worker thread,
	 * as in the game, instead of before each frame is drawn (the default,
	 * so the pictures don't depend on timing); and the pool's size in MB
	 * (0: aeron's default) */
	int stream_async, pool_mb;
	CaptureVolumeLight lights[CAPTURE_MAX_VOLUME_LIGHTS];
	int                light_count;
	CaptureVolumeSprite sprites[CAPTURE_MAX_VOLUME_SPRITES];
	int                 sprite_count;
	/* ambient: the radiance of a uniform environment around the scene (0: none) */
	float                          ambient;
	/* fog: a plain fog for the explosions' tests (visibility 0: none), drawn at
	 * fog_quality (0 the formula, 1 to 3 the volume) */
	float fog_visibility, fog_color[3];
	int   fog_quality;
	AeronSceneVolumeEffectLighting lighting;
} CaptureVolumeEffects;

/* lens_flare: the procedural flare's elements and intensity. */
typedef struct CaptureLensFlare {
	AeronSceneLensFlareElement elements[AERON_SCENE_LENS_FLARE_MAX_ELEMENTS];
	uint32_t                   element_count;
	float                      intensity;
} CaptureLensFlare;

/* game_scene: the game's Scene3D features (Scene3D defaults file), lighting
 * and instance roles, in game world units (OPT units). */
typedef struct CaptureGameScene {
	int                      enabled;
	AeronSceneSsaoSettings   ssao;
	AeronSceneShadowSettings shadows;
	float                    sun_direction[3], sun_color[3], ambient;
	/* The cockpit and exterior turn with the panning camera (the craft
	 * turns) instead of staying put (the pilot looks around). */
	int cockpit_follows_camera;
	/* The clustered lights' occupancy view (AeronSceneClusteredLightDesc). */
	int cluster_debug;
	/* game_scene.environment: the folder holding the manifest and the files
	 * its environments name (empty: asset_root), the manifest in it, and the
	 * name of the environment the scene uses (empty for none). */
	char environment_folder[1024];
	char environment_manifest[1024];
	char environment_name[64];
	/* game_scene.environment.sky: draw the environment's sky. Its fog is
	 * always on. */
	int environment_sky;
	/* game_scene.environment.fog_quality (AeronScene_SetFogQuality). */
	int fog_quality;
	/* Scene illuminance per lux of the models' authored lights (candela;
	 * 0 = off), as point_lights.model_light_intensity in the game. */
	float model_light_intensity;
	/* >= 0: the sun is in the probe sets' bake and its shadow removes this
	 * share of the probe light (the game's hangar ceiling light); < 0: off. */
	float key_probe_shadow;
	/* With key_probe_shadow: its shadow takes the probe light from its side
	 * whichever way surfaces face (else only as they face it, N.L). */
	int key_shadow_all_sides;
	/* The instances inside the first probe set's grid occlude its light
	 * (AeronScene_SetProbeOcclusion), in place of the sun's cut. */
	int probe_occlusion;
	/* The first probe set's reflection plane reflects the instances above
	 * it (AeronScene_SetPlanarReflection). */
	int planar_reflection;
	/* FSR temporal upscaling, as the game's temporal_upscaling settings;
	 * benchmarks only (output depends on frame history), without MSAA. */
	AeronTemporalMode temporal_mode;
	float             temporal_sharpness;
	CaptureInstance   instances[CAPTURE_MAX_INSTANCES];
	int               instance_count;
	CaptureBolts      bolts;
	/* The game's small_objects settings, in pixels of a 1080-line view; 0 is
	 * off (AeronScene_SetSmallInstanceCull, AeronScene_SetShadowCasterMinSize). */
	float small_prepass_min_size, small_draw_min_size, small_shadow_min_size;
	/* The game's model_lod.max_error, in pixels of a 1080-line view (0 is
	 * off), and a level to force for comparisons (-1 for none). */
	float lod_max_error;
	int   lod_force;
	int   lod_tint; /* the debug tint by level, in builds with the debug UI */
	/* game_scene.emissive_light.strength (AeronSceneEmissiveLightSettings). */
	float emissive_light_strength;
	/* game_scene.isolate: the PBR term shown alone, as the game's debug
	 * view, in builds with the debug UI; 0 for none. */
	int          isolate;
	CaptureLight lights[CAPTURE_MAX_LIGHTS];
	int          light_count;
} CaptureGameScene;

typedef struct CaptureConfig {
	int width, height, frames, reference_samples, quality;
	/* How many views each frame is rendered into: 1, 2 for a stereo pair or
	 * 3 for a surround setup. Each view is `width` by `height`. */
	int    views;
	double fps, pan_speed, pan_direction, shutter;
	char   output_dir[1024];
	char   asset_root[1024];
	char   models[CAPTURE_MAX_MODELS][1024];
	int    model_count;
	/* Material animation: the effect libraries' directory under asset_root
	 * ("" for none: static materials) and the animation time of frame 0,
	 * which advances with the capture time. */
	char   effect_dir[1024];
	double animation_time;
	/* The fixture's blast_mark. `blast_image` is a surface_effects.yaml image, such
	 * as "blast_mark.1", or "" for none. It is drawn as a PMA overlay square
	 * on the first model's first instance, centred at `center` (model
	 * metres) in the model's XY plane, `size` metres wide. */
	char  blast_image[32];
	float blast_center[3], blast_size;
	/* anim: the material animation state of every instance, each with
	 * seed = its index + anim.seed. */
	int                    anim_enabled;
	AeronSceneMaterialAnim anim;
	int                    bloom_chart, bloom_enabled, bloom_kernel, msaa_samples, tonemap;
	int                    cull_mode, backface_fill;
	float                  bloom_intensity, emissive_scale, exposure_ev100;
	/* agx_highlight: the AgX highlight saturation and its EV ramp, when set. */
	int   agx_highlight;
	float agx_highlight_saturation, agx_highlight_ev_start, agx_highlight_ev_end, agx_highlight_hue;
	/* screen_test: the first model alone, seen from `screen_eye` (model
	 * metres) at yaw/pitch degrees, with test screen inputs. */
	int                    screen_test;
	float                  screen_eye[3], screen_yaw, screen_pitch;
	CaptureBenchmarkConfig benchmark;
	int                    benchmark_mode;
	CaptureSun             suns[CAPTURE_MAX_SUNS];
	int                    sun_count;
	CaptureLensFlare       lens_flare;
	CaptureGameScene       game;
	CaptureVolumeEffects   volume_effects;
	/* The camera's vertical field of view (60 by default). */
	float vertical_fov_degrees;
} CaptureConfig;

typedef struct CaptureMesh {
	AeronSceneMesh* mesh;
	float           center[3], extent;
} CaptureMesh;

struct AeronConfigFile;
struct AeronEnvironmentDefinitionSet;
struct AeronEnvironmentLibrary;
struct AeronProbeSet;

typedef struct Fixture {
	AeronScene3D *scene, *reference_scene;
	AeronVfs*     vfs;
	/* game_scene.environment: the manifest's prepared environments and the
	 * scene environment's reference (-1 for none). `probes` holds each instance's
	 * probes loaded from a bake folder, or NULL when the instance uses its
	 * model's own probes. */
	struct AeronConfigFile*               environment_file;
	struct AeronEnvironmentDefinitionSet* environment_definitions;
	struct AeronEnvironmentLibrary*       environment_library;
	int                                   environment_reference;
	struct AeronProbeSet*                 probes[CAPTURE_MAX_INSTANCES];
	AeronEffectAtlas*                     effect_atlas;
	AeronEffectData*                      effect_data;
	CaptureMesh                           meshes[CAPTURE_MAX_MODELS];
	CaptureConfig                         config;
	AeronRenderTarget*                    chart_rt;
	AeronDrawList2D*                      chart_draws;
	AeronTexture *                        screen_graphics, *screen_text;
	struct AeronVolumeEffectAsset*        explosions[CAPTURE_MAX_EXPLOSIONS];
	/* the six-way flipbooks, for the explosions with sixway */
	const struct AeronSixwayFlipbook* sixways[CAPTURE_MAX_EXPLOSIONS];
	/* the pool of the six-way explosions' flipbooks, each explosion's flipbook there (-1: none), and the small
	 * explosions' particles */
	struct AeronFlipbookPool* pool;
	int                       flipbooks[CAPTURE_MAX_EXPLOSIONS];
	struct AeronParticleRing* particle_ring;
	/* volume_effects.ambient's environment: a white cube, scaled by the ambient */
	AeronTexture* volume_ambient_cube;
	/* white, for volume_effects.sprites */
	AeronTexture* volume_sprite_texture;
	AeronSampler* volume_ambient_sampler;
} Fixture;

typedef struct CaptureBloom {
	AeronSceneBloom*        bloom;
	AeronScenePresentChain* present;
	AeronSampler*           sampler;
	AeronDrawList2D*        draws;
	AeronRenderTarget *     readback_rt, *present_rt;
	int                     width, height;
} CaptureBloom;

int                CaptureConfig_Load(const char* path, CaptureConfig* config);
/* Frees what the PNGs' tonemap uses (Capture_WriteImage). Call it before Aeron_Shutdown. */
void               Capture_ReleasePresent(void);
int                Fixture_Create(Fixture* fixture, const CaptureConfig* config);
void               Fixture_Destroy(Fixture* fixture);
AeronRenderTarget* Fixture_Render(Fixture* fixture, double time, int blur);
/* Renders one frame into the `views` views of the config. It calls `on_view`
 * with each view's scene target, which is only valid during the call: the
 * next view is rendered into the same target. `on_view` returns zero to stop. */
typedef int (*FixtureViewFn)(void* user, int view, AeronRenderTarget* target);
int Fixture_RenderViews(Fixture* fixture, double time, FixtureViewFn on_view, void* user);
/* Renders one view of the `views` views as a frame of its own, with the
 * same camera, to compare with the view that Fixture_RenderViews renders. */
AeronRenderTarget* Fixture_RenderViewAlone(Fixture* fixture, double time, int view);
/* Compares a view rendered with the others (`shared`) with the same view
 * rendered alone, logs the result and writes it to frame_NNN_viewK_metrics. */
int  Capture_CompareView(const CaptureConfig* config, int frame, int view, const float* shared,
						 const float* alone);
int  Capture_Read(AeronRenderTarget* target, int width, int height, uint16_t* staging, float* rgb);
/* Writes linear scene values `rgb` as frame_NNN_`name`: as they are in the PFM, and in the PNG as the game
 * shows them, through the exposure and the tonemap, without bloom. */
int  Capture_Write(const CaptureConfig* config, int frame, const char* name, const float* rgb);
int  Capture_WriteImage(const CaptureConfig* config, int frame, const char* name, int width, int height,
						const float* rgb);
/* Writes an image that has been through the present chain already: linear values from 0 to 1. */
int  Capture_WritePresented(const CaptureConfig* config, int frame, const char* name, const float* rgb);
int  Capture_Report(const CaptureConfig* config, int frame, const float* actual, const float* reference);
int  Capture_SaveConfig(const CaptureConfig* config);
int  Capture_Run(Fixture* fixture);
int  CaptureBloom_Create(CaptureBloom* bloom, const CaptureConfig* config, int readback);
void CaptureBloom_Destroy(CaptureBloom* bloom);
int  CaptureBloom_Render(CaptureBloom* bloom, const CaptureConfig* config, AeronRenderTarget* source);
int  CaptureBloom_Report(const CaptureConfig* config, int frame, const float* source, const float* bloom,
						 int bloom_width, int bloom_height);
int  BloomChart_Create(Fixture* fixture);
const char* BloomChart_Label(int index);

/* Record variants borrow cmd; the caller submits or cancels it. */
AeronRenderTarget* Fixture_Record(Fixture* fixture, double time, int blur, AeronCommandBuffer* cmd);
AeronRenderTarget* BloomChart_Record(Fixture* fixture, AeronCommandBuffer* cmd);
int CaptureBloom_Record(CaptureBloom* bloom, const CaptureConfig* config, AeronRenderTarget* source,
						AeronCommandBuffer* cmd);
int Capture_Benchmark(Fixture* fixture);

#endif
