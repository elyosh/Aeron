#ifndef AERON_SCENE_SCENE_MESH_H
#define AERON_SCENE_SCENE_MESH_H

/*
 * AeronSceneMesh — GPU-resident model for AeronScene3D.
 *
 * Uploads an AeronFlightModel render payload into scene-side
 * GPU resources: one merged VBO/IBO in the fixed AeronGltfVertex
 * layout, the four channel atlases, the per-material storage
 * payload the "pbr" material class consumes, the per-primitive variant
 * table, per-component articulation, and bounds.
 */

#include <stdbool.h>
#include <stdint.h>

#include "aeron/asset/flight_model.h"
#include "aeron/render.h"
#include "aeron/scene/effect_atlas.h"
#include "aeron/scene/mesh_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Per-material entry the PBR fragment shader reads through per-mesh storage.
 * Mirrors HLSL packing (each line = one 16-byte slot). Sub-rect with
 * `zw == 0` means "channel absent for this material" — FS falls back
 * to the matching factor. */
typedef struct AeronPbrMaterialEntry {
	float base_rect[4];         /* atlas base_color sub-rect */
	float normal_rect[4];       /* atlas normal sub-rect */
	float mr_rect[4];           /* atlas metallic-rough sub-rect */
	float emissive_rect[4];     /* atlas emissive sub-rect */
	float base_color_factor[4]; /* RGBA factor */
	float emissive_factor[4];   /* (RGB, emissive_strength) packed */
	float metal_rough[4];       /* (metallic, roughness, alpha_cutoff, transmission) */
	float specular[4];          /* KHR_materials_specular (color.rgb, factor) */
	uint32_t atlas[4];          /* per channel (base, normal, MR, emissive):
								 * bits 0-11 atlas page, 12-15 max mip level */
	uint32_t flags;             /* bit 0=has_normal, 1=has_MR, 2=has_emissive,
								 * 3=alpha_blend (FS alpha = tex.a * factor.a),
								 * 4=legacy sRGB/SRCALPHA emissive mode,
								 * 5=alpha_mask */
	uint32_t screen_first;      /* screen rectangles (AeronPbrScreenRect) */
	uint32_t screen_count;
	uint32_t screen_flags; /* AERON_GLTF_SCREEN_* */
	uint32_t anim[4];      /* x: first detail layer record | layer count << 16;
							*    0 without
							* y: first flipbook record | flipbook count << 16
							*    (material_anim_layout.hlsli); 0 without
							* z: first damage alternative record |
							*    alternative count << 16; 0 without
							* w: energy mask (bits 0-2) | damage choice << 8 |
							*    placement << 20 */
} AeronPbrMaterialEntry;   /* 176 B */

/* Shader record of one screen rectangle (AeronGltfScreenRect): float4 and
 * uint4 members only, so the layout is the same on every backend. */
typedef struct AeronPbrScreenRect {
	float dst[4];       /* u0, v0, u1, v1 */
	float bg_gain[4];   /* background RGB, content gain */
	float highlight[4]; /* background RGB while the reticle is highlighted */
	float lock[4];      /* background RGB while a warhead lock is solid */
	float bar[4];       /* fill-bar RGB */
	uint32_t info[4];   /* layers, source, _, _ */
} AeronPbrScreenRect;   /* 96 B */

/* Compact retained geometry for receiver-local effects such as decals.
 * It deliberately omits material data and tangents: projection only needs
 * positions, normals, component identity, and triangle connectivity. */
typedef struct AeronSceneMeshCpuVertex {
	float pos[3];
	float normal[3];
	float component;
} AeronSceneMeshCpuVertex;

/* What the picking reads of a material. */
typedef struct AeronSceneMeshPickMaterial {
	uint32_t button_first; /* in AeronSceneMesh.buttons */
	uint32_t button_count;
	uint32_t tag_groups;
	/* The material blends and has no buttons, such as glass or a hologram:
	 * a ray goes through it. */
	uint8_t see_through;
} AeronSceneMeshPickMaterial;

/* The variant indices whose lights a mesh tells apart. */
#define AERON_SCENE_MESH_LIGHT_VARIANT_INDICES 256u
#define AERON_SCENE_MESH_LIGHT_VARIANT_WORDS (AERON_SCENE_MESH_LIGHT_VARIANT_INDICES / 32u)

typedef struct AeronSceneMesh {
	/* Merged AeronGltfVertex stream, then the levels' added vertices, then
	 * the copies made for the emissive light's UVs (AeronEmissiveLightSet). */
	AeronBuffer* vbo;
	AeronBuffer* ibo; /* uint32 indices, which point at those copies where needed */
	/* The opaque range's triangles for the shadow pass, which only reads a
	 * vertex's position, component and primitive: each corner uses the first
	 * vertex with the same three, so that vertices split by normals or UVs
	 * are shaded once, and the triangles are in vertex cache order.
	 * opaque_index_count indices from 0. NULL if it couldn't be built: the
	 * shadow pass then draws from ibo. */
	AeronBuffer* shadow_ibo;
	uint32_t vertex_count;
	uint32_t index_count;
	/* Stable opaque, alpha-mask, and alpha-blend ranges, each ending with
	 * its screen primitives (AeronGltfModel). */
	uint32_t opaque_index_count;
	uint32_t mask_index_offset;
	uint32_t mask_index_count;
	uint32_t blend_index_offset;
	uint32_t blend_index_count;
	uint32_t opaque_screen_index_count;
	uint32_t mask_screen_index_count;
	uint32_t blend_screen_index_count;
	AeronSceneMeshCpuVertex* cpu_vertices;
	uint32_t* cpu_indices;
	/* Box-only BVH over cpu_vertices/cpu_indices triangles, copied from the
	 * flight model; NULL for meshes built from stock OPTs. */
	AeronFaceBvh* render_bvh;
	/* What AeronSceneMesh_Pick needs, kept only for a model that has
	 * buttons (button_count > 0), NULL otherwise:
	 * - cpu_uvs and cpu_prims: each vertex's texture coordinates and
	 *   primitive;
	 * - cpu_prim_materials: each primitive's material for each variant
	 *   index, at [index * total_prim_count + primitive];
	 * - cpu_materials: what the picking reads of each material;
	 * - buttons: the model's buttons. */
	float (*cpu_uvs)[2];
	uint32_t* cpu_prims;
	uint32_t* cpu_prim_materials;
	struct AeronSceneMeshPickMaterial* cpu_materials;
	AeronGltfButton* buttons;
	uint32_t button_count;

	/* Channel atlases (base_color / normal / metallic_rough / emissive).
	 * Factor-only models have no atlases; textured models carry all four. */
	AeronTexture* atlas[AERON_GLTF_CHANNEL_COUNT];

	AeronBuffer* material_buffer;
	AeronBuffer* variant_buffer;
	uint32_t material_count;
	uint32_t total_prim_count;
	uint32_t variant_rows;
	uint32_t variant_count;
	uint32_t variant_groups_per_row;
	/* The tag groups of each primitive's material, in variant_buffer's
	 * layout, which the vertex shaders read to hide an instance's
	 * hidden_tag_groups; and the model's tag group names. */
	AeronBuffer* tag_group_buffer;
	AeronFlightTagGroups tag_groups;
	bool all_materials_single_sided;
	/* Screen rectangles (AeronPbrScreenRect), NULL without screen
	 * materials, the OR of the screen materials' game-defined `hide`
	 * masks (AeronGltfModel), and the sources the rectangles sample
	 * (bit per source; fill bars sample none). */
	AeronBuffer* screen_rect_buffer;
	uint32_t screen_rect_count;
	uint32_t screen_hide_mask;
	uint64_t screen_source_mask;

	/* Per-component articulation (indexed by the per-vertex component);
	 * component_count = the model's component count. */
	AeronMeshRot component_rot[AERON_MAX_MESH_COMPONENTS];
	uint32_t component_count;
	bool has_any_rotation;
	/* The source flight model's controls (owned), whose meshes use the
	 * mesh-table rows after the components', and row_count, the rows its
	 * mesh tables must fill: component_count + control_count. */
	AeronFlightControl* controls;
	uint32_t control_count;
	uint32_t row_count;

	float bound_min[3];
	float bound_max[3];
	/* Each row's render-geometry bounds, in the vertices' local frame
	 * (before its mesh-table row); the model bounds are their union. A
	 * control without a mesh has an empty box at its pivot. */
	float component_bound_min[AERON_MAX_MESH_COMPONENTS][3];
	float component_bound_max[AERON_MAX_MESH_COMPONENTS][3];
	/* The same boxes as centre and half size, computed once for the
	 * per-frame instance boxes (AeronSceneInternal_InstanceBox). */
	float component_bound_center[AERON_MAX_MESH_COMPONENTS][3];
	float component_bound_half[AERON_MAX_MESH_COMPONENTS][3];
	/* Engine glows copied from the source flight model (owned). */
	AeronFlightEngineGlow* engine_glows;
	uint32_t engine_glow_count;
	/* Point lights copied from the source flight model (owned). */
	AeronFlightLight* lights;
	uint32_t light_count;
	/* The variant indices each light shines with: bit i (word i / 32) of
	 * row l, AERON_SCENE_MESH_LIGHT_VARIANT_WORDS words per light, for
	 * variant index i (AeronSceneMeshInstance.variant). An index past the
	 * last uses the last. NULL when every light shines with every index. */
	uint32_t* light_variant_masks;
	uint32_t light_variant_index_count;
	/* GPU copy of the source flight model's probes (owned), with its
	 * reflection plane. NULL when the model has no probes or the device
	 * cannot sample them. */
	struct AeronProbeSet* probes;
	/* GPU side of the source flight model's emissive light (owned). NULL
	 * when the model has none or it can't be loaded. */
	struct AeronEmissiveLightSet* emissive_light;
	/* The source flight model's reflection plane, for a caller that builds
	 * the mesh's probe set from other probes. */
	bool has_reflection_plane;
	AeronFlightReflectionPlane reflection_plane;

	/* Material animation records (material_anim_layout.hlsli), NULL when
	 * no material animates, and the effect libraries they hold.
	 * `has_details`: a material has detail layers, so the mesh draws with
	 * the `_details` shaders. */
	AeronBuffer* anim_buffer;
	bool has_details;
	/* What the animation records can show on an instance
	 * (AeronSceneMaterialAnim):
	 * - `anim_states`: the states that the flipbooks play in, one bit per
	 *   AERON_ANIM_STATE_*;
	 * - `anim_damage`: whether a material has damage frames;
	 * - `anim_energy`: the energy effects that the materials show, bit e - 1
	 *   for energy e. */
	uint32_t anim_states;
	bool anim_damage;
	uint32_t anim_energy;
	AeronEffectAtlas* effect_atlas;
	uint32_t* effect_libraries;
	uint32_t effect_library_count;
	/* Levels of detail, from the model's cooked lodData, coarsest last:
	 * lod_error is each one's error in model units. A level is a mesh that
	 * shares this one's vertex buffer, textures and materials, with its own
	 * index buffer and ranges, and lod_base pointing back to this mesh, which
	 * owns it. vertex_count, index_count and the CPU copy describe level 0 in
	 * both. */
	uint32_t lod_count;
	float lod_error[AERON_GLTF_MAX_LODS];
	struct AeronSceneMesh* lods[AERON_GLTF_MAX_LODS];
	const struct AeronSceneMesh* lod_base;
	/* On a level's mesh, its number (1 for the most detailed); 0 otherwise. */
	uint32_t lod_level;
	/* A ship with several lightmaps has a mesh for each of its looks
	 * (aeron/asset/flight_light_look.h). looks[0] is this mesh, which has the
	 * default look and owns the others. They share its vertex buffer, textures
	 * and materials, and have their own index buffer, emissive light and
	 * levels of detail. look_count is 0 in the other looks' meshes and in a
	 * mesh with one look. */
	uint32_t look_count;
	struct AeronSceneMesh** looks;
	AeronFlightLook* look_targets; /* what each look was baked for */
	float* component_areas;        /* the surface of each component */
	uint32_t* look_variants;       /* the variant that each of the variant_rows shows */
} AeronSceneMesh;

typedef enum AeronSceneMeshCreateStatus {
	AERON_SCENE_MESH_CREATE_SUCCESS = 0,
	/* The model payload is malformed: invalid index ranges, a missing atlas
	 * or an atlas that does not decode. */
	AERON_SCENE_MESH_CREATE_INVALID_SOURCE,
	/* CPU/GPU resource creation or command recording failed. */
	AERON_SCENE_MESH_CREATE_RESOURCE_FAILURE,
} AeronSceneMeshCreateStatus;

/* Upload `model` through `cmd` (no pass may be open). Returns NULL on any
 * failure and classifies it through `status`; everything allocated so far is
 * released. `debug_name` labels diagnostics. The caller owns `model`. The
 * mesh's variant indices are the markings values of the model's markings
 * list (AeronGltfModel.markings), whose variants' groups are uploaded. */
AeronSceneMesh* AeronScene_MeshCreate(AeronCommandBuffer* cmd, const AeronFlightModel* model,
									  const char* debug_name, AeronSceneMeshCreateStatus* status);

/* A mesh's variant choice: variant index i (AeronSceneMeshInstance.variant) shows
 * variant `variants[i]`, or the primitives' own materials for
 * AERON_GLTF_NO_VARIANT. Only the variant groups those variants use are
 * uploaded. */
typedef struct AeronSceneMeshVariants {
	const uint32_t* variants;
	uint32_t count; /* at least 1 */
} AeronSceneMeshVariants;

AeronSceneMesh* AeronScene_MeshCreateWithVariants(AeronCommandBuffer* cmd, const AeronFlightModel* model,
												  const char* debug_name,
												  const AeronSceneMeshVariants* variants,
												  AeronSceneMeshCreateStatus* status);

typedef struct AeronSceneMeshCreateInfo {
	const AeronFlightModel* model;
	const char* debug_name;
	const AeronSceneMeshVariants* variants; /* NULL: the markings list */
	AeronEffectAtlas* effect_atlas;         /* NULL: no material animation */
	/* The game's effect data (energy effects), loaded in effect_atlas; NULL:
	 * no energy effects. Borrowed: it must outlive the mesh. */
	const AeronEffectData* effect_data;
	/* This lists the looks to load, by their numbers in the model's
	 * light_looks. The default look, number 0, is always loaded. */
	const uint32_t* light_looks;
	uint32_t light_look_count;
} AeronSceneMeshCreateInfo;

/* AeronScene_MeshCreateWithVariants with an effect atlas: the model's
 * flipbooks resolve their frames there, acquiring their libraries through
 * `cmd` until the mesh is destroyed; a library or image that is missing
 * leaves its frames on the static material. The atlas must outlive the
 * mesh. */
AeronSceneMesh* AeronScene_MeshCreateEx(AeronCommandBuffer* cmd, const AeronSceneMeshCreateInfo* info,
										AeronSceneMeshCreateStatus* status);

void AeronScene_MeshDestroy(AeronSceneMesh* mesh);

/* Returns the mesh of the loaded look that is closest to an instance that
 * hides the components `hidden` and has this `variant`
 * (AeronSceneMeshInstance.variant). See Aeron_FlightNearestLook. Returns
 * `mesh` when it has one look. */
const AeronSceneMesh* AeronScene_MeshForLook(const AeronSceneMesh* mesh, const uint32_t hidden[8],
											 uint32_t variant);

/* The result of AeronSceneMesh_Pick or AeronSceneMesh_Nearest. */
typedef struct AeronSceneMeshPick {
	/* Pick: the distance from the ray's origin, in units of the direction's
	 * length. Nearest: the distance from the query point. */
	float distance;
	float point[3]; /* in the model's frame; the instance's transform maps it to the scene */
	float uv[2];    /* the material's texture coordinates, wrapped to 0..1 */
	uint32_t material;
	/* Whether the material has buttons, and the button at the point: an
	 * index in AeronSceneMesh.buttons, or -1. */
	int has_buttons;
	int button;
} AeronSceneMeshPick;

struct AeronSceneMeshTable;

/* Finds the nearest triangle of the mesh's most detailed level that the ray
 * from `origin` along `direction` meets, up to `max_distance` times the
 * direction's length. The ray is in the model's frame. The triangles are
 * posed as they are drawn: each is moved by its row of `table` (NULL: at
 * rest), and the triangles of a hidden row, of a material tagged with one of
 * `hidden_tag_groups`, or of a see-through material are left out. `variant`
 * is the instance's variant index. Both faces of a triangle count. Returns 0
 * when nothing is met, or when the mesh has no buttons: only such meshes
 * keep what this needs. */
int AeronSceneMesh_Pick(const AeronSceneMesh* mesh, const struct AeronSceneMeshTable* table, uint32_t variant,
						uint32_t hidden_tag_groups, const float origin[3], const float direction[3],
						float max_distance, AeronSceneMeshPick* out);

/* Finds the point of the mesh's most detailed level that is nearest to
 * `point`, up to `max_distance` away. Only the triangles of materials that
 * have buttons are tested. Triangles are posed and skipped as in
 * AeronSceneMesh_Pick. The point, the distance and the result are in the
 * model's frame. Returns 0 when no triangle is close enough, or when the
 * mesh has no buttons. */
int AeronSceneMesh_Nearest(const AeronSceneMesh* mesh, const struct AeronSceneMeshTable* table,
						   uint32_t variant, uint32_t hidden_tag_groups, const float point[3],
						   float max_distance, AeronSceneMeshPick* out);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_SCENE_MESH_H */
