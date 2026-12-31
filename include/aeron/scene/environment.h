#ifndef AERON_SCENE_ENVIRONMENT_H
#define AERON_SCENE_ENVIRONMENT_H

/*
 * Authored HDR environments.
 *
 * An environment is a named definition in an `environments:` YAML map. It
 * can have these fields:
 *   - `radiance`: a visible sky (radiance cube). It requires
 *     `directional_lights` (use [] for a sky without suns). Each light is
 *     drawn as a sun using its `visual`.
 *   - `diffuse` and `specular`: image-based lighting cubes, each with a
 *     strength. `specular` requires `diffuse`.
 *   - `directional_lights`: up to four analytical lights that replace the
 *     game's lights. Without this field, the game keeps its own lights.
 *   - `ambient_fill`: the least radiance from every direction (default 0).
 *     Where the diffuse cube is dimmer, part of the fill is added.
 *   - `overlay`: a cube with alpha drawn over the sky and the game's sky
 *     billboards, and under everything else. It is a map with `cube`, a BC7
 *     sRGB cube whose colour is premultiplied by alpha, and an optional
 *     `rotation_degrees`. The overlay has its own rotation: a reference's
 *     rotation turns the sky only. It requires `radiance`, does not light
 *     anything, and is scaled by `intensity` like the sky.
 *   - `fog`: fog that hides what is far away (AeronEnvironmentFog). It is a
 *     map with `visibility` in metres, and optional `color`, `sun_glow`,
 *     `clouds`, `start`, `lights`, `above` or `below`, and `up`.
 * Model probes are not part of environments. They are cooked into the
 * model's GLB (see aeron/scene/probe_set.h). Texture paths are stored as written.
 * The game decides which VFS root and prefix they are resolved against.
 *
 * Cube-local directions use the authored cubemap frame: +X right, +Y up,
 * -Z forward. `rotation_degrees` is (yaw, pitch, roll) in that frame,
 * composed as Q = Ry(yaw) * Rx(pitch) * Rz(roll).
 *
 * Definitions are immutable once parsed. Where the `environments:` node
 * lives and how environments are selected belong to the game.
 *
 * The environment library prepares the definitions a game currently needs
 * for the GPU: it loads and shares textures by path, prepares each
 * reference's world-to-cube matrix and world-space lights, publishes a new
 * set only once it is built, and retires textures the new set no longer
 * carries. It opens files only in Prepare and ServiceReload, which are meant
 * for loading screens. All calls are render-thread only.
 */

#include <stdbool.h>
#include <stdint.h>

#include <stddef.h>

#include "aeron/config_file.h"
#include "aeron/render.h"
#include "aeron/vfs.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
	AERON_ENV_MAX_LIGHTS = 4,
	AERON_ENV_MAX_DEFINITIONS = 256,
	AERON_ENV_NAME_MAX = 64,  /* includes the terminator */
	AERON_ENV_PATH_MAX = 256, /* includes the terminator */
};

/* Largest values in physical units: a light's intensity is illuminance in
 * W/m^2 (ten times the sun at the Earth's distance); the sky's intensity,
 * the ambient fill and a sprite's strength scale radiance in W/m^2/sr. */
#define AERON_ENV_MAX_LIGHT_INTENSITY 2000.0f
#define AERON_ENV_MAX_RADIANCE 1000.0f
/* This limits diffuse_strength and specular_strength. */
#define AERON_ENV_MAX_CUBE_STRENGTH 100.0f

typedef enum AeronEnvironmentSunVisual {
	AERON_ENV_SUN_DISC,
	AERON_ENV_SUN_SPRITE,
	AERON_ENV_SUN_PAINTED, /* `visual: none`; not drawn, because the sky image shows it */
	AERON_ENV_SUN_NONE,    /* no `visual`; only allowed in an environment without a sky */
} AeronEnvironmentSunVisual;

typedef struct AeronEnvironmentLightDefinition {
	char name[AERON_ENV_NAME_MAX];
	float direction_cube[3]; /* normalized surface-to-light direction */
	float color_linear[3];
	float intensity;
	float angular_radius_degrees;
	bool primary;
	bool casts_shadows;
	bool lens_flare;
	AeronEnvironmentSunVisual visual;
	float radiance_scale;                 /* disc */
	float glow_radius_degrees;            /* disc; 0 when absent */
	float glow_strength;                  /* disc; 0 when absent */
	char sprite_path[AERON_ENV_PATH_MAX]; /* sprite */
	float angular_size_degrees;           /* sprite */
	float sprite_strength;                /* sprite */
} AeronEnvironmentLightDefinition;

/* The limits of the fog values. */
#define AERON_ENV_FOG_MIN_VISIBILITY 1.0f
#define AERON_ENV_FOG_MAX_VISIBILITY 1000000.0f
#define AERON_ENV_FOG_MAX_SUN_GLOW 16.0f
#define AERON_ENV_FOG_MIN_CLOUD_SIZE 10.0f
#define AERON_ENV_FOG_MAX_CLOUD_SIZE 100000.0f
#define AERON_ENV_FOG_MAX_CLOUD_OPACITY 0.9999f
#define AERON_ENV_FOG_MIN_CLOUD_RANGE 10.0f
#define AERON_ENV_FOG_MAX_CLOUD_RANGE 1000000.0f
#define AERON_ENV_FOG_MAX_DRIFT 1000.0f
#define AERON_ENV_FOG_MAX_TURBULENCE 1000.0f
#define AERON_ENV_FOG_MAX_RISE 1000.0f
#define AERON_ENV_FOG_MAX_START 1000.0f
#define AERON_ENV_FOG_MAX_LIGHTS 100.0f
#define AERON_ENV_FOG_MAX_ALTITUDE 100000000.0
#define AERON_ENV_FOG_MIN_FADE 1.0f
#define AERON_ENV_FOG_MAX_FADE 100000.0f
/* The defaults of the optional fog values. */
#define AERON_ENV_FOG_DEFAULT_START 5.0f
#define AERON_ENV_FOG_DEFAULT_INTENSITY 20.0f
#define AERON_ENV_FOG_DEFAULT_LIGHTS 1.0f
#define AERON_ENV_FOG_DEFAULT_SUN_GLOW 0.03f
#define AERON_ENV_FOG_DEFAULT_OPACITY 0.9f
#define AERON_ENV_FOG_DEFAULT_CLOUD_RANGE 5000.0f
#define AERON_ENV_FOG_DEFAULT_COVERAGE 0.2f
#define AERON_ENV_FOG_DEFAULT_FADE 200.0f
/* Not a key: the distance from the camera over which the point lights
 * start lighting the fog (AeronSceneFogDesc.lights_start). Without it, a
 * bolt fired next to the cockpit lights the fog across the whole screen. */
#define AERON_ENV_FOG_LIGHTS_START_M 30.0f
/* Not a key: how far the fog reaches around the camera
 * (AeronSceneFogDesc.extent), the size of a nebula around the player. With
 * it, `visibility` alone sets how much the fog hides objects and the sky:
 * the sky is seen through all of it, so dense fog hides it completely, and
 * thin fog lets it through. */
#define AERON_ENV_FOG_EXTENT_M 5000.0f
#define AERON_ENV_FOG_DEFAULT_DETAIL 0.3f
/* How the clouds change shape by default. */
#define AERON_ENV_FOG_DEFAULT_TURBULENCE 6.0f
#define AERON_ENV_FOG_DEFAULT_RISE 6.0f

/* The clouds are denser patches on top of the fog. They don't change the
 * fog itself. `size_m` is the width of the large clouds. `opacity` (0 to 1)
 * is how much a cloud `size_m` thick hides. `coverage` (0 to 1) is the
 * fraction of space inside clouds, and `detail` (0 to 1) makes their edges
 * more ragged. Clouds exist up to `range_m` from the camera and fade out
 * over the last 30% of it. They move at `drift_mps`, in metres per second
 * along the world axes. `turbulence_mps` and `rise_mps` change their shapes
 * over time (AeronSceneFogDesc `clouds_turbulence`). With a `turbulence_mps` of
 * 0, the shapes are fixed. Only the fog volume draws the clouds
 * (AeronScene_SetFogQuality). */
typedef struct AeronEnvironmentFogClouds {
	bool enabled;
	float opacity;
	float coverage;
	float range_m;
	float size_m;
	float detail;
	float drift_mps[3];
	float turbulence_mps;
	float rise_mps;
} AeronEnvironmentFogClouds;

typedef enum AeronEnvironmentFogLayerSide {
	AERON_ENV_FOG_LAYER_NONE = 0,
	AERON_ENV_FOG_LAYER_ABOVE,
	AERON_ENV_FOG_LAYER_BELOW,
} AeronEnvironmentFogLayerSide;

/* A layer is a second fog above or below an altitude. It holds the `above`
 * or `below` key of a fog, and its `up`. The fog starts to change at
 * `altitude_m`, and the change takes `fade_m`, upward for `above` and
 * downward for `below`. After that, `visibility_m` (0: no fog),
 * `clouds_coverage` and `clouds_opacity` replace the fog's own values. The
 * other values stay the same. The layer only has clouds when the fog has
 * clouds. Altitudes are measured along `up`, in the world's axes. `up` is
 * never zero, but it may not be a unit vector. */
typedef struct AeronEnvironmentFogLayer {
	AeronEnvironmentFogLayerSide side;
	double altitude_m;
	float fade_m;
	float up[3];
	float visibility_m;
	float clouds_coverage;
	float clouds_opacity;
} AeronEnvironmentFogLayer;

/* The fog has the same density everywhere, unless it has a `layer`. An object
 * at distance d keeps exp(-d * ln(20) / visibility) of its light (5% at the
 * visibility distance), and the fog's colour makes up the rest. The colour is
 * the blurred sky in the same direction when `color_from_sky` is set.
 * Otherwise it is `color_linear`, from 0 to 1, times `intensity`, in W/m^2/sr.
 * `sun_glow` makes the fog brighter toward the key light. The fog reaches
 * AERON_ENV_FOG_EXTENT_M around the camera, and the sky is seen through all of
 * it. `start_m` is a clear space around the camera, so there is no fog inside
 * the cockpit. `lights` scales how much the point lights (lasers, explosions,
 * engines) light the fog: 1 is physically correct, 0 turns it off. `start_m`
 * and `lights` need the fog volume. */
typedef struct AeronEnvironmentFog {
	bool enabled;
	float visibility_m;
	bool color_from_sky; /* requires a specular cube */
	float color_linear[3];
	float intensity;
	float sun_glow;
	AeronEnvironmentFogClouds clouds;
	float start_m;
	float lights;
	AeronEnvironmentFogLayer layer;
} AeronEnvironmentFog;

typedef struct AeronEnvironmentDefinition {
	char name[AERON_ENV_NAME_MAX];
	char radiance_path[AERON_ENV_PATH_MAX]; /* empty: no sky */
	char diffuse_path[AERON_ENV_PATH_MAX];  /* empty: no diffuse cube */
	char specular_path[AERON_ENV_PATH_MAX]; /* empty: no reflections */
	float intensity;                        /* scales the sky, diffuse and specular together */
	float diffuse_strength;                 /* 0 without a diffuse cube */
	float specular_strength;                /* 0 without a specular cube */
	float ambient_fill[3];                  /* linear radiance from every direction */
	float rotation_degrees[3];              /* yaw, pitch, roll; each in [0, 360) */
	char overlay_path[AERON_ENV_PATH_MAX];  /* empty: no overlay */
	float overlay_rotation_degrees[3];      /* as rotation_degrees */
	AeronEnvironmentLightDefinition lights[AERON_ENV_MAX_LIGHTS];
	uint32_t light_count;
	int32_t primary_light_index; /* -1 when none */
	/* True when the environment has `directional_lights`, which is always the
	 * case with a sky. Its lights replace the game's lights, even when the
	 * list is empty. Without the field, the game keeps its own lights. */
	bool has_directional_lights;
	AeronEnvironmentFog fog; /* disabled when the environment has none */
} AeronEnvironmentDefinition;

/* A set of parsed environment definitions, fixed once in use. */
typedef struct AeronEnvironmentDefinitionSet AeronEnvironmentDefinitionSet;

/* Parses an `environments:` map node. On failure returns false, leaves
 * *out_set NULL and fills `error` with the offending node's source path,
 * line and a message. An empty map yields an empty set. */
bool AeronEnvironment_ParseDefinitions(const AeronConfigNode* environments,
									   AeronEnvironmentDefinitionSet** out_set, AeronConfigError* error);
/* Adds the environments of another `environments:` map to `set`, for
 * environments kept in their own files. Names must stay unique across the
 * set. Call it before the set is used: it may move the definitions. On
 * failure the set is unchanged and `error` is filled as above. */
bool AeronEnvironment_AddDefinitions(const AeronConfigNode* environments, AeronEnvironmentDefinitionSet* set,
									 AeronConfigError* error);
void AeronEnvironmentDefinitionSet_Destroy(AeronEnvironmentDefinitionSet* set);

uint32_t AeronEnvironmentDefinitionSet_Count(const AeronEnvironmentDefinitionSet* set);
const AeronEnvironmentDefinition* AeronEnvironmentDefinitionSet_Get(const AeronEnvironmentDefinitionSet* set,
																	uint32_t index);
/* Returns the definition named `name`, or NULL. */
const AeronEnvironmentDefinition* AeronEnvironmentDefinitionSet_Find(const AeronEnvironmentDefinitionSet* set,
																	 const char* name);

/* Parses a `directional_lights` sequence with the environment light schema
 * (also used by tools that take a light list on its own). `owner` names
 * the list in error messages. A light's `visual` is optional here and
 * defaults to AERON_ENV_SUN_NONE. An environment with a sky requires it. */
bool AeronEnvironment_ParseLights(const AeronConfigNode* lights, const char* owner,
								  AeronEnvironmentLightDefinition out[AERON_ENV_MAX_LIGHTS],
								  uint32_t* out_count, int32_t* out_primary, AeronConfigError* error);

/* Parses a `fog` value: a map with `visibility` and the optional `color`
 * ("sky" or [r, g, b], "sky" by default), `sun_glow` (0.03 by default),
 * `clouds` (a map with `size` and the optional
 * `opacity`, `coverage`, `range`, `detail`, `drift`, `turbulence` and `rise`),
 * `start` (5 m by default) and `lights` (1 by default), or `none` for no fog.
 * `turbulence` (6 m/s by default) can be 0 for clouds with fixed shapes, which
 * can't have a `rise` (10 m/s by default).
 * A fog can also have `above` or `below`, but not both. Each is a map with
 * `altitude` and the optional `fade` (200 m by default), `visibility` (a
 * number or "none", "none" by default) and `clouds`. These `clouds` are a map
 * with the optional `coverage` (0 by default) and `opacity` (the fog's by
 * default), and they need the fog's `clouds`. The optional `up` ([0, 0, 1] by
 * default) is the direction that altitudes are measured along. It needs
 * `above` or `below`.
 * `has_specular` says whether the environment has a specular cube, which `color: sky` needs.
 * `owner` names the value in error messages. */
bool AeronEnvironment_ParseFog(const AeronConfigNode* node, const char* owner, bool has_specular,
							   AeronEnvironmentFog* out, AeronConfigError* error);

/* Environment and light names: 1 to 63 characters of lower-case ASCII letters,
 * digits, '.' and '_'. */
bool AeronEnvironment_IsValidName(const char* name);

/* A game's use of an environment: its name, and optional values that
 * replace the environment's own. The rotation lets one environment face
 * different ways in different places while sharing textures. */
typedef struct AeronEnvironmentReference {
	char environment[AERON_ENV_NAME_MAX];
	bool has_rotation;
	float rotation_degrees[3]; /* yaw, pitch, roll; each in [0, 360) */
	bool has_fog;
	AeronEnvironmentFog fog;
} AeronEnvironmentReference;

/* Normalizes degrees into [0, 360). */
float AeronEnvironment_NormalizeDegrees(float degrees);

/* Formats `definition` as an `environments:` document holding its one entry.
 * Returns the full length (excluding the terminator) like snprintf; the
 * output is truncated to `size`. */
size_t AeronEnvironment_FormatDefinitionYaml(const AeronEnvironmentDefinition* definition, char* out,
											 size_t size);

/* ---- environment library --------------------------------------------- */

/* One prepared light, in world space. */
typedef struct AeronEnvironmentLight {
	char name[AERON_ENV_NAME_MAX];
	float direction_world[3]; /* surface-to-light, after rotation */
	float color_linear[3];    /* color_linear * intensity */
	float angular_radius_degrees;
	bool primary;
	bool casts_shadows;
	bool lens_flare;
	AeronEnvironmentSunVisual visual;
	float radiance_scale;       /* disc */
	float glow_radius_degrees;  /* disc */
	float glow_strength;        /* disc */
	float display_max_radiance; /* disc: drawn radiance cap after exposure; 0 = none */
	AeronTexture* sprite;       /* sprite; borrowed from the library */
	float angular_size_degrees; /* sprite */
	float sprite_strength;      /* sprite */
} AeronEnvironmentLight;

/* One prepared reference. Textures are borrowed from the library and stay
 * valid until a later Prepare or ServiceReload publishes a set without them. */
typedef struct AeronPreparedEnvironment {
	const AeronEnvironmentDefinition* definition; /* as parsed */
	/* Effective values: the definition, the reference's rotation and any
	 * debug overrides. Texture paths are those of the definition. */
	AeronEnvironmentDefinition settings;
	AeronTexture* radiance; /* NULL without a sky */
	AeronTexture* diffuse;  /* NULL without a diffuse cube */
	AeronTexture* specular; /* NULL without a specular cube */
	AeronTexture* overlay;  /* NULL without an overlay */
	uint32_t specular_mip_count;
	AeronSampler* sampler;          /* the library's environment sampler */
	float world_to_cube[9];         /* row-major: Q^T * B */
	float overlay_world_to_cube[9]; /* the same with the overlay's rotation */
	AeronEnvironmentLight lights[AERON_ENV_MAX_LIGHTS];
	uint32_t light_count;
	int32_t primary_light_index; /* -1 when none */
} AeronPreparedEnvironment;

typedef struct AeronEnvironmentLibrary AeronEnvironmentLibrary;

typedef struct AeronEnvironmentLibraryDesc {
	/* Borrowed; must outlive the library, or AeronEnvironmentLibrary_SetDefinitions's
	 * next preparation. */
	const AeronEnvironmentDefinitionSet* definitions;
	/* Environment texture paths resolve to `path_prefix` + path under `root`. */
	AeronVfs* vfs;
	AeronVfsRoot root;
	const char* path_prefix; /* may be NULL */
	/* Row-major world-to-cube matrix B for a zero environment rotation. */
	float base_world_to_cube[9];
	/* Largest radiance a sun disc is drawn with, after the scene's exposure
	 * (its lighting is not capped); 0 selects
	 * AERON_ENV_DEFAULT_SUN_MAX_RADIANCE. A physical disc is tens of
	 * thousands of times brighter than the sky, which screen-space bloom
	 * cannot resolve cleanly; the halo comes from the authored glow
	 * instead. */
	float sun_max_radiance;
} AeronEnvironmentLibraryDesc;

#define AERON_ENV_DEFAULT_SUN_MAX_RADIANCE 100.0f

AeronEnvironmentLibrary* AeronEnvironmentLibrary_Create(const AeronEnvironmentLibraryDesc* desc);
/* Destroys the library and every texture it holds. */
void AeronEnvironmentLibrary_Destroy(AeronEnvironmentLibrary* library);

/* Loads and uploads, with `cmd`, every texture the references need, reusing
 * textures the current set holds, then publishes the new set (index i is
 * references[i]) and releases the textures it no longer carries. A reference
 * whose environment is unknown, or whose textures fail to load, upload or are
 * unsupported by the device, is unavailable; the others are usable. Debug
 * overrides carry over to an identical reference whose definition has not
 * changed. Returns false only when
 * the set could not be built at all; the previous set then stays published. */
bool AeronEnvironmentLibrary_Prepare(AeronEnvironmentLibrary* library, AeronCommandBuffer* cmd,
									 const AeronEnvironmentReference* references, uint32_t count);

uint32_t AeronEnvironmentLibrary_ReferenceCount(const AeronEnvironmentLibrary* library);
/* The prepared environment for reference `index`, or NULL when unavailable. */
const AeronPreparedEnvironment* AeronEnvironmentLibrary_Find(const AeronEnvironmentLibrary* library,
															 uint32_t index);
/* Why reference `index` is unavailable, or NULL when it is available. */
const char* AeronEnvironmentLibrary_FailureReason(const AeronEnvironmentLibrary* library, uint32_t index);
/* Clamp-to-edge trilinear sampler for every environment texture. */
AeronSampler* AeronEnvironmentLibrary_Sampler(const AeronEnvironmentLibrary* library);

/* Debug reload: RequestReload marks the current references for reloading
 * from disk; the game calls ServiceReload with a command buffer at its next
 * preparation point. The current set stays published until the reloaded one
 * replaces it. ServiceReload returns true when it ran. */
void AeronEnvironmentLibrary_RequestReload(AeronEnvironmentLibrary* library);
/* Replaces the borrowed definitions, for a game that reads them again on a
 * reload. The next Prepare or ServiceReload resolves references against
 * `definitions`; keep the previous set until that call returns, since the
 * prepared environments point into it until then. */
void AeronEnvironmentLibrary_SetDefinitions(AeronEnvironmentLibrary* library,
											const AeronEnvironmentDefinitionSet* definitions);
bool AeronEnvironmentLibrary_ReloadRequested(const AeronEnvironmentLibrary* library);
bool AeronEnvironmentLibrary_ServiceReload(AeronEnvironmentLibrary* library, AeronCommandBuffer* cmd);

/* The reference the game currently renders with, or -1; shown by the debug
 * tool. */
void AeronEnvironmentLibrary_SetActive(AeronEnvironmentLibrary* library, int32_t index);

/* Registers the `Environment` debug tool for this library when the debug UI
 * is compiled in (otherwise a no-op). `rows`, when set, emits the game's own
 * rows inside the tool window. One library is shown at a time; destroying it
 * detaches the tool. A NULL library adds the window before there is one. */
typedef void (*AeronEnvironmentDebugRowsFn)(void* user);
void AeronEnvironmentLibrary_RegisterDebugTool(AeronEnvironmentLibrary* library,
											   AeronEnvironmentDebugRowsFn rows, void* user);

#ifdef __cplusplus
}
#endif

#endif
