#ifndef AERON_ASSET_FLIGHT_MODEL_H
#define AERON_ASSET_FLIGHT_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aeron/asset/flight_emissive_light.h"
#include "aeron/asset/flight_tags.h"
#include "aeron/collision/face_bvh.h"
#include "aeron/scene/gltf_mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AERON_FLIGHT_MODEL_EXTENSION "AERON_flight_model"
/* Extension added by aeron_gltf_cook. It holds the simulation, render and
 * probe and emissive light data and the texture atlas pages. See
 * tools/extensions/AERON_flight_model_cooked. */
#define AERON_FLIGHT_MODEL_COOKED_EXTENSION "AERON_flight_model_cooked"

typedef struct AeronFlightVec3 {
	float x;
	float y;
	float z;
} AeronFlightVec3;

typedef struct AeronFlightBounds {
	AeronFlightVec3 min;
	AeronFlightVec3 max;
} AeronFlightBounds;

typedef struct AeronFlightFace {
	uint32_t indices[3];
	AeronFlightVec3 normal;
} AeronFlightFace;

typedef struct AeronFlightTopology {
	uint32_t position_count;
	AeronFlightVec3* positions;
	uint32_t face_count;
	AeronFlightFace* faces;
} AeronFlightTopology;

typedef struct AeronFlightRotation {
	AeronFlightVec3 pivot;
	AeronFlightVec3 rotation_axis;
	AeronFlightVec3 direction_axis;
	AeronFlightVec3 up_axis;
} AeronFlightRotation;

typedef struct AeronFlightHardpoint {
	int32_t type;
	AeronFlightVec3 position;
	/* The vertical field of view of the hardpoint's perspective camera, in
	   radians, or 0 when it has no camera. */
	float vertical_fov;
} AeronFlightHardpoint;

typedef struct AeronFlightEngineGlow {
	AeronFlightVec3 position;
	AeronFlightVec3 look;
	AeronFlightVec3 up;
	AeronFlightVec3 right;
	AeronFlightVec3 dimensions;
	float core_rgba[4];
	float outer_rgba[4];
	uint32_t component_index;
	bool enabled;
} AeronFlightEngineGlow;

typedef enum AeronFlightLightShape {
	AERON_FLIGHT_LIGHT_POINT = 0,
	AERON_FLIGHT_LIGHT_TUBE,
	AERON_FLIGHT_LIGHT_PANEL,
} AeronFlightLightShape;

/* Sphere radius of a point light, and thickness of a tube, without an
 * authored radius (metres). */
#define AERON_FLIGHT_LIGHT_DEFAULT_RADIUS 0.1f

/* A light on a "light" node under a component: the node's KHR_lights_punctual
 * point or spot light gives its linear colour, its intensity in candela and
 * its range (metres; 0 when the glTF light has none), the node's
 * AERON_flight_model object its shape. A spot light is a point. Model
 * space, metres:
 *   - `position`: the centre;
 *   - `half_x`: a tube's half axis, or a panel's half extent along its first
 *     size; zero for a point;
 *   - `half_y`: a panel's half extent along its second size; zero otherwise;
 *   - `direction`: the unit emitting direction of a one-sided tube, a
 *     panel or a spot light; zero for a light emitting all around;
 *   - `source_radius`: a point's sphere radius or a tube's thickness; zero
 *     for a panel;
 *   - `spot_inner_angle`, `spot_outer_angle`: a spot light's cone, half
 *     angles from `direction` in radians, with 0 <= inner < outer <= pi/2.
 *     The light is full inside the inner angle and ends at the outer one.
 *     Both are zero for other lights.
 * A one-sided light's intensity is the intensity straight ahead, and a spot
 * light's the intensity inside its inner angle; a tube emits the total of
 * a point light of its intensity.
 *
 * A light with `has_variants` shines only while the model shows one of the
 * variants of `variant_mask`: bit v (word v / 32) for KHR_materials_variants
 * variant v, bit AERON_FLIGHT_LIGHT_OWN_MATERIALS for the model's own
 * materials. Without it, the light shines with every variant.
 *
 * `tag_groups` is the mask of the model's tag groups (AeronFlightTagGroups,
 * in the model's render data) that the light's `tags` name. */
#define AERON_FLIGHT_LIGHT_VARIANT_WORDS 8
#define AERON_FLIGHT_LIGHT_OWN_MATERIALS 255u

typedef struct AeronFlightLight {
	AeronFlightVec3 position;
	float color[3];
	float intensity;
	float range;
	uint32_t component_index;
	AeronFlightLightShape shape;
	AeronFlightVec3 half_x;
	AeronFlightVec3 half_y;
	AeronFlightVec3 direction;
	float source_radius;
	float spot_inner_angle;
	float spot_outer_angle;
	/* Baked into the model's probes: the game leaves the light out
	 * while the model's probes light the scene. */
	bool baked;
	bool has_variants;
	uint32_t variant_mask[AERON_FLIGHT_LIGHT_VARIANT_WORDS];
	uint32_t tag_groups;
} AeronFlightLight;

/* A control: a hinge that the game moves, such as a cockpit stick or lever.
 * Its mesh (it may have none) is drawn with mesh-table row
 * `component_count + its index`, in the order of
 * Aeron_GltfControlNodes. At value v, a rotating control turns its mesh
 * and its child controls by v * `angle` radians about `axis` (a unit vector)
 * through `pivot`; a sliding control moves them by v * `axis` (metres). Its
 * row is its parent's row times that motion, so it moves with its component
 * and its parent control. Model space, Aeron axes. `parent_row` is the
 * component's index or the parent control's row, and `component` the
 * component it belongs to. The game picks the value from the control's
 * `tags`; a control whose tags it doesn't drive stays at rest (value 0). */
#define AERON_FLIGHT_CONTROL_MAX_TAGS 4

typedef struct AeronFlightControl {
	uint32_t parent_row;
	uint32_t component;
	bool slides;
	AeronFlightVec3 pivot;
	AeronFlightVec3 axis;
	float angle;
	uint32_t tag_count;
	AeronFlightTag tags[AERON_FLIGHT_CONTROL_MAX_TAGS];
	/* Bounds of its mesh at rest; zero without a mesh. */
	bool has_bounds;
	AeronFlightBounds bounds;
} AeronFlightControl;

/* Game-defined articulation: component `component` turns about its
 * `rotation` hinge, in a group the game drives. `component` indexes the
 * game's per-component state (0..254), so it may name a component of another
 * model the game draws with the same state, such as a cockpit. `group` and
 * `behavior` follow the tag syntax; `behavior` is empty when absent. The file
 * has `angleDegrees`, `speedDegrees` and `speedBackDegrees` in degrees, and
 * the loader rounds them to the game's steps. `angle` is in 1/256 turn, and
 * `speed` and `speed_back` are in 1/256 turn per game step. */
typedef struct AeronFlightArticulation {
	char group[AERON_FLIGHT_TAG_MAX];
	char behavior[AERON_FLIGHT_TAG_MAX];
	uint8_t component;
	int16_t angle;
	uint8_t speed;
	uint8_t speed_back;
} AeronFlightArticulation;

/* Game-defined model articulation setting: a name with the tag syntax and an
 * integer value. */
typedef struct AeronFlightArticulationSetting {
	char name[AERON_FLIGHT_TAG_MAX];
	int32_t value;
} AeronFlightArticulationSetting;

/* Game-defined named set of component ordinals (0..254). Like an
 * articulation's component, a member may be past this model's components:
 * it indexes the game's per-component state, which the game may also draw
 * another model with. `name` follows the tag syntax. */
typedef struct AeronFlightComponentSet {
	char name[AERON_FLIGHT_TAG_MAX];
	uint32_t members[8]; /* bit n % 32 of word n / 32: component n */
} AeronFlightComponentSet;

/* A model can have several ship lights, each baked without the components in
 * `hidden` (flight_light_look.h). `block` is the emissive light block as the
 * file has it, because AeronScene_MeshCreateEx only unpacks the ones that it
 * loads. It is NULL in the first look, whose light is the model's
 * emissive_light. */
typedef struct AeronFlightLightLook {
	uint32_t hidden[8]; /* see AeronFlightComponentSet.members */
	uint8_t* block;
	size_t block_size;
} AeronFlightLightLook;

typedef struct AeronFlightComponent {
	int32_t mesh_type;        /* an index in AERON_FLIGHT_MESH_TYPES */
	uint32_t explosion_flags; /* bits of AERON_FLIGHT_EXPLOSION_FLAGS */
	int32_t target_id;
	AeronFlightVec3 target;
	bool has_descriptor;
	AeronFlightVec3 descriptor_span;
	AeronFlightVec3 descriptor_center;
	AeronFlightBounds descriptor_bounds;
	bool has_rotation;
	AeronFlightRotation rotation;
	/* Simulation topology: the collision child's mesh when has_collision is
	 * set, otherwise the component's render mesh. */
	bool has_collision;
	AeronFlightTopology topology;
	/* Render-mesh bounds; the model bounds are their union with the
	 * controls' bounds. They remain independent from the authored descriptor
	 * and from a collision child. */
	AeronFlightBounds bounds;
	uint32_t hardpoint_count;
	AeronFlightHardpoint* hardpoints;
	uint32_t first_engine_glow;
	uint32_t engine_glow_count;
	uint32_t tag_count;
	AeronFlightTag* tags;
	/* Cooked simulation data (`simulationData`): an owned copy of its buffer
	 * view, verified against the topology by its consumer. */
	bool has_simulation_data;
	uint8_t* simulation_data;
	size_t simulation_data_size;
	uint64_t simulation_topology_hash;
} AeronFlightComponent;

/* ---- probes -------------------------------------------------------------
 *
 * Baked environment probes of a model, stored in `probeData` on the model
 * root. They are reflection probes (a cube array, probe k in layer k) and an
 * irradiance grid, in the model frame (aeron axes), in metres. The probe
 * bake uses the same layout for its job input and its output (bake.json),
 * as JSON with the fields of `probeData`. See
 * tools/extensions/AERON_flight_model_cooked. */

#define AERON_FLIGHT_MAX_PROBES 42    /* 6 array layers per cube, 256 array layers at most */
#define AERON_FLIGHT_PROBE_GRID_MIN 2 /* grid points per axis */
#define AERON_FLIGHT_PROBE_GRID_MAX 64
#define AERON_FLIGHT_KEY_LIGHT_SHADOW 0.7f

typedef enum AeronFlightProbeShape {
	AERON_FLIGHT_PROBE_BOX,
	AERON_FLIGHT_PROBE_ELLIPSOID,
} AeronFlightProbeShape;

/* A reflection probe. `center` is the point where the cube was captured and
 * the centre of the influence volume. `size` is the full extent of the
 * influence volume (the axes for an ellipsoid). The probe weight falls from
 * 1 to 0 over the outer `falloff` fraction of the influence volume.
 * Reflections are projected onto the parallax volume around
 * `parallax_center`. Several probes in a room can use the room's box as
 * their parallax volume. */
typedef struct AeronFlightProbe {
	float center[3];
	float size[3];
	AeronFlightProbeShape shape;
	float falloff; /* (0, 1] */
	float parallax_center[3];
	float parallax_size[3];
	AeronFlightProbeShape parallax_shape;
} AeronFlightProbe;

/* A probe layout's intensity can't be higher than this. */
#define AERON_FLIGHT_PROBE_MAX_INTENSITY 64.0f

typedef struct AeronFlightProbeLayout {
	/* Scales all probe light, 0 to AERON_FLIGHT_PROBE_MAX_INTENSITY. This and
	 * the two strengths default to 1. */
	float intensity;
	float diffuse_strength;
	float specular_strength;
	/* Irradiance grid: an axis-aligned box with grid_resolution points per
	 * axis. Points are placed like in Blender's volume probe: point i is at
	 * (i + 1) / (resolution + 1) of the box. */
	float grid_center[3];
	float grid_size[3];
	uint32_t grid_resolution[3];
	AeronFlightProbe probes[AERON_FLIGHT_MAX_PROBES];
	uint32_t probe_count; /* 1 to AERON_FLIGHT_MAX_PROBES */
	/* Fraction of the probe light (0-1) that the key light's shadow removes,
	 * used when the bake includes the scene's key light (for example a
	 * hangar ceiling light). */
	float key_light_shadow;
} AeronFlightProbeLayout;

/* A probe layout with owned copies of its two KTX2 images: the cube array
 * (BC6H or RGBA16F) and the grid (RGBA16F). In the grid image, direction f
 * of point (x, y, z) is at column 6 x + f and row y + ry z, with f in the
 * order +x, -x, +y, -y, +z, -z and ry the grid resolution along y. */
typedef struct AeronFlightProbes {
	AeronFlightProbeLayout layout;
	uint8_t* cubes;
	size_t cubes_size;
	uint8_t* grid;
	size_t grid_size;
} AeronFlightProbes;

/* Parses a probe layout from the text of a JSON object. Unknown fields are
 * ignored. On failure, returns false and writes the reason to `error`. */
bool Aeron_FlightProbeLayoutParse(const char* json, size_t size, AeronFlightProbeLayout* out, char* error,
								  size_t error_size);
/* Writes a layout as a JSON object. Returns the full length, like snprintf. */
size_t Aeron_FlightProbeLayoutFormat(const AeronFlightProbeLayout* layout, char* out, size_t size);
/* Builds probes from layout JSON text and the two KTX2 images, which are
 * copied. Checks that the images match the layout's probes and grid. */
bool Aeron_FlightProbesBuild(const char* layout_json, size_t layout_size, const uint8_t* cubes,
							 size_t cubes_size, const uint8_t* grid, size_t grid_size, AeronFlightProbes* out,
							 char* error, size_t error_size);
void Aeron_FlightProbesFree(AeronFlightProbes* probes);

/* Describes a reflective floor, such as a hangar floor (`reflectionPlane` on
 * the model root). The floor is a horizontal rectangle that faces up. Its
 * centre and its size along x and y are in metres, in the model frame, like
 * the probes. The model's upward-facing surfaces within `distance` of the
 * rectangle reflect the model and the objects inside the model's probe grid.
 * The game only draws this reflection for a model with probes. */
typedef struct AeronFlightReflectionPlane {
	float center[3];
	float size[2];
	float distance;
} AeronFlightReflectionPlane;

typedef struct AeronFlightModel {
	AeronGltfModel render;
	uint32_t component_count;
	AeronFlightComponent* components;
	uint32_t engine_glow_count;
	AeronFlightEngineGlow* engine_glows;
	uint32_t light_count;
	AeronFlightLight* lights;
	/* At most AERON_MAX_MESH_COMPONENTS - component_count. */
	uint32_t control_count;
	AeronFlightControl* controls;
	AeronFlightBounds bounds;
	float max_extent;
	int32_t bridge_component;
	uint32_t articulation_count;
	AeronFlightArticulation* articulations;
	uint32_t articulation_setting_count;
	AeronFlightArticulationSetting* articulation_settings;
	uint32_t component_set_count;
	AeronFlightComponentSet* component_sets;
	bool has_reflection_plane;
	AeronFlightReflectionPlane reflection_plane;
	/* Cooked render data (`renderData` on the model root): an owned copy of
	 * its buffer view, verified against the merged render arrays. */
	bool has_render_data;
	uint8_t* render_data;
	size_t render_data_size;
	uint64_t render_mesh_hash;
	/* Cooked levels of detail (`lodData` on the model root): an owned copy
	 * of its buffer view, which the builds that include render data turn
	 * into render.lods. Its layout is in
	 * tools/extensions/AERON_flight_model_cooked/README.md. Its meshHash is
	 * the same as renderData's. */
	bool has_lod_data;
	uint8_t* lod_data;
	size_t lod_data_size;
	uint64_t lod_mesh_hash;
	/* Box-only BVH over the merged render triangles (renderer frame, metres),
	 * filled by the render-including builds: cooked when renderData is
	 * present, otherwise built at load. NULL for semantic-only builds. Freed
	 * with the render data. */
	AeronFaceBvh* render_bvh;
	/* Cooked probes from `probeData` on the model root, or NULL. Set by the
	 * builds that include render data and freed with the render data. */
	AeronFlightProbes* probes;
	/* The cooked emissive light (`emissiveLightData` on the model root), or
	 * NULL. Set by the builds that include render data and freed with the
	 * render data. A block that doesn't fit the model or is malformed is
	 * dropped with a message, and the model loads without it. */
	AeronFlightEmissiveLight* emissive_light;
	/* When the model has several ship lights (`shipLightLooks` on the model
	 * root), this lists them. Otherwise the count is 0. The first one is the
	 * default, and its light is emissive_light. They are freed with the
	 * render data. */
	uint32_t light_look_count;
	AeronFlightLightLook* light_looks;
} AeronFlightModel;

bool Aeron_FlightModelBuildData(const struct cgltf_data* data, const char* source_label,
								AeronFlightModel* out);

bool Aeron_FlightModelBuildMemory(const void* bytes, size_t size, const char* source_label,
								  AeronFlightModel* out);

/* Builds only the simulation-facing data (components, topology, hardpoints,
 * engine glows, bounds); `render` stays zeroed. Free with
 * Aeron_FlightModelFreeSemantics. */
bool Aeron_FlightModelBuildSemanticsMemory(const void* bytes, size_t size, const char* source_label,
										   AeronFlightModel* out);

/* Reads the bounds of a model from the JSON chunk of its GLB alone, without
 * its binary chunk: the union of its components' descriptor bounds (`bounds`
 * of AeronFlightComponent's `descriptor_bounds`), in metres in the Aeron
 * frame. Returns false when the JSON isn't a flight model, or when a
 * component has no descriptor geometry: its bounds then come from its mesh,
 * which needs the binary chunk. */
bool Aeron_FlightModelReadDescriptorBounds(const void* json, size_t size, AeronFlightBounds* out);

/* Makes the levels of detail for drawing `render` with the ship light
 * `light`: the light's own levels, then the model's levels that add vertices.
 * The model's other levels are left out, because they can't read a lightmap.
 * *out is a copy of *render with these levels. The caller frees
 * out->lod_indices, and the other arrays still belong to `render`. Returns
 * false when out of memory. */
bool Aeron_FlightModelLightLevels(const AeronGltfModel* render, const AeronFlightEmissiveLight* light,
								  AeronGltfModel* out);

void Aeron_FlightModelReleaseRenderData(AeronFlightModel* model);
/* Frees the data only simulation consumers read: each component's topology,
 * hardpoints, tags and cooked simulation data, the model's articulations,
 * articulation settings and component sets, and the cooked render data.
 * What AeronScene_MeshCreate reads stays: render data, render BVH,
 * component mesh types, rotations and bounds, engine glows, lights, controls
 * and model bounds.
 * For a game that builds its simulation data first and then hands the
 * model to its renderer. */
void Aeron_FlightModelReleaseSimulationData(AeronFlightModel* model);
void Aeron_FlightModelFree(AeronFlightModel* model);
/* Frees the simulation-facing data only; `render` is left untouched. */
void Aeron_FlightModelFreeSemantics(AeronFlightModel* model);

/* Returns how many components carry `tag`. Games that bind a tag to one
 * component check for exactly one. */
uint32_t Aeron_FlightModelCountTag(const AeronFlightModel* model, const char* tag);

#ifdef __cplusplus
}
#endif

#endif
