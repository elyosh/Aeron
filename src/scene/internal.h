#ifndef AERON_SCENE_INTERNAL_H
#define AERON_SCENE_INTERNAL_H

/* Shared internals of the aeron_scene translation units. NOT a public
 * API — games use the aeron_scene public headers only. */

#include "aeron/log.h"
#include "aeron/scene/billboard.h"
#include "aeron/scene/fullscreen_mesh.h"
#include "aeron/scene/lens_flare.h"
#include "aeron/scene/mesh_overlay.h"
#include "aeron/scene/probe_set.h"
#include "aeron/scene/scene3d.h"
#include "aeron/scene/sprites.h"
#include "aeron/scene/volume_effect.h"

#include "light_list.h"

#define AERON_SCENE_BLOOM_REFERENCE_HEIGHT 2160
/* The format of every bloom level, including mip0, which
 * AeronScene_DrawEmissionBloom draws into. */
#define AERON_SCENE_BLOOM_FORMAT AERON_TEXTURE_FORMAT_R11G11B10_UFLOAT

/* Instance indices are 16 bits, and the shadow lists store a shadow-only
 * caster as AERON_SCENE_SHADOW_ONLY_BASE plus its index: so the instances
 * and the shadow-only casters each grow up to 32,767 (scene_reserve_*). */
#define AERON_SCENE_MAX_INSTANCES 32767
#define AERON_SCENE_MAX_SHADOW_ONLY 32767
#define AERON_SCENE_SHADOW_ONLY_BASE 32768u
#define AERON_SCENE_MAX_LIGHTS AERON_SCENE_POINT_LIGHT_CAPACITY
/* The lights the shaders take: the scene's lights, and a merged light for
 * each group of at least two spot lights
 * (AeronSceneClusteredLightDesc.merge_spot_lights). */
#define AERON_SCENE_MAX_SHADED_LIGHTS (AERON_SCENE_MAX_LIGHTS + AERON_SCENE_MAX_LIGHTS / 2)
/* An instance only gets a light list (light_list.h) when its bound covers
 * at least this share of the view's height. A smaller instance covers too
 * few pixels for the list to be worth testing its bound against every
 * light. */
#define AERON_SCENE_LIGHT_LIST_MIN_VIEW_SHARE 0.125f
/* The number of shader families that have `_list` shaders (pbr.c). */
#define AERON_PBR_LIST_FAMILY_COUNT 9
#define AERON_SCENE_CLUSTER_DEFAULT_TILE_SIZE 32u
#define AERON_SCENE_CLUSTER_MAX_TILE_SIZE 64u
#define AERON_SCENE_CLUSTER_TILE_ALIGNMENT 8u
#define AERON_SCENE_CLUSTER_REFERENCE_HEIGHT 1080u
#define AERON_SCENE_CLUSTER_DEFAULT_DEPTH_SLICES 24u
#define AERON_SCENE_CLUSTER_THREADS 64u
#define AERON_SCENE_MAX_FRAME_UNIFORMS 4
#define AERON_SCENE_FRAME_UNIFORM_CAP AERON_MAX_UNIFORM_DATA_SIZE
#define AERON_SCENE_MAX_MESH_OVERLAYS 64
#define AERON_SCENE_MAX_OVERLAY_VERTS (256u * 1024u)
#define AERON_SCENE_SHADOW_GUARD_TEXELS 4

/* Pipeline kinds for AeronScenePbr_Pipeline / _DrawInstances. Color
 * pipelines are single-target; the prepass variants own normal, velocity
 * and temporal-depth outputs. */
enum {
	AERON_PBR_PIPE_MESH = 0,              /* monolithic color, depth write */
	AERON_PBR_PIPE_FORWARD,               /* color, depth-EQUAL/no-write */
	AERON_PBR_PIPE_PREPASS,               /* normal only */
	AERON_PBR_PIPE_PREPASS_VEL,           /* normal + velocity */
	AERON_PBR_PIPE_MESH_MASK,             /* alpha mask, monolithic color */
	AERON_PBR_PIPE_FORWARD_MASK,          /* alpha mask, deferred color */
	AERON_PBR_PIPE_PREPASS_MASK,          /* alpha mask normal only */
	AERON_PBR_PIPE_PREPASS_MASK_VEL,      /* alpha mask normal + velocity */
	AERON_PBR_PIPE_MESH_BLEND,            /* blend range of MESH */
	AERON_PBR_PIPE_FORWARD_BLEND,         /* blend range of FORWARD (test GE) */
	AERON_PBR_PIPE_PREPASS_STAMP,         /* normal masked + velocity written */
	AERON_PBR_PIPE_PREPASS_TEMPORAL,      /* normal + velocity + R32 depth export */
	AERON_PBR_PIPE_PREPASS_MASK_TEMPORAL, /* alpha mask normal + velocity + depth */
	AERON_PBR_PIPE_BACKFACE_FILL,         /* back faces, dark color, strict biased test */
	/* A mesh's screen primitives in each colour kind: the shader with the
	 * screen code, which the others leave out. */
	AERON_PBR_PIPE_MESH_SCREEN,
	AERON_PBR_PIPE_FORWARD_SCREEN,
	AERON_PBR_PIPE_MESH_BLEND_SCREEN,
	AERON_PBR_PIPE_FORWARD_BLEND_SCREEN,
	AERON_PBR_PIPE_MESH_MASK_SCREEN,
	AERON_PBR_PIPE_FORWARD_MASK_SCREEN,
	AERON_PBR_PIPE_PREPASS_STAMP_SCREEN, /* velocity stamp of a blend range's screens */
	/* The floor's mirrored view (planar_reflection.c): MESH and MESH_MASK
	 * into its half-resolution target, single-sampled. */
	AERON_PBR_PIPE_PLANAR,
	AERON_PBR_PIPE_PLANAR_MASK,
	/* The depth of the opaque and mask ranges at the start of the MSAA
	 * colour pass (AeronScene3DDesc.msaa_depth_prepass). */
	AERON_PBR_PIPE_MSAA_DEPTH,
	AERON_PBR_PIPE_MSAA_DEPTH_MASK,
	AERON_PBR_PIPE_KIND_COUNT
};

#define AERON_SCENE_MAX_SKY_SUNS 4

/* One prepared sky-sun disc: quad placement (gnomonic tangent plane) and
 * fragment radiances, all in tangent-of-angle units. */
/* A sun disc added with AeronScene_AddSkySun. The disc's size on screen, its
 * tangents and its radiance depend on the view, so sky_sun_resolve computes
 * them when the disc is drawn. */
typedef struct AeronSceneSkySun {
	float direction[3];
	float angle;         /* angular radius, in radians */
	float irradiance[3]; /* light that the disc casts on surfaces */
	float center[3];     /* centre radiance of the disc at its true size */
	float display_max_radiance;
	float glow_strength;
	float glow_radius; /* tangent of the glow's angular radius */
} AeronSceneSkySun;

/* One AeronScene_SetFrameUniformData blob (copied at submit). */
typedef struct AeronSceneFrameUniform {
	uint8_t  stage; /* AeronShaderStage */
	uint8_t  _pad[3];
	uint32_t slot;
	uint32_t size;
	uint8_t  data[AERON_SCENE_FRAME_UNIFORM_CAP];
} AeronSceneFrameUniform;

/* Compact per-frame record of one AeronScene_AddBillboard submission
 * (pointers from the desc are copied by value — no borrowing). */
typedef struct AeronSceneBb3dEntry {
	AeronTexture* texture;
	uint8_t       blend;
	uint8_t       stage;
	uint8_t       has_prev;
	float         depth_bias;
	float         corners[4][3];
	float         prev_corners[4][3];
	float         uv[4][2];
	float         colors[4][4];
	float         center_color[4];
	float         anchor[3]; /* LENS: flare source, world space */
	uint8_t       shader;    /* AeronSceneBillboardShader */
	float         star[5];   /* AeronSceneBillboardStar: tint, time, core radiance */
	uint32_t      view_mask; /* AeronSceneBillboardDesc.view_mask */
} AeronSceneBb3dEntry;

typedef struct AeronSceneMeshOverlayEntry {
	AeronTexture*              texture;
	int                        array; /* texture is a 2D array */
	uint32_t                   layer, max_lod;
	int                        clamp; /* array: clamp to uv_rect instead of discarding */
	const AeronSceneMeshTable* mesh_table;
	uint32_t                   first_vertex;
	uint32_t                   vertex_count;
	uint32_t                   mesh_table_base;
	uint32_t                   table_component_count;
	float                      transform[16];
	float                      uv_xform[4];
	float                      uv_rect[4];
	float                      color[4];
	float                      depth_bias;
	uint8_t                    blend;
	uint8_t                    cull_mode;
	uint8_t                    lit;
	/* Set for a projected overlay (AeronSceneMeshProjectedOverlayDesc): the
	 * mesh to draw, and where its images are in overlay_projections.
	 * projected_mesh is NULL for an overlay that has its own vertices. */
	const struct AeronSceneMesh* projected_mesh;
	uint32_t                     projection_first;
	uint32_t                     projection_count;
} AeronSceneMeshOverlayEntry;

typedef struct AeronScenePreparedInstance {
	/* float4 bases of the current and previous mesh tables in the frame's
	 * storage; both hold at least table_component_count components. */
	uint32_t current_table_base;
	uint32_t previous_table_base;
	uint32_t table_component_count;
	/* One bit for each view that draws the instance: its bound intersects
	 * the view's frustum and it isn't too small there. A view's passes skip
	 * an instance when its bit isn't set. Shadow passes don't use this mask:
	 * they cull against each cascade. */
	uint32_t view_mask;
	/* The probe set the instance's colour draws use; -1 for none. */
	int32_t probe_set;
	/* The batch that draws the instance (AeronScenePbrBatch); -1 when it
	 * draws alone. */
	int32_t batch;
	/* Set when the emission shader draws the instance (see
	 * AeronSceneMeshInstance.emission_only). scene_instance_emission
	 * decides it when the frame is prepared. These instances are always
	 * batched; if their batch can't be stored, the flag is cleared and the
	 * instance draws as usual. */
	uint8_t emission;
	/* Set when the instance takes its mesh's emissive light this frame:
	 * the first visible instance with AeronSceneMeshInstance.emissive_light
	 * whose mesh has the light. */
	uint8_t emissive_light;
	/* The larger side of the bound's projection, clipped to the viewport, in
	 * render pixels: 0 outside the viewport, FLT_MAX across the near plane
	 * and for an instance outside the frustum. With several views, it is the
	 * largest size in the views whose frustum the bound intersects. */
	float screen_size_px;
	/* The instance's bounding sphere in world space: its centre, then its
	 * radius. The radius is negative when the instance has no usable
	 * bound. */
	float bound[4];
	/* The instance's light list for the view being rendered
	 * (AeronSceneLightList_Build). light_list_set is 0 when the instance
	 * uses the clusters. AeronSceneStorage_PrepareView fills these for each
	 * view. */
	uint8_t               light_list_set;
	uint8_t               light_list_count;
	uint16_t              light_list[AERON_SCENE_LIGHT_LIST_MAX];
	uint8_t               light_list_far_count;
	AeronSceneFarLightGPU light_list_far[AERON_SCENE_LIGHT_LIST_FAR_MAX];
} AeronScenePreparedInstance;

/* A group of visible instances of one mesh, drawn with one instanced draw in
 * the transparent pass and one in the velocity stamp. Either the mesh has
 * only blended faces, or the emission shader draws the instances, and then
 * `emission` is set. Their records are `count` records from `first`, in far
 * to near order, and the batch is drawn where its farthest instance would
 * be. */
typedef struct AeronScenePbrBatch {
	const AeronSceneMesh* mesh;
	uint32_t              first;
	uint32_t              count;
	uint8_t               cull_mode;
	uint8_t               velocity_stamp;
	uint8_t               emission;
	/* The batch was drawn in the pass being recorded. */
	uint8_t drawn;
	/* The views that draw at least one of the batch's instances. */
	uint32_t view_mask;
} AeronScenePbrBatch;

/* The settings of emission_only instances, such as laser bolts. */
typedef struct AeronSceneEmissionParams {
	/* AeronScene_SetEmissionMinWidth, in render pixels; 0 is off. */
	float min_width_px;
	/* AeronScene_SetEmissionFade; 0 is off. */
	float fade_width_px;
	float fade_power;
	/* AeronScene_SetEmissionLight. */
	float scale;
	float bloom;
} AeronSceneEmissionParams;

/* One instance of a batch, read by the instanced vertex shaders (mirrors
 * PbrInstanceRecord in scene_pbr_vertex_common.hlsli). The previous transform
 * and table are the current ones for an instance with zero velocity. */
typedef struct AeronScenePbrInstanceRecord {
	float    model_to_world[16];
	float    prev_model_to_world[16];
	uint32_t variant_row_base;
	uint32_t current_table_base;
	uint32_t previous_table_base;
	uint32_t table_component_count;
	uint32_t dark_tag_groups;
	uint32_t receive_shadow;
	uint32_t zero_velocity;
	uint32_t hidden_tag_groups;
} AeronScenePbrInstanceRecord; /* 160 B */

/* A probe set placed for the frame (AeronScene_AddProbeSet). */
typedef struct AeronSceneProbeSet {
	const AeronProbeSet* probes;
	float                world_to_model[12]; /* rows: scene units to model metres */
	float                metres_per_unit;    /* the largest scale of world_to_model */
	/* The lighting block's probe fields (AeronSceneLightingUniformGPU). */
	float params[4];
	float strengths[4];
	float grid_scale[4];
	float grid_offset[4];
} AeronSceneProbeSet;

/* Occlusion of the first probe set's light by the instances inside its grid
 * box (probe_occlusion.c). */
#define AERON_SCENE_OCCLUSION_MAX_OCCLUDERS 64
#define AERON_SCENE_OCCUPANCY_MIPS 5         /* 0.25 m to 4 m */
#define AERON_SCENE_OCCUPANCY_CELL 0.25f     /* metres */
#define AERON_SCENE_OCCLUSION_GRID_CELL 1.0f /* metres */

typedef struct AeronSceneOccluder {
	const struct AeronSceneMesh* mesh;
	uint16_t                     caster; /* as the shadow lists encode it */
	uint64_t                     hash;   /* placement, articulation and visibility */
	float                        lo[3];  /* bounds, model metres */
	float                        hi[3];
} AeronSceneOccluder;

/* The floor's reflection (planar_reflection.c): what stands above the first
 * probe set's reflection plane, drawn mirrored across it at half
 * resolution, then its mips, which the floor reads. */
typedef struct AeronScenePlanarReflection {
	AeronRenderTarget*    color;
	AeronDepthTarget*     depth;
	AeronTexture*         image; /* 2 layers: colour x coverage, coverage; distance x coverage */
	AeronTexture*         placeholder;
	AeronComputePipeline* resolve; /* the image and its mips, in one pass */
	AeronSampler*         sampler;
	int                   width, height;
	int                   failed;
	/* This frame: the image holds the instances in `order`, drawn through
	 * `view_proj` from `eye` (world); `drawing` while the mirrored pass
	 * records, so the PBR draws take these. */
	int       active;
	int       drawing;
	float     view_proj[16];
	float     eye[3];
	uint16_t* order; /* instance_capacity entries */
	int       order_count;
	/* Where the floor reads it: x0, y0, x1, y1 in half-resolution texels. */
	float screen[4];
} AeronScenePlanarReflection;

typedef struct AeronSceneProbeOcclusion {
	/* The probe set the grids describe, and where it was placed. */
	const AeronProbeSet* probes;
	float                world_to_model[12];
	float                origin[3]; /* the grid box's low corner, model metres */
	int                  occupancy_dims[3];
	int                  grid_dims[3];
	/* 1: the GPU builds the occupancy from depth views of the occluders;
	 * 0: the CPU voxelizes them into `cells`, mip 0 of the occupancy, x
	 * fastest (255 inside an occluder), where compute cannot write it. */
	int                   gpu;
	uint8_t*              cells;
	AeronDepthTarget*     views;   /* the occluders' depth views */
	AeronTexture*         staging; /* the occupancy's mips 1 to 4 before their copy */
	AeronBuffer*          records; /* the views' boxes and tiles */
	AeronComputePipeline* compose;
	AeronComputePipeline* downsample;
	AeronTexture*         occupancy; /* R8, AERON_SCENE_OCCUPANCY_MIPS mips */
	/* RGBA16F, 2 * grid_dims[0] wide: per cell, the share of the probe
	 * irradiance past the occluders on the faces toward +x, -x, +y, -y,
	 * then in the right half toward +z, -z. */
	AeronTexture*         grid;
	AeronTexture*         unshaded;    /* the same before the floor's shading (its first pass) */
	AeronTexture*         placeholder; /* 1x1x1, bound while off */
	AeronSampler*         sampler;
	AeronComputePipeline* pipeline;
	AeronSceneOccluder    occluders[AERON_SCENE_OCCLUSION_MAX_OCCLUDERS];
	int                   occluder_count;
	int                   valid;  /* the grids hold `occluders` */
	int                   failed; /* resources could not be created: off */
	int                   active; /* this frame: the shaders read the grids */
	int                   frames_since_build;
	int                   dropped_warned;
} AeronSceneProbeOcclusion;

/* The cluster build's output, one uint buffer (scene_clustered_lights.hlsli):
 * per depth bin three words, the index ranges of the spheres, the spot
 * lights and the tubes that reach it, then per screen tile a bitmask of the
 * lights that reach it, mask_words words long. */
#define AERON_SCENE_CLUSTER_BIN_WORDS 3u

typedef struct AeronSceneClusterUniformGPU {
	float    camera_position[3];
	float    near_z;
	float    camera_forward[3];
	float    slice_scale;
	float    tan_h_half;
	float    tan_v_half;
	float    proj_x_offset;
	float    proj_y_offset;
	uint32_t viewport_x;
	uint32_t viewport_y;
	uint32_t viewport_width;
	uint32_t viewport_height;
	uint32_t grid_x;
	uint32_t grid_y;
	uint32_t grid_z;
	uint32_t point_light_count;
	/* The point lights come as spheres, spot lights, then tubes: the first
	 * spot light's index | the first tube's << 16. */
	uint32_t kind_starts;
	uint32_t mask_words;
	uint32_t tile_size;
	uint32_t flags;
} AeronSceneClusterUniformGPU;

/* The fog's values for the shaders. scene_fog.hlsli SceneFog describes the
 * fields. The volume fields are zero without the volume. */
typedef struct AeronSceneFogGPU {
	float params[4];
	float color[4];
	float sun_direction[4];
	float sun_color[4];
	float volume_origin[4];
	float volume_right[4];
	float volume_down[4];
	float volume_forward[4];
	float volume_grid[4];
	float volume_size[4];
	/* The effects' opacity targets (AeronSceneEffects_OpacityGPU), set also
	 * without fog. */
	float effects_opacity[4];
	float effects_opacity_camera[4];
	float effects_opacity_slots[4];
} AeronSceneFogGPU;

/* One view's lit fog cells (fog.c): two volumes that swap between this
 * frame and the previous one. It also keeps what is needed to find a point
 * in the previous frame's volume. */
typedef struct AeronSceneFogHistory {
	AeronTexture* lit[2];
	/* The spot lights averaged over frames (scene_fog_spot.comp), taking
	 * turns like `lit`. */
	AeronTexture* spot[2];
	uint32_t      dims[3];
	int           read;  /* the volume that holds the previous frame */
	uint64_t      frame; /* the frame (ao_frame) that wrote it; 0: none */
	int           clouds;
	/* The previous frame's mapping, scene origin and time. */
	AeronSceneFogGPU mapping;
	double           world_origin[3];
	double           time;
} AeronSceneFogHistory;

/* Fragment b2: the scene lighting block. Mirrors ClusteredLightUniform
 * with AERON_SCENE_LIGHTING_ENVIRONMENT; the cluster build compute pass
 * binds only the cluster part. */
typedef struct AeronSceneLightingUniformGPU {
	AeronSceneClusterUniformGPU cluster;
	float                       environment_params[4];   /* diffuse, specular strength, specular mips, 0 */
	float                       environment_basis[3][4]; /* world-to-local rows */
	float                       debug_material[4];       /* enabled, metallic, roughness, 0 */
	float                       emission[4];             /* emissive scale, image radiance, 0, 0 */
	float                       render_size[4];          /* width, height, 1 / width, 1 / height */
	/* The drawn object's probe set, read by the probe variants only. */
	float probe_params[4];      /* probe count, cube mip count, grid points along x, y */
	float probe_strengths[4];   /* diffuse, specular, 0, 0 */
	float world_to_model[3][4]; /* rows: scene units to model metres */
	float grid_scale[4];        /* model metres to grid texels; w: grid points along z */
	float grid_offset[4];
	/* The probe occlusion grid (probe_occlusion.c): its low corner in model
	 * metres and 1 while it applies; its cells along x, y, z and their size
	 * in metres. */
	float occlusion_origin[4];
	float occlusion_dims[4];
	/* The reflecting floor (planar_reflection.c), in model metres: its
	 * centre and half size along x and y; its height, how far from it a
	 * surface takes its reflection, 1 while the drawn instance takes it, and
	 * the reflection's mip count. While the mirrored view draws, `eye` is
	 * its camera position (w = 1). `screen`: where the floor reads the
	 * reflection, x0, y0, x1, y1 in half-resolution texels. */
	float planar_rect[4];
	float planar_params[4];
	float planar_eye[4];
	float planar_screen[4];
	/* The light list of the instance being drawn (light_list.h): the
	 * number of combined far lights, the number of spheres, the number of
	 * spheres and spot lights, and the number of near lights. Then the near
	 * lights' indices, sorted, two 16-bit ones in each word with the first
	 * in the low bits, and the combined far lights. */
	uint32_t              light_list[4];
	uint32_t              light_list_indices[4];
	AeronSceneFarLightGPU far_lights[AERON_SCENE_LIGHT_LIST_FAR_MAX];
	AeronSceneFogGPU      fog;
	/* The emissive light's strength (AeronSceneEmissiveLightSettings), 0
	 * when off, then 0, 0, 0. */
	float emissive_light_strengths[4];
} AeronSceneLightingUniformGPU;

/* Layout checks against the HLSL blocks (ClusteredLightUniform, 96 bytes;
 * with the environment, the debug material, the emission, the render size,
 * the probe set, its occlusion grid, the reflecting floor, the light list,
 * the fog with the effects' opacity values and the emissive light, 768
 * bytes). */
typedef char AeronSceneClusterUniformSizeCheck[sizeof(AeronSceneClusterUniformGPU) == 96 ? 1 : -1];
typedef char AeronSceneLightingUniformSizeCheck[sizeof(AeronSceneLightingUniformGPU) == 768 ? 1 : -1];
typedef char AeronSceneLightListSizeCheck[AERON_SCENE_LIGHT_LIST_MAX == 8 ? 1 : -1];
typedef char AeronSceneFarLightCountCheck[AERON_SCENE_LIGHT_LIST_FAR_MAX == 2 ? 1 : -1];

enum {
	AERON_SCENE_CLUSTER_DEBUG_VIEW = 1u << 0,
};

/* FS b1, shared by the scene shadow module and the PBR draw path. */
typedef struct AeronSceneDirectionalShadowUniform {
	float view_proj[AERON_SCENE_SHADOW_MAX_CASCADES][16];
	float atlas_scale_bias[AERON_SCENE_SHADOW_MAX_CASCADES][4];
	float atlas_clamp[AERON_SCENE_SHADOW_MAX_CASCADES][4];
	/* near, far, transition start, normalized depth bias per texel. */
	float split_data[AERON_SCENE_SHADOW_MAX_CASCADES][4];
	/* world units/texel XY, normalized depth/texel XY. */
	float texel_data[AERON_SCENE_SHADOW_MAX_CASCADES][4];
	/* enabled, cascade count, reserved, cascade debug. */
	float params[4];
	/* xyz = position; w reserved. */
	float camera_pos[4];
	/* xyz = camera forward; w reserved. */
	float camera_forward[4];
	/* normal bias texels, depth bias texels, reserved, max distance. */
	float bias[4];
	/* distance fade start/end, inverse atlas width and height (tiles are
	 * square; the receiver-local atlas is one row of them). */
	float fade[4];
	/* reserved, tan(light angular radius), max/min radius in atlas texels. */
	float pcss[4];
	/* enabled, FSR temporal phase, reserved, reserved. */
	float pcss_temporal[4];
	/* xyz = normalized surface-to-light direction. */
	float light_dir[4];
} AeronSceneDirectionalShadowUniform;

typedef char
	AeronSceneDirectionalShadowUniformSizeCheck[sizeof(AeronSceneDirectionalShadowUniform) == 640 ? 1 : -1];

typedef struct AeronSceneShadowFitHistory {
	int      valid;
	uint32_t fit_mode;
	uint32_t tile_size;
	float    light_dir[3];
	float    x_axis[3];
	float    reference_extent;
	float    extent[2];
	uint16_t shrink_frames[2];
} AeronSceneShadowFitHistory;

/* The state the scene stores for each view. Scene code doesn't read it
 * directly: it reads the scene's own camera, view-projection, motion and
 * cluster fields. scene_view_enter copies a view's state into those fields
 * before the view is rendered. */
/* One area mesh of a view (view_area.c). */
typedef struct AeronSceneViewAreaMesh {
	const float* xy;
	uint32_t     count; /* vertices */
	uint32_t     generation;
	uint32_t     first; /* the first vertex in the vertex buffer */
} AeronSceneViewAreaMesh;

/* A view's hidden-area and visible-area meshes (view_area.c). */
typedef struct AeronSceneViewArea {
	AeronSceneViewAreaMesh hidden;
	AeronSceneViewAreaMesh visible;
	/* The half angles and the projection offsets the meshes were projected
	 * with. */
	float projection[4];
	/* The visible-area mesh, as the full-screen passes draw it. */
	AeronSceneFullscreenMesh fullscreen;
} AeronSceneViewArea;

typedef struct AeronSceneViewState {
	AeronSceneCamera camera;
	/* Set by AeronScene_SetMotionContext. mb_prev_view_proj_set is zero when
	 * the caller gave no previous view-projection. */
	float mb_prev_view_proj[16];
	int   mb_prev_view_proj_set;
	float mb_prev_ori[4];
	/* The depth range of the light cluster grid. It is kept between frames
	 * because the range only shrinks after several frames. */
	float    cluster_far_z;
	float    cluster_near_z;
	uint32_t cluster_far_shrink_frames;
} AeronSceneViewState;

struct AeronScene3D {
	AeronRenderTarget* color_rt;
	AeronDepthTarget*  depth_rt;
	AeronRenderTarget* normal_rt; /* NULL when not requested */
	AeronRenderTarget* msaa_color_rt;
	AeronDepthTarget*  msaa_depth_rt;
	int                output_w, output_h;
	int                render_w, render_h;
	int                with_normal_rt;
	AeronTextureFormat color_format;
	AeronSampleCount   sample_count;
	int                msaa_depth_prepass;
	/* AeronScene_SetSmallInstanceCull, in render pixels; 0 is off. */
	float small_cull_prepass_px;
	float small_cull_draw_px;
	/* The thresholds that this frame uses for the prepass and for the shadow
	 * casters. The prepass one is 0 with MSAA off or FSR on. */
	float small_cull_frame_prepass_px;
	float small_cull_frame_shadow_px;
	/* AeronScene_SetShadowCasterMinSize, in render pixels; 0 is off. */
	float shadow_caster_min_px;
	/* AeronScene_SetLodMaxError, in render pixels (0 is off), and
	 * AeronScene_SetLodForce (-1 is off). */
	float lod_max_error_px;
	int   lod_force;
	/* AeronScene_SetLodTint. */
	int lod_tint;
	/* The levels chosen in the last frame (AeronScene_GetLodStats). */
	AeronSceneLodStats lod_stats;
	/* Counts for the last frame (AeronScene_GetFrameStats). */
	AeronSceneFrameStats frame_stats;
	/* The current settings of emission_only instances. */
	AeronSceneEmissionParams emission;
	/* A copy of `emission` taken by AeronScene_Render. The bloom draw
	 * (AeronScene_DrawEmissionBloom) runs later, after the caller may have
	 * changed the settings. Valid from the end of a successful
	 * AeronScene_Render to the next AeronScene_Begin. */
	AeronSceneEmissionParams emission_frame;
	int                      emission_frame_valid;

	/* The frame's views. The camera fields below, the motion context
	 * (mb_prev_*) and the cluster depth range (cluster_far_z, cluster_near_z,
	 * cluster_far_shrink_frames) hold the state of views[current_view]. */
	AeronSceneViewState views[AERON_MAX_VIEWS];
	int                 view_count;
	int                 current_view;
	/* The view that meters the exposure (AeronScene_SetViews). */
	int primary_view;
	/* The radius of the sphere around all views' split frusta, for each
	 * shadow cascade and for the receiver-local near tile. It is kept so
	 * that rounding noise can't change it from frame to frame. */
	float shadow_union_radius[AERON_SCENE_SHADOW_MAX_CASCADES + 1];
	/* Nonzero between AeronScene_PrepareFrame and AeronScene_EndFrame. */
	int frame_prepared;

	AeronSceneCamera camera;        /* render-resolution viewport */
	AeronSceneCamera output_camera; /* caller's output-resolution viewport */
	float            jittered_view_proj[16];
	float            unjittered_view_proj[16];
	float            clear_rgba[4];

	AeronScenePassHookFn    hook_fn[AERON_SCENE_HOOK_COUNT];
	void*                   hook_user[AERON_SCENE_HOOK_COUNT];
	AeronSceneAfterMeshesFn after_meshes_fn;
	void*                   after_meshes_user;

	/* The instances and the arrays with one entry per instance grow
	 * together (scene_reserve_instances), up to AERON_SCENE_MAX_INSTANCES. */
	AeronSceneMeshInstance*     instances;
	AeronScenePreparedInstance* prepared_instances;
	/* Each instance's box along the world axes, computed once per frame by
	 * AeronSceneStorage_Prepare for the level-of-detail choice and the
	 * culling. world_box_valid is 0 when the instance has no usable box. A
	 * level of detail copies its base mesh's bounds, so the box is the same
	 * before and after the level is chosen. */
	struct AeronSceneInstanceBox* world_boxes;
	uint8_t*                      world_box_valid;
	int                           instance_count;
	int                           instance_capacity;
	/* Camera-visible instances, nearest first (AeronSceneStorage_Prepare):
	 * opaque passes draw in this order so depth testing rejects what the
	 * nearer instances hide, and blending walks it backwards. */
	uint16_t*                  camera_order;
	struct AeronSceneOrderKey* order_keys;         /* AeronSceneStorage_Prepare's sort */
	struct AeronSceneOrderKey* order_keys_scratch; /* scratch space for that sort */
	int                        camera_order_count;
	int                        instances_dropped;
	AeronSceneLight            lights[AERON_SCENE_MAX_LIGHTS];
	int                        light_count;
	int                        lights_dropped;
	AeronSceneFrameUniform     frame_uniforms[AERON_SCENE_MAX_FRAME_UNIFORMS];
	int                        frame_uniform_count;
	/* Image-based lighting environment for this frame; textures borrowed. */
	AeronScenePbrEnvironment pbr_environment;
	int                      pbr_environment_set;
	/* The frame's probe sets, and the lighting block the colour passes
	 * bind, which probe draws push again with their set's fields. */
	AeronSceneProbeSet probe_sets[AERON_SCENE_MAX_PROBE_SETS];
	int                probe_set_count;
	/* AeronScene_SetProbeKeyShadow: the visibility pass's B. */
	int probe_key_shadow;
	/* AeronScene_SetProbeOcclusion, and its grids (probe_occlusion.c). */
	int                      probe_occlusion_enabled;
	AeronSceneProbeOcclusion probe_occlusion;
	/* AeronScene_SetPlanarReflection, and the floor's mirrored view
	 * (planar_reflection.c). */
	int                        planar_reflection_enabled;
	AeronScenePlanarReflection planar_reflection;
	/* pbr.c: the colour pass's t12 and t13 hold the occlusion grid and the
	 * floor's reflection, not the `_anim` shaders' effect textures. */
	int                          pbr_occlusion_in_effect_slot;
	/* pbr.c: the lightmap bound for the colour shaders in the pass being
	 * recorded, and its sampler slot: 6, or 12 in the debug shaders. */
	AeronTexture*                pbr_lightmap_bound;
	uint32_t                     pbr_lightmap_slot;
	AeronSceneLightingUniformGPU lighting_uniform;
	/* The lighting block that is bound now: lighting_uniform, plus the
	 * probe set and the light list of the last instance drawn. */
	AeronSceneLightingUniformGPU lighting_bound;

	/* Stabilized cascaded shadow map for the key directional light. */
	AeronSceneDirectionalShadowDesc    directional_shadow;
	AeronSceneDirectionalShadowUniform shadow_uniform;
	AeronSceneDirectionalShadowStats   shadow_stats;
	AeronSceneMeshInstance*            shadow_only;
	AeronScenePreparedInstance*        prepared_shadow_only;
	int                                shadow_only_count;
	int                                shadow_only_capacity;
	int                                shadow_only_dropped;
	/* The caster lists and the shadow code's arrays hold
	 * instance_capacity + shadow_only_capacity casters. */
	uint16_t*                          shadow_casters[AERON_SCENE_SHADOW_MAX_CASCADES];
	uint16_t                           shadow_caster_count[AERON_SCENE_SHADOW_MAX_CASCADES];
	struct AeronSceneInstanceBox*      shadow_object_bounds;
	uint16_t*                          shadow_object_indices;
	uint8_t*                           shadow_bound_valid;
	uint8_t*                           shadow_caster_valid;
	AeronSceneShadowFitHistory         shadow_fit_history[AERON_SCENE_SHADOW_MAX_CASCADES];
	/* The fog's shadow map (AeronScene_SetFogQuality 3). It covers the fog
	 * volume's frustum and holds only the casters whose shafts are wide
	 * enough to show in the fog. It is drawn with the cascades when
	 * fog_shadow_active is set. */
	AeronDepthTarget* fog_shadow_map;
	uint16_t*         fog_shadow_casters;
	uint16_t          fog_shadow_caster_count;
	uint8_t           fog_shadow_active;
	float             fog_shadow_view_proj[16];
	/* The depth bias, in the map's depth from 0 to 1. */
	float                              fog_shadow_bias;
	float                              fog_shadow_union_radius;
	AeronSceneShadowFitHistory         fog_shadow_fit_history;
	AeronSceneDirectionalShadowUniform receiver_local_shadow_uniform;
	uint16_t*                          receiver_local_shadow_casters;
	uint16_t                           receiver_local_shadow_caster_count;
	AeronDepthTarget*                  receiver_local_shadow_atlas;
	uint32_t                           receiver_local_shadow_size;  /* tile size */
	uint32_t                           receiver_local_shadow_tiles; /* in one row */
	/* The receiver-local map serves the USE_RECEIVER_LOCAL instances this
	 * frame (they leave the cascades' receivers); when it has no casters it
	 * is not rendered and they sample no shadow. */
	uint8_t receiver_local_owned;
	uint8_t receiver_local_empty;
	/* No cascade has a caster: the atlas is not rendered and sampling it
	 * binds the disabled uniform (an empty map is fully lit). */
	uint8_t                shadow_atlas_empty;
	int                    shadow_tried;
	uint32_t               shadow_resource_atlas_size;
	AeronDepthTarget*      shadow_atlas;
	AeronDepthTarget*      shadow_fallback;
	AeronSampler*          shadow_sampler;
	AeronSampler*          shadow_depth_sampler;
	AeronShader*           shadow_vs;
	AeronShader*           shadow_fs;
	AeronGraphicsPipeline* shadow_pipes[3];
	AeronShader*           shadow_mask_vs;
	AeronShader*           shadow_mask_fs;
	AeronGraphicsPipeline* shadow_mask_pipes[3];
	int                    shadow_debug_tried;
	AeronShader*           shadow_debug_vs;
	AeronShader*           shadow_debug_fs;
	AeronGraphicsPipeline* shadow_debug_pipe;

	/* One pre-pass upload shared by PBR, shadows, and overlays. Mesh tables
	 * are deduplicated by borrowed pointer; local and point lights are packed. */
	/* Open addressing; the capacity is a power of two at least twice the
	 * tables the frame can register (scene_reserve_mesh_table_hash). */
	const AeronSceneMeshTable** mesh_table_keys;
	uint32_t*                   mesh_table_values;           /* float4 base */
	uint32_t*                   mesh_table_component_counts; /* packed component counts */
	uint32_t                    mesh_table_hash_capacity;
	int                         mesh_tables_dropped_logged;
	float (*mesh_table_staging)[4]; /* variable-length tables, float4 units */
	uint32_t                 mesh_table_count;
	uint32_t                 mesh_table_vec4_count;
	uint32_t                 mesh_table_staging_cap;
	AeronScenePointLightGPU* point_light_staging;
	/* the AeronSceneLight.effect of each staged point light; 0 for a light merged from a group of spot lights
	 */
	uint32_t*                point_light_effect;
	uint32_t                 point_light_effect_cap;
	uint32_t                 point_light_count;
	/* Directional shadows ran without a normal render target (logged once). */
	int screen_shadow_warned;
	/* Spheres are packed first, then spot lights from point_spot_start on,
	 * then tubes from point_tube_start on. */
	uint32_t point_spot_start;
	uint32_t point_tube_start;
	/* This frame's merged spot light groups (merge_spot_lights): the spot
	 * lights in them, and the merged lights added. */
	uint32_t grouped_spot_light_count;
	uint32_t merged_spot_light_count;
	/* The result of merging the spot lights, computed once per frame: the
	 * merged lights, the group each scene light belongs to (UINT32_MAX for
	 * none), and the centre and merge distance of each group.
	 * AeronSceneStorage_PrepareView reads them for each view. */
	AeronSceneLight            spot_merged[AERON_SCENE_MAX_SHADED_LIGHTS - AERON_SCENE_MAX_LIGHTS];
	uint32_t                   spot_group_of[AERON_SCENE_MAX_LIGHTS];
	float                      spot_merge_centers[AERON_SCENE_MAX_SHADED_LIGHTS - AERON_SCENE_MAX_LIGHTS][3];
	float                      spot_merge_distances[AERON_SCENE_MAX_SHADED_LIGHTS - AERON_SCENE_MAX_LIGHTS];
	uint32_t                   point_light_staging_cap;
	AeronSceneClusterLightGPU* cluster_light_staging;
	uint32_t                   cluster_light_staging_cap;
	AeronBuffer*               mesh_table_buffer;
	uint32_t                   mesh_table_buffer_cap;
	AeronBuffer*               point_light_buffer;
	uint32_t                   point_light_buffer_cap;
	AeronBuffer*               cluster_light_buffer;
	uint32_t                   cluster_light_buffer_cap;
	/* Working space for AeronSceneLightList_Build. */
	uint32_t light_list_far_scratch[AERON_SCENE_MAX_SHADED_LIGHTS];
	/* The frame's batches and their instance records. */
	AeronScenePbrBatch*          pbr_batches;
	uint32_t                     pbr_batch_count;
	uint32_t                     pbr_batch_cap;
	AeronScenePbrInstanceRecord* instance_record_staging;
	uint32_t                     instance_record_staging_cap;
	AeronBuffer*                 instance_record_buffer;
	uint32_t                     instance_record_buffer_cap;
	int                          storage_ready;
	int                          storage_error_logged;

	/* Clustered-forward point-light allocation. */
	AeronSceneClusteredLightDesc cluster_desc;
	AeronSceneClusterUniformGPU  cluster_uniform;
	AeronBuffer*                 cluster_data_buffer;
	uint32_t                     cluster_data_buffer_cap;
	AeronComputePipeline*        cluster_build_pipeline;
	float                        cluster_far_z;
	float                        cluster_near_z;
	uint32_t                     cluster_far_shrink_frames;
	uint32_t                     cluster_count;
	int                          cluster_active;
	int                          cluster_tried;
	int                          cluster_ready;

	/* Compact receiver-local mesh overlays (decals, highlights, etc.). */
	AeronSceneMeshOverlayEntry   overlays[AERON_SCENE_MAX_MESH_OVERLAYS];
	uint32_t                     overlay_count;
	uint32_t                     overlays_dropped;
	AeronSceneMeshOverlayVertex* overlay_vertices;
	uint32_t                     overlay_vertex_count;
	uint32_t                     overlay_vertex_cap;
	AeronBuffer*                 overlay_vb;
	uint32_t                     overlay_vb_cap;
	int                          overlay_frame_ready;
	int                          overlay_tried;
	AeronShader*                 overlay_vs;
	AeronShader*                 overlay_fs;
	AeronShader*                 overlay_array_fs;
	AeronGraphicsPipeline*       overlay_pipes[3][3];
	/* The images of all projected overlays in this frame, and the shaders
	 * and pipelines that draw them. */
	AeronSceneMeshProjection* overlay_projections;
	uint32_t                  overlay_projection_count;
	uint32_t                  overlay_projection_cap;
	AeronShader*              overlay_projected_vs;
	/* One fragment shader per number of images in a pass. */
	AeronShader*           overlay_projected_fs[AERON_SCENE_MESH_PROJECTIONS_MAX];
	AeronGraphicsPipeline* overlay_projected_pipes[AERON_SCENE_MESH_PROJECTIONS_MAX][3]; /* [images - 1][cull] */
	AeronGraphicsPipeline*       overlay_array_pipes[3][3]; /* [blend][cull], 2D array textures */
	/* Lit overlays (AeronSceneMeshOverlayDesc.lit), for 2D and array
	 * textures. */
	AeronShader*           overlay_lit_fs;
	AeronShader*           overlay_lit_array_fs;
	AeronGraphicsPipeline* overlay_lit_pipes[3][3];
	AeronGraphicsPipeline* overlay_lit_array_pipes[3][3];

	/* Post stack (post.c). */
	AeronScenePostDesc     post;
	AeronSceneTemporalDesc temporal;
	AeronTemporalMode      temporal_active_mode;
	uint64_t               temporal_phase;
	float                  view_space_to_meters;
	float                  temporal_jitter[2];
	int                    temporal_tried;
	int                    temporal_active;
	AeronTemporalUpscaler* temporal_upscaler;
	AeronRenderTarget*     temporal_depth_rt;
	AeronRenderTarget*     temporal_output_rt;
	int                    temporal_output_allocation_failed;
	AeronShader*           temporal_sky_velocity_ps;
	AeronGraphicsPipeline* temporal_sky_velocity_pipeline;
	AeronShader*           temporal_copy_ps;
	AeronGraphicsPipeline* temporal_copy_pipeline;
	AeronSampler*          temporal_copy_sampler;
	/* The camera exposure (AeronScene_SetExposure, or the meter's newest
	 * readout), and exposure.c's state: the 1x1 texture that holds it on
	 * the GPU, the meter's settings, pipelines, buffers and readback. */
	float                     exposure;
	AeronTexture*             exposure_tex;
	float                     exposure_uploaded;
	int                       exposure_metered;
	int                       exposure_snap;
	int                       exposure_meter_failed;
	uint64_t                  exposure_last_us;
	AeronSceneAutoExposure    exposure_settings;
	AeronComputePipeline*     exposure_histogram_pipeline;
	AeronComputePipeline*     exposure_adapt_pipeline;
	AeronSampler*             exposure_sampler;
	AeronBuffer*              exposure_bins;
	AeronBuffer*              exposure_state;
	AeronBufferReadback*      exposure_readback;
	AeronSceneExposureReadout exposure_readout;
	int                       exposure_readout_valid;
	/* AeronScene_SetImageRadiance. */
	float              image_radiance;

	/* AeronScene_SetEmissiveLightSettings. */
	AeronSceneEmissiveLightSettings emissive_light;

	float              mb_prev_view_proj[16];
	float              mb_prev_ori[4]; /* previous frame's camera orientation (rotation gate) */
	int                mb_velocity_regen;
	int                mb_velocity_valid;
	AeronRenderTarget* scene_rt_out; /* color_rt or mb_rt after Render */
	int                scene_rt_out_borrowed;
	int                post_ssao_tried;
	int                post_mb_tried;
	AeronShader*       fullscreen_vs;       /* scene_fullscreen_quad.vert, shared */
	AeronSampler*      post_point_sampler;  /* NEAREST clamp (depth/velocity) */
	AeronSampler*      post_linear_sampler; /* LINEAR clamp (ao/color) */
	/* Half-resolution SSAO + opaque directional-shadow visibility. */
	AeronShader*           ssao_ps;
	AeronShader*           ssao_receiver_local_ps; /* receiver-local shadow, G only */
	AeronShader*           ssao_blur_ps;
	AeronShader*           ssao_blur_lq_ps;
	AeronGraphicsPipeline* ssao_pipeline;
	AeronGraphicsPipeline* ssao_receiver_local_pipeline;
	AeronGraphicsPipeline* ssao_blur_pipeline;
	AeronGraphicsPipeline* ssao_blur_lq_pipeline;
	AeronRenderTarget*     ao_rt;
	AeronRenderTarget*     ao_blur_rt;
	int                    ao_rt_w, ao_rt_h;
	/* GTAO's depth levels: view-space depth at 1/2 to 1/16 of the depth
	 * buffer's size, in four mips (scene_ssao_depth_mips.comp). */
	AeronComputePipeline* ssao_depth_mips_pipeline;
	AeronTexture*         ao_depth_mips;
	/* GTAO's history (scene_ssao_history.frag): for each view, two targets
	 * that take turns, the one to read, and the frame that wrote it (0:
	 * none). */
	AeronShader*           ssao_history_ps;
	AeronGraphicsPipeline* ssao_history_pipeline;
	AeronRenderTarget*     ao_history[AERON_MAX_VIEWS][2];
	int                    ao_history_read[AERON_MAX_VIEWS];
	uint64_t               ao_history_frame[AERON_MAX_VIEWS];
	/* The temporal upscaler's jitter of the frame that wrote it, in UV. */
	float ao_history_jitter[AERON_MAX_VIEWS][2];
	/* Counts the frames, from 1; it varies GTAO's noise. */
	uint64_t ao_frame;
	/* Nonzero when the prepass wrote the motion vectors this frame. */
	int                    ao_velocity_fresh;
	AeronTexture*          ssao_noise_tex;
#ifdef AERON_DEBUG_UI
	int                    post_ssao_debug_tried;
	AeronShader*           ssao_debug_ps;
	AeronGraphicsPipeline* ssao_debug_pipeline;
#endif
	/* Motion blur */
	AeronShader*           mb_camera_fill_ps;
	AeronShader*           mb_velocity_viz_ps;
	AeronShader*           mb_reconstruct_ps;
	AeronShader*           mb_neighbormax_ps;
	AeronGraphicsPipeline* mb_camera_fill_pipeline;
	AeronGraphicsPipeline* mb_velocity_viz_pipeline;
	AeronGraphicsPipeline* mb_velocity_viz_output_pipeline;
	AeronComputePipeline*  mb_fsr_tilemax_pipeline;
	AeronComputePipeline*  mb_tilemax_compute_pipeline;
	AeronGraphicsPipeline* mb_reconstruct_pipeline;
	AeronGraphicsPipeline* mb_neighbormax_pipeline;
	AeronRenderTarget*     velocity_rt;
	int                    mb_temporal_motion_valid;
	/* Reductions remain valid while the retained motion field is unchanged. */
	int                mb_tile_valid;
	int                mb_neighbor_valid;
	AeronRenderTarget* mb_rt;
	AeronRenderTarget* mb_tile_rt;
	AeronRenderTarget* mb_neighbor_rt;
	int                mb_tile_w, mb_tile_h;
	int                mb_tile_size;

	/* Batched billboards (billboards3d.c). Entry array +
	 * CPU vertex scratch grow by doubling from the first AddBillboard;
	 * pipelines/shaders on first Render with entries. */
	AeronSceneBb3dEntry*   bb_entries;
	int                    bb_count;
	int                    bb_capacity; /* grows by doubling */
	int                    bb_dropped;
	void*                  bb_verts; /* Bb3dVert scratch, entries*12 */
	AeronBuffer*           bb_vb;
	uint32_t               bb_vb_cap;
	int                    bb_tried;
	AeronShader*           bb_vs;
	AeronShader*           bb_fs;
	AeronShader*           bb_vel_vs;
	AeronShader*           bb_vel_fs;
	AeronGraphicsPipeline* bb_pipes[3]; /* [AeronSceneBillboardBlend] */
	AeronGraphicsPipeline* bb_vel_pipe;
	AeronGraphicsPipeline* bb_temporal_vel_pipe;
	AeronShader*           bb_star_fs;
	AeronGraphicsPipeline* bb_star_pipe; /* SKY stage, PMA blend */
	AeronSampler*          bb_sampler;
	uint32_t               bb_frame_verts; /* built this frame */
	int                    bb_frame_has_vel;
	/* LENS stage (lazily built on first lens entry; games that never
	 * submit one pay nothing). */
	int                    bb_lens_tried;
	AeronShader*           bb_lens_vs;
	AeronShader*           bb_lens_fs;
	AeronGraphicsPipeline* bb_lens_pipes[3]; /* [AeronSceneBillboardBlend] */
	AeronSampler*          bb_depth_sampler; /* NEAREST clamp */
	int                    bb_frame_has_lens;

	/* The procedural lens flare. The elements persist; the
	 * flare is set each frame and reset by Begin. The pipelines and
	 * buffers are built by AeronScene_PrepareLensFlares or on the first
	 * frame with a flare. */
	AeronSceneLensFlareElement flare_elements[AERON_SCENE_LENS_FLARE_MAX_ELEMENTS];
	uint32_t                   flare_element_count;
	uint32_t                   flare_shape_end[4]; /* this frame's packed elements, by shape */
	AeronSceneLensFlareDesc    flare;
	int                        flare_set;
	int                        flare_frame;     /* drawn this frame */
	float                      flare_center[2]; /* render pixels, jittered */
	float                      flare_radius;    /* render pixels */
	float                  flare_disc[3]; /* centre and radius, flare units of the output, without jitter */
	float                  flare_depth;
	int                    flare_tried;
	AeronComputePipeline*  flare_visibility_pipe;
	AeronSampler*          flare_depth_sampler;
	AeronSampler*          flare_depth_compare_sampler;
	AeronShader*           flare_vs;
	AeronShader*           flare_fs;
	AeronGraphicsPipeline* flare_pipe;
	AeronShader*           flare_smooth_fs;
	AeronGraphicsPipeline* flare_smooth_pipe;
	AeronRenderTarget*     flare_smooth_rt; /* halos and discs, half the output's size */
	AeronSampler*          flare_smooth_sampler;
	AeronBuffer*           flare_visibility; /* one float4, x = visible part */
	AeronBuffer*           flare_element_buffer;

	/* Sky cube (AeronScene_SetSkyEnvironment). Cube pointer + basis + exposure
	 * are per-frame (reset by Begin); shaders/pipelines are lazily
	 * created on the first Render with a sky and kept. Two pipeline
	 * variants mirror the color-pass RT layouts (normal RT riding along
	 * write-masked vs single target). */
	AeronTexture*          sky_cube; /* borrowed for the frame; NULL = no sky */
	float                  sky_world_to_cube[9];
	float                  sky_exposure;
	int                    sky_tried;
	AeronShader*           sky_vs;
	AeronShader*           sky_fs;
	AeronGraphicsPipeline* sky_pipe;
	/* Overlay cube of the sky's environment, drawn after the SKY
	 * billboards; per frame like sky_cube. Its shader and pipeline are
	 * built the first time an overlay is drawn. */
	AeronTexture*          sky_overlay; /* borrowed for the frame; NULL = no overlay */
	float                  sky_overlay_world_to_cube[9];
	int                    sky_overlay_tried;
	AeronShader*           sky_overlay_fs;
	AeronGraphicsPipeline* sky_overlay_pipe;

	/* Fog (AeronScene_SetFog); reset by Begin. The pass over the sky is
	 * built the first time it is drawn. */
	AeronSceneFogDesc      fog;
	int                    fog_set;
	/* From AeronScene_SetFog: the fog's density per world unit, the density
	 * that clouds add, how much of the sky the fog covers, and where the fog
	 * stops (0: never). */
	float                  fog_density;
	float                  fog_cloud_extra;
	float                  fog_sky_opacity;
	float                  fog_range;
	int                    fog_sky_tried;
	AeronShader*           fog_sky_fs;
	AeronGraphicsPipeline* fog_sky_pipe;
	/* The fog volume (fog.c): the integrated volume and the one at twice
	 * its resolution across the view that the draws read, shared by the
	 * views, and the placeholder they read without a volume;
	 * the cloud noise and its samplers; and each view's lit cells for this
	 * frame and the previous one. `fog_volume_active` is set for the view
	 * being rendered. */
	AeronTexture*         fog_volume;
	AeronTexture*         fog_volume_fine;
	/* This frame's spot lights, before they are averaged over frames. */
	AeronTexture*         fog_spot;
	AeronTexture*         fog_volume_placeholder;
	AeronTexture*         fog_noise;
	AeronSampler*         fog_noise_sampler;
	AeronSampler*         fog_history_sampler;
	AeronSceneFogHistory  fog_history[AERON_MAX_VIEWS];
	uint32_t              fog_volume_dims[3];
	int                   fog_volume_tried;
	int                   fog_volume_failed;
	AeronComputePipeline* fog_light_pipe;
	AeronComputePipeline* fog_integrate_pipe;
	AeronComputePipeline* fog_upsample_pipe;
	AeronComputePipeline* fog_spot_pipe;
	int                   fog_volume_active;

	/* Sky-sun discs (AeronScene_AddSkySun); reset by Begin. Sprite suns
	 * go through the SKY billboards instead. */
	AeronSceneSkySun       sky_suns[AERON_SCENE_MAX_SKY_SUNS];
	int                    sky_sun_count;
	int                    sky_sun_tried;
	AeronShader*           sky_sun_vs;
	AeronShader*           sky_sun_fs;
	AeronGraphicsPipeline* sky_sun_pipe;

	/* PBR material class (pbr.c), lazily initialized on the first frame that
	 * requires mesh or geometry-backed post-processing. */
	int pbr_tried;
	int pbr_debug_views;
	/* AeronScene_SetBackfaceFill; on by default. */
	int backface_fill;
	/* AeronScene_SetScreenSources; reset by Begin. The frame is uploaded
	 * with the per-frame storage and its buffer stands in for meshes
	 * without screen rectangles. */
	AeronTexture*         screen_graphics;
	AeronTexture*         screen_text;
	AeronSceneScreenFrame screen_frame;
	AeronBuffer*          screen_frame_buffer;
	uint32_t              screen_frame_buffer_cap;
	/* The screen layer (AeronScene_ScreenLayer) at render size, and its
	 * multisampled target with MSAA; made on first use, released with the
	 * scene's targets. `screen_layer_active` is set by Render when the
	 * frame draws into it. */
	AeronRenderTarget* screen_layer_rt;
	AeronRenderTarget* screen_layer_msaa_rt;
	int                screen_layer_active;
	int                screen_layer_warned;
	/* Debug material override (AeronScene_SetPbrDebugMaterial): enabled,
	 * metallic, roughness, 0. Reset by Begin. */
	float pbr_debug_material[4];
	/* Immutable world samplers for OFF/Native AA/Quality/Balanced/Performance.
	 * pbr_sampler and mesh_sampler select the active entries. The mesh
	 * (model atlas) samplers always exist: the game's mesh sampler, or the
	 * world sampler, with REPEAT addressing. */
	AeronSampler* pbr_samplers[AERON_TEMPORAL_PERFORMANCE + 1];
	AeronSampler* pbr_sampler;
	AeronSampler* mesh_sampler_source; /* borrowed identity; caller retains ownership */
	AeronSampler* mesh_samplers[AERON_TEMPORAL_PERFORMANCE + 1];
	AeronSampler* mesh_sampler;
	AeronShader*  pbr_vs;
	AeronShader*  pbr_prepass_vs;
	AeronShader*  pbr_prepass_mask_vs;
	AeronShader*  pbr_prepass_stamp_vs;
	AeronShader*  pbr_fs;
	AeronShader*  pbr_mask_fs;
	AeronShader*  pbr_blend_fs;
	AeronShader*  pbr_screen_fs;
	AeronShader*  pbr_mask_screen_fs;
	/* The colour shaders with image-based lighting, used while an
	 * environment is selected (pbr_environment_set). */
	AeronShader* pbr_ibl_fs;
	AeronShader* pbr_mask_ibl_fs;
	AeronShader* pbr_blend_ibl_fs;
	AeronShader* pbr_screen_ibl_fs;
	AeronShader* pbr_mask_screen_ibl_fs;
#ifdef AERON_DEBUG_UI
	int          pbr_debug_tried;
	AeronShader* pbr_debug_fs;
	AeronShader* pbr_mask_debug_fs;
#endif
	AeronShader* pbr_prepass_fs;
	AeronShader* pbr_prepass_mask_fs;
	AeronShader* pbr_msaa_depth_vs;
	AeronShader* pbr_msaa_depth_mask_vs;
	AeronShader* pbr_msaa_depth_fs;
	AeronShader* pbr_msaa_depth_mask_fs;
	AeronShader* pbr_backface_vs;
	AeronShader* pbr_backface_fs;
	/* Pipeline matrix: kind x cull mode. Cull-NONE variants are created
	 * by Ensure (the long-standing behavior); other cull modes are
	 * created lazily on first use (per-instance cull_mode). */
	AeronShader*           pbr_prepass_stamp_fs;
	AeronShader*           pbr_prepass_stamp_screen_fs;
	AeronGraphicsPipeline* pbr_pipes[AERON_PBR_PIPE_KIND_COUNT][3];
	/* Colour kinds with image-based lighting, created on first use. */
	AeronGraphicsPipeline* pbr_ibl_pipes[AERON_PBR_PIPE_KIND_COUNT][3];
#ifdef AERON_DEBUG_UI
	AeronGraphicsPipeline* pbr_debug_pipes[AERON_PBR_PIPE_KIND_COUNT][3];
#endif
	/* Material animation (AeronScene_SetEffectAtlas): the atlas, the
	 * animation time, and the colour shaders with animation, loaded on
	 * first use, by [detail layers][image-based lighting][plain, mask,
	 * blend, screen, mask screen], and their pipelines by [detail
	 * layers][image-based lighting][kind][cull]. The shaders with detail
	 * layers (`_details`) draw only meshes with details. */
	AeronEffectAtlas*      effect_atlas;
	float                  animation_time;
	int                    pbr_anim_tried[2];
	AeronShader*           pbr_anim_vs;
	AeronShader*           pbr_anim_fs[2][2][5];
	AeronGraphicsPipeline* pbr_anim_pipes[2][2][AERON_PBR_PIPE_KIND_COUNT][3];
	/* Probe variants by [animation: none, animation, animation with detail
	 * layers][plain, mask, blend, then the floor's mirrored view's plain and
	 * mask], loaded on first use (the ones with detail layers separately),
	 * and their pipelines by [animation][kind][cull]. */
	/* The `_list` shaders: versions of the colour shaders for instances
	 * that have a light list. The shaders are indexed by [family][plain,
	 * mask, blend, screen, mask screen], and each family is loaded on first
	 * use. The pipelines are indexed by [family][kind][cull]
	 * (pbr_list_pipeline). */
	int                    pbr_list_tried[AERON_PBR_LIST_FAMILY_COUNT];
	AeronShader*           pbr_list_fs[AERON_PBR_LIST_FAMILY_COUNT][5];
	AeronGraphicsPipeline* pbr_list_pipes[AERON_PBR_LIST_FAMILY_COUNT][AERON_PBR_PIPE_KIND_COUNT][3];
	int                    pbr_probe_tried[2];
	AeronShader*           pbr_probe_fs[3][5];
	AeronGraphicsPipeline* pbr_probe_pipes[3][AERON_PBR_PIPE_KIND_COUNT][3];
	/* The vertex shaders for batches, loaded when the first batch pipeline
	 * is created (AeronScenePbr_Ensure creates some), and the batch
	 * pipelines for the blend kinds and the velocity stamp, indexed by
	 * [image-based lighting][kind][cull]. */
	int                    pbr_instanced_tried;
	AeronShader*           pbr_instanced_vs;
	AeronShader*           pbr_instanced_stamp_vs;
	AeronGraphicsPipeline* pbr_instanced_pipes[2][AERON_PBR_PIPE_KIND_COUNT][3];
	/* Shaders for emission batches, loaded by AeronScenePbr_Ensure with
	 * the other PBR shaders, and their pipelines for the two blend kinds,
	 * indexed by [kind][cull]. */
	AeronShader*           pbr_emission_vs;
	AeronShader*           pbr_emission_fs;
	AeronGraphicsPipeline* pbr_emission_pipes[AERON_PBR_PIPE_KIND_COUNT][3];
	/* The velocity-stamp vertex shader for these batches, and its pipelines
	 * indexed by cull mode. */
	AeronShader*           pbr_emission_stamp_vs;
	AeronGraphicsPipeline* pbr_emission_stamp_pipes[3];
	/* The shaders of their bloom draw (AeronScene_DrawEmissionBloom), and
	 * its pipelines indexed by cull mode. */
	AeronShader*           pbr_emission_bloom_vs;
	AeronShader*           pbr_emission_bloom_fs;
	AeronGraphicsPipeline* pbr_emission_bloom_pipes[3];
	/* Nearest and clamped, for the scene's depth. */
	AeronSampler* pbr_emission_bloom_depth_sampler;

	/* view_area.c */
	AeronSceneViewArea     view_areas[AERON_MAX_VIEWS];
	int                    view_area_active; /* this frame's views were given meshes */
	int                    view_area_dirty;  /* the vertex buffer must be filled again */
	AeronBuffer*           view_area_vb;
	uint32_t               view_area_vb_vertices;
	AeronShader*           hidden_area_vs;
	AeronShader*           hidden_area_ps;
	AeronGraphicsPipeline* hidden_area_prepass_pipeline;
	AeronGraphicsPipeline* hidden_area_color_pipeline;

	/* volume_effect.c: the frame's explosions and their GPU objects */
	struct AeronSceneVolumeFx* volume_fx;
	/* sprites.c: the frame's six-way sprites and their GPU objects */
	struct AeronSceneSpritesFx* sprites_fx;
	/* particles.c: the frame's particle rings and their GPU objects */
	struct AeronSceneParticlesFx* particles_fx;
	/* the sprites' and the particles' shared colour target and its composite (effects_target.c) */
	struct AeronSceneEffectsTarget* effects_target;
	/* ribbons.c: the frame's ribbons and their GPU objects */
	struct AeronSceneRibbonsFx* ribbons_fx;
};

/* Shared small helpers (util.c). */
AeronShader* AeronSceneInternal_CompileShader(const char* name, AeronShaderStage stage, uint32_t samplers,
											  uint32_t ubs, uint32_t sbs);
/* The same, for a shader that declares `storage_textures` read-only storage
 * textures: the fog volume first when it reads it (AeronSceneFogVolume_Bind,
 * slot 0), then the effects' three opacity targets when it reads them
 * (AeronSceneEffects_BindOpacity). */
AeronShader* AeronSceneInternal_CompileFogShader(const char* name, AeronShaderStage stage, uint32_t samplers,
												 uint32_t ubs, uint32_t sbs, int storage_textures);
AeronRenderTarget*  AeronSceneInternal_CreateColorRt(AeronTextureFormat fmt, int w, int h,
													 const char* debug_name);
AeronBlendStateDesc AeronSceneInternal_BlendOpaque(void);
AeronTexture*       AeronSceneInternal_WhiteTexture(void);
AeronTexture*       AeronSceneInternal_WhiteCubeTexture(void);
AeronTexture*       AeronSceneInternal_WhiteArrayTexture(void);
/* Process-shared 1x1 texture of zeros, bound where a model has no
 * lightmap. */
AeronTexture* AeronSceneInternal_ZeroTexture(void);
/* Process-shared split-sum BRDF table: 64x64 RG16F, u = N.V, v = perceptual
 * roughness, (A, B) with F = F0 * A + B. Generated once on the CPU. */
AeronTexture*              AeronSceneInternal_BrdfLutTexture(void);
const AeronSceneMeshTable* AeronScenePbr_IdentityTable(void);
/* Prepares and uploads the data that all views of the frame share. It
 * builds the mesh tables, culls the instances, picks their levels of detail,
 * sorts them, builds the batches and merges the spot lights. */
int AeronSceneStorage_Prepare(struct AeronScene3D* s, AeronCommandBuffer* cmd);
/* Sorts and uploads the lights for the current view. */
int  AeronSceneStorage_PrepareView(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronSceneStorage_Release(struct AeronScene3D* s);
/* float4 base of a shadow caster's mesh table, and its packed component count. */
uint32_t AeronSceneStorage_ShadowTableBase(const struct AeronScene3D* s, uint16_t encoded_caster,
										   uint32_t* component_count);

/* clustered_lights.c */
int  AeronSceneClusteredLights_Ensure(struct AeronScene3D* s);
int  AeronSceneClusteredLights_Build(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronSceneClusteredLights_Bind(struct AeronScene3D* s, AeronRenderPass* pass);
void AeronSceneClusteredLights_Release(struct AeronScene3D* s);

/* Probe occlusion (probe_occlusion.c). Update rebuilds the grids where an
 * occluder changed, before the visibility pass and the colour passes read
 * them; it switches the feature off rather than fail the frame. */
void AeronSceneProbeOcclusion_Update(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronSceneProbeOcclusion_Release(struct AeronScene3D* s);
/* The occupancy (the visibility pass's cone) and the grid (the probe
 * shaders); a 1x1x1 placeholder while inactive. */
AeronTexture* AeronSceneProbeOcclusion_Occupancy(struct AeronScene3D* s);
AeronTexture* AeronSceneProbeOcclusion_Grid(struct AeronScene3D* s);
AeronSampler* AeronSceneProbeOcclusion_Sampler(struct AeronScene3D* s);
/* The lighting block's occlusion fields for probe set `set` (only the first
 * has a grid). */
void AeronSceneProbeOcclusion_LightingFields(const struct AeronScene3D* s, int set, float origin[4],
											 float dims[4]);
/* World to occupancy cells (rows), the occupancy's cells along x, y, z
 * (w = 1 while active) and, for the visibility pass's cone, up to
 * AERON_SCENE_OCCLUSION_CONE_BOXES boxes in cells holding the occluders
 * grown by a coarse cell (lo, hi; lo.w = 1 when used). */
#define AERON_SCENE_OCCLUSION_CONE_BOXES 4
void AeronSceneProbeOcclusion_OccupancyMapping(const struct AeronScene3D* s, float rows[3][4], float dims[4],
											   float boxes[AERON_SCENE_OCCLUSION_CONE_BOXES * 2][4]);

/* The floor's reflection (planar_reflection.c). Render draws the mirrored
 * view and its mips, before the visibility pass; it switches the feature
 * off rather than fail the frame. */
void AeronScenePlanarReflection_Render(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronScenePlanarReflection_Release(struct AeronScene3D* s);

/* The area meshes of a headset's eyes (view_area.c). Reset says that the
 * frame has no mesh, and SetView gives one view's meshes. Prepare fills the
 * vertex buffer when a mesh changed. DrawHidden writes the current view's
 * hidden-area mesh at the near depth; `color_pass` picks the pipeline of the
 * colour pass or of the depth prepass. The full-screen passes get the
 * visible-area mesh from AeronScene_FullscreenMesh. */
void AeronSceneViewArea_Reset(struct AeronScene3D* s);
void AeronSceneViewArea_SetView(struct AeronScene3D* s, int view, const AeronSceneViewDesc* desc);
int  AeronSceneViewArea_Prepare(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronSceneViewArea_DrawHidden(struct AeronScene3D* s, AeronRenderPass* pass, int color_pass);
void AeronSceneViewArea_Release(struct AeronScene3D* s);
/* The reflection the floor reads (a placeholder while inactive), and the
 * lighting block's floor fields for probe set `set` drawing an instance
 * that is (`receiver`) or is not its owner. */
AeronTexture* AeronScenePlanarReflection_Image(struct AeronScene3D* s);
AeronSampler* AeronScenePlanarReflection_Sampler(struct AeronScene3D* s);
void AeronScenePlanarReflection_LightingFields(const struct AeronScene3D* s, int set, int receiver,
											   float rect[4], float params[4], float eye[4], float screen[4]);

/* pbr.c */
int AeronScenePbr_Ensure(struct AeronScene3D* s);
/* Returns whether the emission shader can be used this frame: its shaders
 * loaded and no debug view is on. */
int AeronScenePbr_EmissionAvailable(const struct AeronScene3D* s);
/* Creates the colour pipelines for AeronScene_PrepareMesh. */
int  AeronScenePbr_PrepareMesh(struct AeronScene3D* s, const AeronSceneMesh* mesh, AeronCullMode cull);
void AeronScenePbr_Release(struct AeronScene3D* s);
/* Pipeline for (kind, cull), lazily created; NULL on create failure.
 * Falls back to the cull-NONE variant if the requested cull mode
 * cannot be built. */
AeronGraphicsPipeline* AeronScenePbr_Pipeline(struct AeronScene3D* s, int kind, AeronCullMode cull);
/* Draw every submitted instance with the `pipe_kind` variant matching
 * each instance's cull_mode (rebinds only when it changes; instances
 * are typically uniform). `depth_only` skips the fragment-side binds
 * the prepass FS doesn't consume. */
int AeronScenePbr_DrawInstances(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass,
								int pipe_kind, int depth_only, int velocity, AeronTexture* ao_tex);
/* `layer` 0 draws the alpha-BLEND ranges into the scene, without the
 * screens of the instances that go to the screen layer this frame; 1 draws
 * only those screens, into the layer. */
int AeronScenePbr_DrawTransparentInstances(struct AeronScene3D* s, AeronRenderPass* pass, int pipe_kind,
										   AeronTexture* ao_tex, int layer);
/* Draws the culled faces of every single-sided instance's opaque range in
 * a dark color where no front face covers them (AeronScene_SetBackfaceFill).
 * Call after the opaque draws, in the same pass. */
int AeronScenePbr_DrawBackfaceFill(struct AeronScene3D* s, AeronRenderPass* pass);

/* Where and how AeronScene_DrawEmissionBloom draws, in its target. */
typedef struct AeronSceneEmissionBloomDraw {
	/* The scene's output viewport, in target pixels. */
	AeronRectI viewport;
	/* A target pixel at p lies over the depth texture's coordinate
	 * p * xy + zw (scene_pbr_emission_widen.hlsli). */
	float depth_map[4];
	/* The minimum width, in render pixels. */
	float min_width_px;
	/* The multiple of the emission that is added: bloom - scale. */
	float scale;
} AeronSceneEmissionBloomDraw;

/* Draws the emission batches of the last render into `pass`, with the
 * settings `p`, as `draw` describes. AeronScene_DrawEmissionBloom calls it
 * once it has checked that there is something to draw. */
int AeronScenePbr_DrawEmissionBloom(struct AeronScene3D* s, AeronRenderPass* pass,
									const AeronSceneEmissionParams*    p,
									const AeronSceneEmissionBloomDraw* draw);

/* directional_shadow.c */
int AeronSceneDirectionalShadow_Prepare(struct AeronScene3D* scene);
/* Gives the shadow uniforms the camera of the current view. The shadow maps
 * themselves are prepared once for all the views. */
void AeronSceneDirectionalShadow_EnterView(struct AeronScene3D* scene);
int  AeronSceneDirectionalShadow_Render(struct AeronScene3D* scene, AeronCommandBuffer* command_buffer);
/* Draws the casters' depth (encoded as the shadow lists: an instance index,
 * or AERON_SCENE_SHADOW_ONLY_BASE plus a shadow-only index) with `view_proj`
 * into the current depth pass, both faces: what is nearest whichever way it
 * faces (probe_occlusion.c's views). 0 when the caster shaders do not load. */
int  AeronSceneDirectionalShadow_DrawDepth(struct AeronScene3D* scene, AeronRenderPass* pass,
										   const float view_proj[16], const uint16_t* casters,
										   uint16_t caster_count);
/* Binds the shadow block and the comparison texture (slot 5) for the PBR
 * colour shaders. With `raw_depth`, also the raw depth (slot 6), which only
 * the debug shaders read; the others have the emissive light's lightmap
 * there. */
void AeronSceneDirectionalShadow_Bind(struct AeronScene3D* scene, AeronRenderPass* render_pass,
									  int raw_depth);
/* As AeronSceneDirectionalShadow_Bind with the raw depth, with the
 * comparison and depth textures at other fragment sampler slots. */
void AeronSceneDirectionalShadow_BindAt(struct AeronScene3D* scene, AeronRenderPass* render_pass,
										uint32_t comparison_slot, uint32_t depth_slot);
/* As AeronSceneDirectionalShadow_Bind, with the map that `shadow_flags`
 * choose. */
void AeronSceneDirectionalShadow_BindForInstance(struct AeronScene3D* scene, AeronRenderPass* render_pass,
												 uint8_t shadow_flags, int raw_depth);
void AeronSceneDirectionalShadow_BindScreen(struct AeronScene3D* scene, AeronRenderPass* render_pass);

/* How the screen pass shades receiver-local pixels: from the cascades
 * (the map is unused), from their own map (bound by
 * BindScreenReceiverLocal for a second pass), or unshadowed (the map is
 * owned but empty). */
enum {
	AERON_SHADOW_RECEIVER_LOCAL_CASCADES = 0,
	AERON_SHADOW_RECEIVER_LOCAL_MAP,
	AERON_SHADOW_RECEIVER_LOCAL_UNSHADOWED,
};

int  AeronSceneDirectionalShadow_ReceiverLocalMode(const struct AeronScene3D* scene);
void AeronSceneDirectionalShadow_BindScreenReceiverLocal(struct AeronScene3D* scene,
														 AeronRenderPass*     render_pass);
void AeronSceneDirectionalShadow_BindDisabled(struct AeronScene3D* scene, AeronRenderPass* render_pass);
int  AeronSceneDirectionalShadow_DebugVisualize(struct AeronScene3D* scene,
												AeronCommandBuffer*  command_buffer);
void AeronSceneDirectionalShadow_Release(struct AeronScene3D* scene);
/* The fog's shadow map for the fog's light pass (scene_fog_light.comp): its
 * matrix and params (x: 1 when it was drawn this frame, y: the depth bias).
 * Without a map, it returns the fallback map, which the pass doesn't read. */
AeronTexture* AeronSceneDirectionalShadow_FogMap(struct AeronScene3D* scene, float view_proj[16],
												 float params[4]);

/* billboards3d.c — the batched AddBillboard machinery.
 * Prepare builds + uploads the frame VB (copy pass; call before any
 * render pass opens) and lazily creates pipelines; DrawStage records
 * one stage's batches into the open color pass; DrawVelocity stamps
 * OVERLAY entries carrying prev corners into the 2-RT velocity
 * prepass. All are cheap no-ops with zero entries. */
int  AeronSceneBb3d_Prepare(struct AeronScene3D* s, AeronCommandBuffer* cmd);
int  AeronSceneBb3d_Ensure(struct AeronScene3D* s);
void AeronSceneBb3d_DrawStage(struct AeronScene3D* s, AeronRenderPass* pass, AeronSceneBillboardStage stage);
void AeronSceneBb3d_DrawVelocity(struct AeronScene3D* s, AeronRenderPass* pass);
/* Draw the LENS-stage entries (per-entry draws — the anchor rides a
 * per-draw uniform; entry counts are tiny). `pass` must have NO depth
 * attachment: the VS samples the scene depth texture. */
void AeronSceneBb3d_DrawLens(struct AeronScene3D* s, AeronRenderPass* pass);
void AeronSceneBb3d_Release(struct AeronScene3D* s);

/* The procedural lens flare. */
int  AeronSceneLensFlare_Prepare(struct AeronScene3D* s, AeronCommandBuffer* cmd);
int  AeronSceneLensFlare_Visibility(struct AeronScene3D* s, AeronCommandBuffer* cmd);
int  AeronSceneLensFlare_DrawSmooth(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronSceneLensFlare_Draw(struct AeronScene3D* s, AeronRenderPass* pass);
void AeronSceneLensFlare_Release(struct AeronScene3D* s);

/* mesh_overlay.c */
int AeronSceneMeshOverlay_Prepare(struct AeronScene3D* scene, AeronCommandBuffer* command_buffer);
/* Draws the overlays after the opaque instances. `visibility` is the
 * visibility pass's output that the opaque instances read, or NULL without
 * one; lit overlays then take the key light's shadow from the shadow map. */
void AeronSceneMeshOverlay_Draw(struct AeronScene3D* scene, AeronRenderPass* render_pass,
								AeronTexture* visibility);
void AeronSceneMeshOverlay_Release(struct AeronScene3D* scene);

/* post.c */
int  AeronScenePost_EnsureSsao(struct AeronScene3D* s);
int  AeronScenePost_EnsureMb(struct AeronScene3D* s);
void AeronScenePost_Release(struct AeronScene3D* s);
/* The half-resolution visibility passes: AO when `ao_enabled` (else R is
 * 1) and the opaque receivers' directional shadow, then their blur. */
int AeronScenePost_RunSsao(struct AeronScene3D* s, AeronCommandBuffer* cmd, int ao_enabled);
int AeronScenePost_DebugVisualizeSsao(struct AeronScene3D* s, AeronCommandBuffer* cmd);
int AeronScenePost_MbPrepareTemporalMotion(struct AeronScene3D* s, AeronCommandBuffer* cmd);
int AeronScenePost_MbVisualizeTemporal(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronTexture* motion,
									   int direct_fsr_motion);
int AeronScenePost_MbResolve(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderTarget* color,
							 AeronTexture* velocity, int direct_fsr_motion);
/* Writes the scene's exposure texture: runs the image meter, or uploads the
 * fixed exposure (exposure.c). Before FSR, with no pass open. */
int  AeronSceneExposure_Update(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronSceneExposure_Release(struct AeronScene3D* s);
int  AeronSceneTemporal_Ensure(struct AeronScene3D* s);
void AeronSceneTemporal_Release(struct AeronScene3D* s);
int  AeronSceneTemporal_Dispatch(struct AeronScene3D* s, AeronCommandBuffer* cmd,
								 int update_retained_motion_vectors);
int  AeronSceneTemporal_EnsureMutableOutput(struct AeronScene3D* s, AeronCommandBuffer* cmd);
/* Creates a pipeline for a full-screen pass (fullscreen_mesh.c). It fills
 * the primitive type and the vertex input of `desc`, which must use the
 * scene_fullscreen_quad.vert vertex shader. Its draws go through
 * AeronSceneFullscreen_Draw. */
AeronGraphicsPipeline* AeronSceneInternal_CreateFullscreenPipeline(const AeronGraphicsPipelineDesc* desc);
/* Shared fullscreen helper: its own pass on `dst`, binds the pairs, pushes
 * the fragment uniform 0 and draws the mesh. NULL draws the whole target.
 * A mesh that doesn't cover the whole target leaves pixels out: they are
 * cleared to `clear_rgba`, or keep their contents when it is NULL. */
int AeronScenePost_FullscreenMesh(AeronCommandBuffer* cmd, AeronGraphicsPipeline* pipe,
								  AeronRenderTarget* dst, AeronTexture* const* textures,
								  AeronSampler* const* samplers, uint32_t num_binds, const void* uniform,
								  uint32_t uniform_size, const AeronSceneFullscreenMesh* mesh,
								  const float clear_rgba[4], const char* debug_label);
/* The same, on the whole target. */
int AeronScenePost_Fullscreen(AeronCommandBuffer* cmd, AeronGraphicsPipeline* pipe, AeronRenderTarget* dst,
							  AeronTexture* const* textures, AeronSampler* const* samplers,
							  uint32_t num_binds, const void* uniform, uint32_t uniform_size,
							  const char* debug_label);
/* util */
void AeronSceneInternal_QuatToMat3(const float q[4], float m[9]);
/* General 4x4 inverse of a row-major matrix; 0 when it is singular. */
int AeronSceneInternal_Mat4Invert(float out[16], const float m[16]);

/* An instance's box along three orthonormal axes (world axes for the
 * camera, the light's for shadows): the union of its visible components' bounds,
 * each placed by its mesh-table row as the vertex shaders place its vertices
 * (a component past the table's count uses its last row). `center` is in world
 * space, `half` holds the half extents along the axes and `radius` the
 * sphere about `center` that holds the box. 0 without a mesh or a visible
 * component: the instance then draws nothing. */
typedef struct AeronSceneInstanceBox {
	float center[3];
	float half[3];
	float radius;
} AeronSceneInstanceBox;

int AeronSceneInternal_InstanceBox(const AeronSceneMeshInstance* instance, const float x_axis[3],
								   const float y_axis[3], const float z_axis[3], AeronSceneInstanceBox* out);
/* Binds the frame uniforms the host set (AeronScene_SetFrameUniformData). */
void AeronSceneInternal_BindFrameUniforms(struct AeronScene3D* s, AeronRenderPass* pass);

/* The fog's shader values for the current view (zero without fog). */
void AeronSceneInternal_FogGPU(const struct AeronScene3D* s, AeronSceneFogGPU* out);
/* The view depth that the fog's shadow map must cover: the volume's range.
 * 0 when the fog takes no shadows: below quality 3, without fog, or without
 * a sun glow. */
float AeronSceneInternal_FogShadowRange(const struct AeronScene3D* s);
/* Nonzero when the fog draws over the sky: when it has a sky opacity, or
 * when the view's volume has clouds, which hide the sky too. */
int AeronSceneInternal_FogCoversSky(const struct AeronScene3D* s);
/* Decides whether the view being rendered reads the fog volume, and
 * creates its textures. `meshes` is nonzero when the view draws meshes.
 * Without them, the sky uses the fog formula. Call before the view's
 * lighting block is made. */
void AeronSceneFogVolume_Prepare(struct AeronScene3D* s, int meshes);
/* Fills the volume for the view being rendered, when it reads one. */
void AeronSceneFogVolume_Build(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronSceneFogVolume_Release(struct AeronScene3D* s);
/* The volume for the view being rendered, or without one a placeholder
 * that the shaders don't read. */
AeronTexture* AeronSceneFogVolume_Texture(const struct AeronScene3D* s);
/* Binds AeronSceneFogVolume_Texture as storage texture 0 of `stage`. */
void AeronSceneFogVolume_Bind(const struct AeronScene3D* s, AeronRenderPass* pass, AeronShaderStage stage);
/* The probe set an instance's colour draws use; -1 for none. */
int32_t AeronSceneInternal_InstanceProbeSet(const struct AeronScene3D*    s,
											const AeronSceneMeshInstance* instance);
/* The culling planes (left, right, bottom, top, near; inward, normalized)
 * of a view-projection over a viewport, widened by the culling margin. */
void AeronSceneInternal_FrustumPlanes(const float view_proj[16], int width, int height, float planes[5][4]);

/* volume_effect.c (aeron/scene/volume_effect.h). Begin clears the frame's
 * list (AeronScene_Begin). Prepare picks the view's explosions, their levels
 * and light grids, and records the light pass; before the view's render
 * passes. Drawn is nonzero when the view has explosions to draw, so the
 * scene runs its depth prepass. March records the march after the prepass;
 * Composite blends the result in the forward pass after the opaque meshes. */
/* `light` as the shaders read it, in world space. Returns its kind: 0 a
 * sphere, 1 a spot light, 2 a tube (the order of the scene's upload). */
uint32_t AeronSceneInternal_PackPointLight(const AeronSceneLight* light, AeronScenePointLightGPU* out);
/* View `view`'s view-projection, without the temporal jitter. */
void AeronSceneInternal_ViewProjection(const struct AeronScene3D* s, int view, float out[16]);
/* The effects' opacity targets (effects_target.c, scene_effects_opacity.hlsli), which the shaders drawn after an
 * effect read to fade behind it: one slot for each kind of effect, the volume effects', the sprites' and the
 * particles', which holds its target once the kind has finished drawing in this view. */
#define AERON_SCENE_EFFECTS_OPACITY_SLOTS 3
/* The slots' values in the fog's block (AeronSceneFogGPU.effects_opacity, effects_opacity_camera and effects_opacity_slots;
 * AeronSceneInternal_FogGPU sets them). */
void AeronSceneEffects_OpacityGPU(const struct AeronScene3D* s, AeronSceneFogGPU* out);
/* Binds the slots as storage textures `first_slot` to `first_slot` + 2 of `stage`, with a placeholder in the slots
 * that hold no target. */
void AeronSceneEffects_BindOpacity(const struct AeronScene3D* s, AeronRenderPass* pass, AeronShaderStage stage,
								   uint32_t first_slot);
/* The same for a compute shader's read-only storage textures. */
void AeronSceneEffects_BindOpacityCompute(const struct AeronScene3D* s, AeronComputePass* pass, uint32_t first_slot);
/* The sprites' and the particles' shared colour target. Prepare starts a view. ColorTarget gives the target at the
 * viewport's size, and in `clear` whether the pass that draws into it must clear it: nothing drew into it yet in
 * this view. ColorDrawn says a kind drew into it, over `rect` in the forward pass's pixels (NULL: the whole view).
 * Composite blends it over the scene in the forward pass, after the volume effects'. */
void               AeronSceneEffects_Prepare(struct AeronScene3D* s);
AeronRenderTarget* AeronSceneEffects_ColorTarget(struct AeronScene3D* s, int* clear);
void               AeronSceneEffects_ColorDrawn(struct AeronScene3D* s, const AeronRectI* rect);
void               AeronSceneEffects_Composite(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass);
/* Makes the composite's pipeline ahead of the first frame that needs it. */
int                AeronSceneEffects_PrepareComposite(struct AeronScene3D* s);
/* The samplers and full-screen shaders that the effects share, made the first time one asks, or NULL when they
 * can't be made. The scene owns them (AeronSceneEffects_Release): `linear` clamps and filters across mip levels,
 * `point` clamps and doesn't filter; `quad_vs` is scene_fullscreen_quad.vert and `composite_fs`
 * scene_volume_composite.frag, which blends a premultiplied image. */
typedef struct AeronSceneEffectsShared {
	AeronSampler *linear, *point;
	AeronShader * quad_vs, *composite_fs;
} AeronSceneEffectsShared;
const AeronSceneEffectsShared* AeronSceneEffects_Shared(struct AeronScene3D* s);
/* "Over" for premultiplied colour and opacity. */
AeronBlendStateDesc AeronSceneEffects_BlendOver(void);
/* The pipeline that draws a kind's pictures into the shared colour target, "over", and its opacity target. */
AeronGraphicsPipeline* AeronSceneEffects_CreatePipeline(AeronShader* vs, AeronShader* fs);
/* The depth prepass's motion pipeline for `primitive`: `targets` 2 (the normal, masked off, and the velocity) or 3
 * (and the temporal depth, masked off), as the billboards'. */
AeronGraphicsPipeline* AeronSceneEffects_CreateVelocityPipeline(AeronShader* vs, AeronShader* fs,
																AeronPrimitiveType primitive, int targets);
void               AeronSceneEffects_Release(struct AeronScene3D* s);

void AeronSceneVolumeFx_Begin(struct AeronScene3D* s);
/* The opacity target that the volume effects were marched into on this view, or NULL when they weren't marched. */
AeronTexture* AeronSceneVolumeFx_Opacity(const struct AeronScene3D* s);
/* The render pixels across one march pixel: the scale of AeronSceneVolumeFx_Opacity. */
int AeronSceneVolumeFx_MarchBlock(const struct AeronScene3D* s);
/* Once per frame, in AeronScene_PrepareFrame, with the centre camera: the
 * explosions' light grids, shared by the views. */
int  AeronSceneVolumeFx_PrepareFrame(struct AeronScene3D* s, AeronCommandBuffer* cmd);
int  AeronSceneVolumeFx_Prepare(struct AeronScene3D* s, AeronCommandBuffer* cmd);
int  AeronSceneVolumeFx_Drawn(const struct AeronScene3D* s);
int  AeronSceneVolumeFx_March(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronSceneVolumeFx_Composite(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass);
void AeronSceneVolumeFx_Release(struct AeronScene3D* s);
/* The volume effects' lighting settings, which the six-way sprites share. */
void AeronSceneVolumeFx_Settings(struct AeronScene3D* s, float to_sun[3], float sun_color[3],
								 AeronSceneVolumeEffectLighting* lighting, float* brightness);

/* sprites.c (aeron/scene/sprites.h), the six-way and flat sprites. Begin clears the frame's
 * list (AeronScene_Begin). Prepare picks the view's sprites and their frames,
 * before the view's render passes; Wanted is then nonzero when the view has
 * sprites, so the scene runs its depth prepass. DrawVelocity stamps their
 * motion in the prepass. Draw draws them after the prepass, into the effects'
 * shared colour target and their opacity target (effects_target.c). Opacity
 * gives their opacity target once Draw has written it in this view, else
 * NULL. */
void          AeronSceneSpritesFx_Begin(struct AeronScene3D* s);
int           AeronSceneSpritesFx_Prepare(struct AeronScene3D* s);
int           AeronSceneSpritesFx_Wanted(const struct AeronScene3D* s);
void          AeronSceneSpritesFx_DrawVelocity(struct AeronScene3D* s, AeronRenderPass* pass);
int           AeronSceneSpritesFx_Draw(struct AeronScene3D* s, AeronCommandBuffer* cmd);
AeronTexture* AeronSceneSpritesFx_Opacity(const struct AeronScene3D* s);
void          AeronSceneSpritesFx_Release(struct AeronScene3D* s);

/* particles.c (aeron/scene/particles.h). Begin clears the frame's list (AeronScene_Begin). PrepareFrame uploads
 * the rings' new records, once per frame (AeronScene_PrepareFrame). Prepare counts the rings the view draws,
 * before its render passes; Wanted is then nonzero when it draws some, so the scene runs its depth prepass.
 * DrawVelocity stamps their motion in the prepass. Draw sorts and draws them after the six-way sprites, into the
 * effects' shared colour target and their opacity target (effects_target.c). Opacity gives their opacity target
 * once Draw has written it in this view, else NULL. */
void          AeronSceneParticlesFx_Begin(struct AeronScene3D* s);
int           AeronSceneParticlesFx_PrepareFrame(struct AeronScene3D* s, AeronCommandBuffer* cmd);
int           AeronSceneParticlesFx_Prepare(struct AeronScene3D* s);
int           AeronSceneParticlesFx_Wanted(const struct AeronScene3D* s);
void          AeronSceneParticlesFx_DrawVelocity(struct AeronScene3D* s, AeronRenderPass* pass);
int           AeronSceneParticlesFx_Draw(struct AeronScene3D* s, AeronCommandBuffer* cmd);
AeronTexture* AeronSceneParticlesFx_Opacity(const struct AeronScene3D* s);
void          AeronSceneParticlesFx_Release(struct AeronScene3D* s);

/* ribbons.c (aeron/scene/ribbons.h). Begin clears the frame's list (AeronScene_Begin). PrepareFrame uploads the
 * frame's ribbons, once per frame; a failure leaves them out. DrawVelocity stamps the camera's motion in the
 * depth prepass. Draw draws the view's ribbons in the main colour pass, before the overlay billboards. */
void AeronSceneRibbonsFx_Begin(struct AeronScene3D* s);
int  AeronSceneRibbonsFx_PrepareFrame(struct AeronScene3D* s, AeronCommandBuffer* cmd);
void AeronSceneRibbonsFx_DrawVelocity(struct AeronScene3D* s, AeronRenderPass* pass);
void AeronSceneRibbonsFx_Draw(struct AeronScene3D* s, AeronRenderPass* pass);
void AeronSceneRibbonsFx_Release(struct AeronScene3D* s);

#endif /* AERON_SCENE_INTERNAL_H */
