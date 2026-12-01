/*
 * Volume effects (aeron/scene/volume_effect.h): explosions ray-marched from
 * a simulation's density, temperature and flames.
 *
 * The asset. Every frame of the pack stays on the GPU (no streaming yet):
 *   - three brick atlases (scene_volume_bricks.hlsli): the finest level's
 *     density (BC4), the coarser levels' density and temperature (BC5), and
 *     every level's flames (BC4). A brick is a slot of 12^3 texels, 3 x 3
 *     blocks per slice. The pack stores each level's bricks as rows of
 *     ATLAS_SLOTS slots, which are copied as they are into the next free rows
 *     of a layer of ATLAS_SLOTS x ATLAS_SLOTS slots, one layer after the
 *     other, so the upload is a few large copies. The indexes get the rows'
 *     place added;
 *   - the index and flame index: per frame a region of
 *     (sum of the levels' bricks per axis) x (the finest level's bricks)^2
 *     texels; regions side by side along u, then in rows along w;
 *   - the glow (BC7): per frame a tile of 52 x 56 x 52 texels (the last 4
 *     rows empty, as the pack stores it for D3D12's copy rules);
 *   - the frame's tables (RGBA16F, 24 rows each): the fire per metre, per
 *     extinction, and the albedo; and the lighting table (RGBA16F, 32 rows
 *     each), the fitted light of the smoke over the optical depth toward the
 *     sun and the angle between the view and the sun.
 *
 * Each frame, once for all views (AeronSceneVolumeFx_PrepareFrame), with
 * the centre camera: the light grids, in one atlas, from three compute
 * passes: the density and the sun's optical depth at the grids' cells
 * (scene_volume_density.comp), the shadowed point lights on grids half as
 * fine (scene_volume_shadow.comp), and the light at each cell
 * (scene_volume_light.comp). Then per view:
 *   1. the march, after the depth prepass, into a target at a fraction of
 *      the render size, the nearest explosions first: those close enough
 *      drawn at a coarser resolution (scene_volume_march.frag, one draw per
 *      explosion with its scissor), then the others in a compute dispatch
 *      (scene_volume_march.comp), each pixel marching the explosions of its
 *      tile in turn; each explosion gets its asset's colour treatment and
 *      the fog's fade;
 *   2. the composite (scene_volume_composite.frag), in the forward pass
 *      after the opaque meshes: the march's image scaled up.
 *
 * Coordinates: the volume's axes are the simulation grid's (numpy) x, y, z,
 * in metres; its textures' u, v, w are the grid's z, y, x.
 */
#include "internal.h"

#include "volume_internal.h"

#include "aeron/config_file.h"
#include "aeron/log.h"
#include "aeron/time.h"

#include <zstd.h>

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define GLOW_TALL PACK_GLOW_TALL
/* The tables per frame: 16 temperatures by 24 rows; the lighting table, 64
 * optical depths by 32 angles. */
#define TABLE_W PACK_TABLE_W
#define TABLE_ROWS PACK_TABLE_ROWS
#define LUT_TAU PACK_LUT_TAU
#define LUT_COS PACK_LUT_COS
#define LUT_TAU_MAX PACK_LUT_TAU_MAX

/* Explosions per frame, and the light grids' atlas. Its width and height are the largest grid's size (MAX_CELLS in
 * scene_volume_light.comp.hlsl). A large grid takes a slab of the atlas as deep as it is; small grids (SMALL_GRID^3)
 * share slabs of SMALL_GRID deep, four side by side. Only the MAX_LARGE_GRIDS explosions largest on screen, over
 * LARGE_GRID_FRACTION of the march's width, get a large grid, so the atlas holds MAX_EFFECTS grids at most
 * 16 * 64 + 48 / 4 * 32 = 1408 deep. 64^3 grids for 16 explosions and 32^3 for the rest of a busy battle filled the
 * old atlas of 1024 deep, and the explosions past it weren't drawn. */
#define MAX_EFFECTS AERON_SCENE_MAX_VOLUME_EFFECTS
/* the compute march gives each explosion a bit of a tile's two 32-bit words */
typedef char VfxMaxEffectsCheck[MAX_EFFECTS <= 64 ? 1 : -1];
#define LIGHT_ATLAS_SIZE 64
#define SMALL_GRID 32
#define MAX_LARGE_GRIDS 16
#define LARGE_GRID_FRACTION 0.12f
#define LIGHT_ATLAS_MAX_DEPTH 2048
/* The streamed levels the explosions ask for each frame stay under this share of the pool: the rest holds the levels
 * of the frames they've just left, which are kept for KEEP_EPOCHS display frames, and the gaps between levels. */
#define POOL_BUDGET 0.85f
/* An explosion moves to a finer level than the budget gave it the frame before only when that fits with this share
 * of the pool to spare, so one at the edge of the budget doesn't switch levels as the frames' sizes vary. */
#define POOL_HYSTERESIS 0.08f
/* Hysteresis, so an explosion doesn't switch back and forth between two choices from frame to frame, which shows as
 * flicker. An explosion that had a large light grid last frame competes for one as if it were GRID_HYSTERESIS times
 * larger on screen: without it, two explosions near the last large grid's place can swap grid sizes for single
 * frames. A level (of the march or of the light grid) changes only when the level of detail moves LEVEL_HYSTERESIS
 * past the halfway point to the next level: without it, an explosion whose distance jitters around that point
 * switches levels every few frames. */
#define GRID_HYSTERESIS 1.15f
#define LEVEL_HYSTERESIS 0.1f
/* The march draws the explosions nearest first, by the distance from the camera to each explosion's position. When two
 * distances differ by less than ORDER_OVERLAP of the smaller explosion's radius, the two keep last frame's order. A new
 * explosion goes behind those that are as large or larger, and in front of smaller ones. A destroyed craft often has
 * several explosions at the same place. Ordered by distance alone, such explosions swap order whenever their
 * distances change by a little, and the smaller one jumps from in front of the larger one's smoke to behind it, and
 * back. Their smoke boxes' centres move from one volume frame to the next, so the order uses the explosions'
 * positions. */
#define ORDER_OVERLAP 0.25f
/* The march draws the explosions nearest first (march_dispatch): a ray stops where what the explosions in front let
 * through, times what its own smoke lets through, falls under OCCLUSION_CUT, so the parts of explosions hidden
 * behind nearer ones cost nothing. In a battle of 30 explosions, most of the march's time went to explosions behind
 * the nearest large one. OCCLUSION_CUT is lower than the cut a ray uses in its own smoke (0.02), which changed pixels
 * by up to 48 levels of 255 where bright young fire was behind dark smoke; 0.001 changes them by up to 4. */
#define OCCLUSION_CUT ((float)PACK_OPAQUE_TRANSMITTANCE)
/* The coarse march. An explosion close to the camera has voxels several march pixels wide, while its smoke and fire
 * have no detail finer than a voxel: the explosions nearest the camera are marched at a half or a quarter of the
 * march's resolution (COARSE_MAX), whichever saves more march pixels, as long as their voxels stay COARSE_MIN_VOXEL_PX
 * coarse pixels wide at the far side of their boxes. They must be the first draws, the nearest, so the others still go
 * under them. Their image is scaled up into the march's, except where the scene's depth changes within a coarse pixel,
 * as along a ship's edge, where they're marched again at the march's resolution, with the fragment march
 * (EDGE_DEPTH_RATIO). The coarse march takes three more passes, so it's used only when it saves at least
 * COARSE_MIN_SAVING of the march's area. */
#define COARSE_MAX 4
#define COARSE_MIN_VOXEL_PX 1.0f
#define COARSE_MIN_SAVING 0.5
#define EDGE_DEPTH_RATIO 1.01f
/* The automatic quality (AeronScene_SetVolumeEffectQuality). The march's work is the steps its rays use, counted for
 * the first pixel of each 8 x 8 tile and scaled to the set resolution (quality_update): the work of a march pixel
 * shrinks with its area. Each frame takes the finest march pixels, from the set resolution's to QUALITY_MAX_BLOCK
 * render pixels wide, whose work fits the budget. The budget is a rate, the work a frame can take per second of
 * frame (Aeron_PresentationRate), so it holds at any refresh rate. It starts at QUALITY_START_RATE: 30 million steps a
 * frame at 120 Hz. On an M4 Pro at 3108 x 1748, frames with 33 million missed 120 Hz, and frames with up to 62 million
 * kept up: the cost of a step varies with the scene. It only falls, never rises, so it never makes a frame late to
 * find the GPU's limit. It falls after QUALITY_LATE_FRAMES frames the GPU made late (Aeron_GpuLatePresentCount)
 * within QUALITY_LATE_WINDOW_S, each while the explosions' work at the set resolution was at least QUALITY_LATE_MIN
 * of the budget: then they are a likely cause, and a single stall doesn't count. It falls to QUALITY_LATE_SHARE of
 * the work being marched then, at the march pixels' width then, if that's lower. The work at the set resolution, not
 * the work being marched, decides whether a late frame counts: on a GPU much slower than the budget expects, the
 * march goes to wider pixels and its work falls far under the budget, while frames are still late. For
 * QUALITY_SETTLE_S after a fall, late frames don't count: the frames rendered before it can still show late.
 * Coarser pixels come at once; finer ones come back one step at a time, once their work stays under
 * QUALITY_FINER_SHARE of the budget for QUALITY_FINER_S, so the resolution doesn't flicker between two.
 * The count is read back once per frame, in the copy pass of the march's uploads (march_upload): a read in a copy
 * pass of its own cost about 16 us of the main thread, mostly to open the pass. The count is a running total, so the
 * work per frame is its change over the frames between the two newest reads. */
#define QUALITY_MAX_BLOCK 4
#define QUALITY_START_RATE 3.6e9
#define QUALITY_MIN_RATE (QUALITY_START_RATE / 4.0)
#define QUALITY_LATE_MIN 0.75
#define QUALITY_LATE_FRAMES 2
#define QUALITY_LATE_WINDOW_S 1.0
#define QUALITY_LATE_SHARE 0.8
#define QUALITY_SETTLE_S 0.25
#define QUALITY_FINER_SHARE 0.8
#define QUALITY_FINER_S 0.5
/* The shadow grids' atlas (scene_volume_shadow.comp): each grid has half its
 * light grid's cells per axis, and a block of that depth per four shadowed
 * lights, stacked along the atlas's depth. */
#define SHADOW_ATLAS_SIZE (LIGHT_ATLAS_SIZE / 2)
#define SHADOW_ATLAS_MAX_DEPTH 2048
/* The point lights each explosion takes (MAX_POINT_LIGHTS in the light
 * shader), and the most steps toward each through the smoke. */
#define POINT_LIGHTS_PER_EFFECT 16
#define MAX_SHADOW_STEPS 16
/* A light this close to an explosion's position (its simulation's origin),
 * relative to the radius of its box, is its own: it lights ships, and the
 * fire's glow already lights the smoke. The caller puts it exactly there.
 * Anything wider also drops other lights: a bolt flying through the centre
 * went dark for 4 frames with 5%. */
#define OWN_LIGHT_FRACTION 1e-4f

/* ---- the GPU blocks (the shaders' cbuffers and structs) ---- */

typedef struct VolumeLightJob {
	float density_min[4], density_max[4], centre[4], half_size[4], axis_x[4], axis_y[4], axis_z[4], params[4];
	float level[4], atlas_offset[4], region[4], atlas_scale[4], temp_level[4], temp_atlas[4];
	float point_lights[4], point_scale[4], ambient_scale[4], tables[4], shadows[4];
} VolumeLightJob;

/* A point light in one explosion's texture coordinates (the light shader's
 * PointLight), lengths in metres of the simulation. */
typedef struct VolumePointLight {
	float position[4], color[4], half_axis[4], direction[4], spot[4];
} VolumePointLight;

typedef struct VolumeLightUniforms {
	float index_scale[4], glow[4], jobs[4], shadow_scale[4], density_scale[4];
} VolumeLightUniforms;

typedef struct VolumeDensityUniforms {
	float index_scale[4], jobs[4];
} VolumeDensityUniforms;

typedef struct VolumeShadowUniforms {
	float jobs[4], density_scale[4];
} VolumeShadowUniforms;

typedef struct VolumeMarchUniforms {
	float camera_tex[4], ray_forward[4], ray_right[4], ray_up[4], viewport[4], depth_rect[4];
	float density_min[4], density_max[4], march[4], level[4], atlas[4], flame_atlas[4], temp_atlas[4];
	float to_light[4], light_origin[4], light_x[4], light_y[4], light_z[4], index_scale[4], thin[4], tables[4];
	float temp_level[4], light_scale[4];
	float world_camera[4], world_forward[4], world_right[4], world_up[4], world_centre[4], layer[4];
	float occlusion[4];
	AeronSceneFogGPU fog;
} VolumeMarchUniforms;

typedef struct VolumeCompositeUniforms {
	float uv_scale[4];
} VolumeCompositeUniforms;

/* scene_volume_depth.comp's block */
typedef struct VolumeDepthUniforms {
	int32_t area[4], block[4];
	float   depth_size[4];
	int32_t coarse_size[4];
} VolumeDepthUniforms;

/* scene_volume_upsample.frag's block */

typedef struct VolumeUpsampleUniforms {
	float coarse[4], depth_rect[4], edge[4];
} VolumeUpsampleUniforms;

/* One explosion of the view being rendered. */
typedef struct VfxDraw {
	const AeronVolumeEffectAsset* asset;
	VfxPlace                      place; /* where its level is */
	VolumeMarchUniforms           u;
	AeronRectI                    rect; /* in march pixels */
	float                         distance;  /* from the camera to its position, in scene units */
	float                         opaque;    /* its frame's opaque share (VfxFrame) */
	uint32_t                      id;        /* AeronSceneVolumeEffectDesc.id */
	float                         radius;    /* of its box, in scene units */
	int                           last_rank; /* its place in last frame's draw order, or -1 */
	float                         voxel_px;  /* march pixels per voxel of its level, at the far side of its box */
} VfxDraw;

/* An explosion's light grid for the frame (AeronSceneVolumeFx_PrepareFrame),
 * shared by the views: its job, and for the march, the sun's direction in
 * the volume's axes and the grid's place in the light atlas
 * (VolumeMarchUniforms' fields of the same names). */
typedef struct VfxGrid {
	int                           ok;
	const AeronVolumeEffectAsset* asset;
	/* the frame shown (the one before the explosion's time when that isn't on the GPU yet), and where the light
	 * grid's level is: in the pool (streamed) or the asset's textures */
	int                           frame, streamed;
	VfxPlace                      place;
	VolumeLightJob                job;
	float                         to_light[3], light_origin[3], light_x[3], light_y[3], light_z[3];
	/* the finest level the streaming pool's budget gives it this frame (PrepareFrame) */
	int min_level;
} VfxGrid;

/* What an explosion got last frame (AeronSceneVolumeFx_PrepareFrame), for the hysteresis: the finest level the pool's
 * budget allowed, whether its light grid was large, and its march and light grid levels before the budget's limit. */
typedef struct VfxLast {
	uint32_t id;
	int      budget_level, large, march_level, light_level;
} VfxLast;

typedef struct AeronSceneVolumeFx {
	AeronSceneVolumeEffectDesc list[MAX_EFFECTS];
	int                        count;
	float                      to_sun[3], sun_color[3], resolution, brightness;
	AeronSceneVolumeEffectLighting lighting;
	/* GPU objects: the shared shaders, pipelines and samplers (gpu_make), and the
	 * scene's own buffers, made at the first frame with effects; `failed` turns
	 * the effects off for good after a failure */
	int                    tried, failed;
	AeronComputePipeline * light_pipe, *density_pipe, *shadow_pipe;
	AeronShader *          vs, *march_fs, *composite_fs, *upsample_fs;
	AeronGraphicsPipeline* upsample_pipe;
	/* the scene's nearest depth per march pixel and per coarse pixel (scene_volume_depth.comp) */
	AeronComputePipeline* depth_pipe;
	AeronGraphicsPipeline* march_pipe;
	/* the compute march (scene_volume_march.comp): the draws' settings, and per 8 x 8 tile the draws whose rectangles
	 * touch it, one bit each, two words per tile: the coarse image's tiles, then the march's (mask_tiles in all) */
	AeronComputePipeline* march_comp_pipe;
	AeronBuffer*          march_params;
	AeronBuffer*          march_masks;
	uint32_t*             masks;
	int                   mask_tiles;
	VolumeMarchUniforms   comp_params[MAX_EFFECTS];
	AeronGraphicsPipeline* composite_pipe;
	AeronTextureFormat     composite_format;
	AeronSampleCount       composite_samples;
	AeronSampler *         linear, *point;
	AeronTexture*          light_atlas;
	/* the density and the optical depth toward the sun at the light grids' cells
	 * (scene_volume_density.comp), the same layout */
	AeronTexture *density_atlas, *tau_atlas;
	/* how much of each shadowed light gets through (scene_volume_shadow.comp) */
	AeronTexture* shadow_atlas;
	int           shadow_depth, shadow_full_logged, light_full_logged;
	int                    light_depth;
	AeronBuffer*           jobs;
	/* The density pass's jobs: only the grids whose density and optical depth aren't in the atlases yet. A grid keeps
	 * them while its job's place, frame, level and axes stay the same (density_key_equal): last frame's jobs, the
	 * atlases' generation then, and each one's asset and level source. The volume frames change 24 times a second,
	 * slower than the display. */
	AeronBuffer*                  density_jobs;
	VolumeLightJob                density_done[MAX_EFFECTS];
	const AeronVolumeEffectAsset* density_done_asset[MAX_EFFECTS];
	int                           density_done_streamed[MAX_EFFECTS], density_done_count;
	uint32_t                      atlas_generation, density_done_generation;
	AeronBuffer*           point_lights;
	AeronRenderTarget*     march_rt;
	/* the coarse march (COARSE_MAX): its image, layer and scene depth, at half the march's size (a quarter-resolution
	 * march uses their top-left corner), and the march pixels where the coarse explosions are marched again (alpha 0) */
	AeronRenderTarget *coarse_rt, *coarse_layer_rt, *coarse_depth_rt, *edge_rt;
	/* the scene's nearest depth over the render pixels of each march pixel, made once for every explosion's rays */
	AeronRenderTarget* march_depth_rt;
	/* the explosion layer, beside march_rt (scene_volume_layer.hlsli) */
	AeronRenderTarget* layer_rt;
	/* march_w x march_h march pixels, `block` render pixels wide, in the top-left of the march targets, which are
	 * alloc_w x alloc_h: the set resolution's march pixels, base_block render pixels wide. The automatic quality makes
	 * the march pixels wider in heavy scenes (quality_update). */
	int                    march_w, march_h, block, alloc_w, alloc_h, base_block;
	/* The automatic quality (quality_update): the march pixels' width it chose, in render pixels; the march's work as
	 * the GPU counts it (scene_volume_march.comp: the running total, and the frame that last added to it), its
	 * readback, and the last count read; this frame's number, and the last one downloaded; the work per frame at the
	 * set resolution; and since when finer march pixels would fit. */
	int                    quality_block;
	AeronBuffer*           work_buf;
	AeronBufferReadback*   work_rb;
	uint32_t               work_total, work_serial, frame_serial, downloaded_serial;
	int                    work_known;
	double                 work;
	uint64_t               finer_since_us;
	/* the view being rendered */
	VfxDraw                       draws[MAX_EFFECTS], sorted[MAX_EFFECTS];
	int                           draw_count;
	/* the frame's light grids, by explosion (fx->list), and whether they're made */
	VfxGrid grids[MAX_EFFECTS];
	int     frame_ready;
	/* the scene's point lights, packed once per frame for every explosion's choice (effect_lights): as the shaders
	 * read them, their kind, their range, their peak and where they fall under the weak share */
	struct {
		AeronScenePointLightGPU l;
		uint32_t                kind;
		float                   range, peak, weak;
	} scene_lights[AERON_SCENE_MAX_LIGHTS];
	int scene_light_count;
	/* the draws' point lights, POINT_LIGHTS_PER_EFFECT per draw */
	VolumePointLight              lights[MAX_EFFECTS * POINT_LIGHTS_PER_EFFECT];
	int                           light_count;
	AeronRectI                    composite_rect;
	int                           marched;
	/* last frame's choices, by explosion id (AeronSceneVolumeEffectDesc.id), and last frame's draw order */
	VfxLast  last[MAX_EFFECTS];
	int      last_count;
	uint32_t order_id[MAX_EFFECTS];
	int      order_count;
} AeronSceneVolumeFx;

/* ---- small maths ---- */

static void quat_to_mat3(const float q[4], float m[9]) {
	AeronSceneInternal_QuatToMat3(q, m);
}

/* m^T v */
static void mat3_tmul(const float m[9], const float v[3], float out[3]) {
	for (int i = 0; i < 3; ++i)
		out[i] = m[0 * 3 + i] * v[0] + m[1 * 3 + i] * v[1] + m[2 * 3 + i] * v[2];
}

static void mat3_mul(const float m[9], const float v[3], float out[3]) {
	for (int i = 0; i < 3; ++i)
		out[i] = m[i * 3 + 0] * v[0] + m[i * 3 + 1] * v[1] + m[i * 3 + 2] * v[2];
}

static float dot3(const float a[3], const float b[3]) {
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void normalize3(float v[3]) {
	const float n = sqrtf(dot3(v, v));
	if (n > 0.0f)
		v[0] /= n, v[1] /= n, v[2] /= n;
}

static void cross3(const float a[3], const float b[3], float out[3]) {
	out[0] = a[1] * b[2] - a[2] * b[1];
	out[1] = a[2] * b[0] - a[0] * b[2];
	out[2] = a[0] * b[1] - a[1] * b[0];
}

/* ---- loading ---- */

static const AeronConfigNode* node_at(const AeronConfigNode* n, const char* key) {
	return n ? AeronConfigNode_MapGet(n, key) : NULL;
}

static double node_float(const AeronConfigNode* n, const char* key, double fallback) {
	const AeronConfigNode* v = node_at(n, key);
	return v ? AeronConfigNode_Float(v, fallback) : fallback;
}

/* A list of numbers into out (at most max); the count, or -1. */
static int node_floats(const AeronConfigNode* n, float* out, int max) {
	if (!n || AeronConfigNode_Type(n) != AERON_CONFIG_SEQUENCE)
		return -1;
	const int count = (int)AeronConfigNode_SequenceCount(n);
	if (count > max)
		return -1;
	for (int i = 0; i < count; ++i)
		out[i] = (float)AeronConfigNode_Float(AeronConfigNode_SequenceGet(n, (size_t)i), 0.0);
	return count;
}

typedef struct PackView {
	const uint8_t*    data;
	size_t            size;
	const PackHeader* head;
	const PackChunk*  chunks;
} PackView;

static const PackChunk* pack_find(const PackView* p, int frame, int level) {
	for (uint32_t c = 0; c < p->head->chunk_count; ++c)
		if (p->chunks[c].frame == frame && p->chunks[c].level == level)
			return &p->chunks[c];
	return NULL;
}

/* A chunk, unpacked into *out (grown as needed); 0 on failure. */
static int pack_unpack(const PackView* p, const PackChunk* c, uint8_t** out, size_t* cap) {
	if (!c || c->offset > p->size || c->packed > p->size - c->offset)
		return 0;
	if (*cap < c->size) {
		uint8_t* grown = realloc(*out, c->size);
		if (!grown)
			return 0;
		*out = grown, *cap = c->size;
	}
	const size_t z = ZSTD_decompress(*out, c->size, p->data + c->offset, c->packed);
	return !ZSTD_isError(z) && z == c->size;
}

/* An atlas of the resident levels, filled one layer at a time, a brick per slot, one after the other. */
typedef struct AtlasFill {
	AeronTexture* texture;
	int           block_bytes, rows; /* rows of slots per layer */
	uint32_t      next;               /* the next free slot */
	int           layer_index;        /* the layer being filled, -1 for none */
	int           dirty;              /* it holds bricks not uploaded yet */
	uint8_t*      layer;
	const char*   name;
} AtlasFill;

/* One row of slots of one slice: 3 rows of blocks. */
static size_t atlas_row_bytes(int block_bytes) {
	return (size_t)3 * (ATLAS_SLOTS * 3) * (size_t)block_bytes;
}

static size_t atlas_layer_bytes(const AtlasFill* f) {
	return (size_t)SLOT * f->rows * atlas_row_bytes(f->block_bytes);
}

static int atlas_flush(AtlasFill* f) {
	if (!f->dirty)
		return 1;
	f->dirty     = 0;
	const int ok = Aeron_UploadTextureData(&(AeronTextureUploadDesc) {
		.texture  = f->texture,
		.width    = ATLAS_SLOTS * SLOT,
		.height   = f->rows * SLOT,
		.z        = f->layer_index * SLOT,
		.depth    = SLOT,
		.raw_data = f->layer,
		.raw_size = (uint32_t)atlas_layer_bytes(f),
	});
	if (!ok)
		Aeron_LogError(VFX_LOG, "the %s atlas's upload failed", f->name);
	return ok;
}

/* Places one brick in the next slot, from a level's rows of slots as the pack lays them out (`src`, `rows` rows; the
 * brick at column c and row r); its slot (u, v, w) in slot[3]. */
static int atlas_place(AtlasFill* f, const uint8_t* src, int rows, int c, int r, uint8_t slot[3]) {
	const uint32_t per_layer = (uint32_t)(ATLAS_SLOTS * f->rows);
	const int      L = (int)(f->next / per_layer), sx = (int)(f->next % per_layer % ATLAS_SLOTS),
			  sy = (int)(f->next % per_layer / ATLAS_SLOTS);
	if (c < 0 || c >= ATLAS_SLOTS || r < 0 || r >= rows || L >= MAX_LAYERS)
		return 0;
	if (L != f->layer_index) {
		if (!atlas_flush(f))
			return 0;
		memset(f->layer, 0, atlas_layer_bytes(f));
		f->layer_index = L;
	}
	const size_t bb = (size_t)f->block_bytes, bpr = ATLAS_SLOTS * 3;
	const size_t bh = (size_t)f->rows * 3, sh = (size_t)rows * 3; /* rows of blocks per slice: the layer's, the source's */
	for (int w = 0; w < SLOT; ++w)
		for (int b = 0; b < 3; ++b)
			memcpy(f->layer + ((w * bh + (size_t)sy * 3 + b) * bpr + (size_t)sx * 3) * bb, src + ((w * sh + (size_t)r * 3 + b) * bpr + (size_t)c * 3) * bb,
				   3 * bb);
	slot[0] = (uint8_t)sx, slot[1] = (uint8_t)sy, slot[2] = (uint8_t)L;
	++f->next;
	f->dirty = 1;
	return 1;
}

/* An atlas for `slots` bricks: its size in texels, and the texture. */
static int atlas_create(AtlasFill* f, uint32_t slots, AeronTextureFormat format, int block_bytes, const char* name, AeronTexture** out,
						int size[3]) {
	memset(f, 0, sizeof *f);
	f->block_bytes = block_bytes, f->layer_index = -1, f->name = name;
	const uint32_t per_layer = ATLAS_SLOTS * ATLAS_SLOTS;
	const uint32_t layers    = slots ? (slots + per_layer - 1) / per_layer : 1;
	if (layers > MAX_LAYERS) {
		Aeron_LogError(VFX_LOG, "the %s atlas needs %u slots, more than %u", name, slots, per_layer * MAX_LAYERS);
		return 0;
	}
	f->rows = layers > 1 ? ATLAS_SLOTS : (int)((slots + ATLAS_SLOTS - 1) / ATLAS_SLOTS);
	if (f->rows < 1)
		f->rows = 1;
	size[0] = ATLAS_SLOTS * SLOT, size[1] = f->rows * SLOT, size[2] = (int)layers * SLOT;
	const AeronTextureDesc desc = { .width = size[0], .height = size[1], .depth = size[2], .mip_count = 1, .format = format,
									.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST, .debug_name = name };
	if (!Aeron_TextureDescSupported(&desc)) {
		Aeron_LogError(VFX_LOG, "the GPU can't make the %s atlas (%d x %d x %d)", name, size[0], size[1], size[2]);
		return 0;
	}
	*out       = Aeron_CreateTexture(&desc);
	f->layer   = malloc(atlas_layer_bytes(f));
	f->texture = *out;
	if (!*out || !f->layer) {
		Aeron_LogError(VFX_LOG, "the %s atlas can't be made", name);
		return 0;
	}
	return 1;
}

static AeronTexture* plain_texture(int w, int h, int d, AeronTextureFormat format, const char* name) {
	const AeronTextureDesc desc = { .width = w, .height = h, .depth = d, .mip_count = 1, .format = format,
									.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST, .debug_name = name };
	if (!Aeron_TextureDescSupported(&desc)) {
		Aeron_LogError(VFX_LOG, "the GPU can't make the %s (%d x %d x %d)", name, w, h, d);
		return NULL;
	}
	return Aeron_CreateTexture(&desc);
}

/* Frame f's region of the resident index: its first texel along u and along w. */
static void region_of(const AeronVolumeEffectAsset* a, int f, int* u, int* w) {
	*u = (f % a->regions_per_row) * a->res_w;
	*w = (f / a->regions_per_row) * a->res_h;
}

static void glow_tile_of(const AeronVolumeEffectAsset* a, int f, int* tu, int* tw) {
	*tu = f % a->glow_per_row;
	*tw = f / a->glow_per_row;
}

const PackLevelHead* VfxLevelHead(const AeronVolumeEffectAsset* a, const PackChunk* c, const uint8_t* chunk, int L) {
	if (c->size < sizeof(PackLevelHead))
		return NULL;
	const PackLevelHead* h  = (const PackLevelHead*)chunk;
	const uint32_t       bb = L == 0 ? 8 : 16;
	const int            ok = (int)h->nb == a->level_nb[L] && h->nb <= PACK_INDEX_ROW && h->index_rows >= h->nb && h->rows == c->rows &&
					h->flame_rows == c->flame_rows && h->rows <= ATLAS_SLOTS && h->flame_rows <= h->rows &&
					h->bricks <= h->rows * ATLAS_SLOTS && h->flame_bricks <= h->flame_rows * ATLAS_SLOTS && h->density_at % PACK_ALIGN == 0 &&
					h->flames_at % PACK_ALIGN == 0 && h->index_at % PACK_ALIGN == 0 && h->flame_index_at % PACK_ALIGN == 0 &&
					(size_t)h->density_at + pack_slots_bytes(h->rows, bb) <= c->size &&
					(size_t)h->flames_at + pack_slots_bytes(h->flame_rows, 8) <= c->size &&
					(size_t)h->index_at + pack_index_bytes(h->nb, h->index_rows) <= c->size &&
					(size_t)h->flame_index_at + pack_flame_index_bytes(h->nb, h->index_rows) <= c->size;
	return ok ? h : NULL;
}

/* Where frame f's level L is on the GPU: a resident level in the asset's textures, a streamed one in the pool (0 if
 * it isn't there). */
static int frame_place(const AeronVolumeEffectAsset* a, int f, int L, VfxPlace* p) {
	if (L < STREAMED_LEVELS)
		return VfxStream_Place(a, f, L, p);
	memset(p, 0, sizeof *p);
	p->density = p->coarse = a->coarse;
	p->flames               = a->flames;
	p->index                = a->index;
	p->flame_index          = a->flame_index;
	for (int t = 0; t < 3; ++t) {
		p->density_size[t] = p->coarse_size[t] = a->coarse_size[t];
		p->flames_size[t]                      = a->flames_size[t];
		p->index_size[t]                       = a->index_size[t];
	}
	region_of(a, f, &p->u, &p->w);
	p->u += a->res_offset[L];
	return 1;
}

/* The finest level from `want` on that frame f has on the GPU (level 0 needs level 1 too, for its temperature). */
static int usable_level(const AeronVolumeEffectAsset* a, int f, int want) {
	for (int L = want; L < a->levels; ++L)
		if (L >= STREAMED_LEVELS || (VfxStream_Resident(a, f, L) && (L != 0 || VfxStream_Resident(a, f, 1))))
			return L;
	return a->levels - 1;
}

/* The pack's chunks, checked against the file; the resident levels' bricks and indexes, the glow, the tables. The
 * streamed levels stay in the pack, unpacked when an explosion needs them (volume_stream.c). */
static int load_frames(AeronVolumeEffectAsset* a, const PackView* p, const char* path) {
	a->level_chunk = calloc((size_t)a->frames * a->levels, sizeof *a->level_chunk);
	if (!a->level_chunk)
		return 0;
	for (int f = 0; f < a->frames; ++f)
		for (int L = 0; L < a->levels; ++L) {
			const PackChunk* c = pack_find(p, f, L);
			if (!c || c->offset > p->size || c->packed > p->size - c->offset || c->size < sizeof(PackLevelHead)) {
				Aeron_LogError(VFX_LOG, "%s: frame %d level %d is missing or broken", path, f, L);
				return 0;
			}
			a->level_chunk[(size_t)f * a->levels + L] = c;
			if (L < STREAMED_LEVELS && c->size > a->largest_streamed)
				a->largest_streamed = c->size;
		}
	uint8_t* chunk = NULL;
	size_t   cap   = 0;
	/* the resident levels' bricks, counted first to size their atlases */
	uint32_t bricks = 0, flame_bricks = 0;
	for (int f = 0; f < a->frames; ++f)
		for (int L = STREAMED_LEVELS; L < a->levels; ++L) {
			const PackChunk*     c = a->level_chunk[(size_t)f * a->levels + L];
			const PackLevelHead* h = pack_unpack(p, c, &chunk, &cap) ? VfxLevelHead(a, c, chunk, L) : NULL;
			if (!h) {
				Aeron_LogError(VFX_LOG, "%s: frame %d level %d is broken", path, f, L);
				free(chunk);
				return 0;
			}
			bricks += h->bricks, flame_bricks += h->flame_bricks;
		}
	AtlasFill coarse, flames;
	int       ok = atlas_create(&coarse, bricks, AERON_TEXTURE_FORMAT_BC5_RG_UNORM, 16, "explosion density and temperature", &a->coarse,
								a->coarse_size) &&
			 atlas_create(&flames, flame_bricks, AERON_TEXTURE_FORMAT_BC4_R_UNORM, 8, "explosion flames", &a->flames, a->flames_size);
	/* the resident index: per frame a region with the resident levels side by side */
	a->res_w = 0;
	for (int L = STREAMED_LEVELS; L < a->levels; ++L)
		a->res_offset[L] = a->res_w, a->res_w += a->level_nb[L];
	a->res_h           = a->level_nb[STREAMED_LEVELS];
	a->regions_per_row = MAX_TEXTURE_SIZE / a->res_w;
	a->regions_per_row = a->regions_per_row > a->frames ? a->frames : a->regions_per_row;
	const int region_rows = (a->frames + a->regions_per_row - 1) / a->regions_per_row;
	a->index_size[0] = a->regions_per_row * a->res_w, a->index_size[1] = a->res_h, a->index_size[2] = region_rows * a->res_h;
	a->glow_per_row  = MAX_TEXTURE_SIZE / a->glow_size;
	a->glow_per_row  = a->glow_per_row > a->frames ? a->frames : a->glow_per_row;
	const int glow_rows = (a->frames + a->glow_per_row - 1) / a->glow_per_row;
	a->glow_size3[0] = a->glow_per_row * a->glow_size, a->glow_size3[1] = GLOW_TALL, a->glow_size3[2] = glow_rows * a->glow_size;
	a->tables_h = TABLE_ROWS * a->frames, a->lut_h = LUT_COS * a->frames;
	if (ok && (a->index_size[2] > MAX_TEXTURE_SIZE || a->glow_size3[2] > MAX_TEXTURE_SIZE || a->tables_h > 16384 || a->lut_h > 16384)) {
		Aeron_LogError(VFX_LOG, "%s: too many frames (%d)", path, a->frames);
		ok = 0;
	}
	if (ok) {
		a->index       = plain_texture(a->index_size[0], a->index_size[1], a->index_size[2], AERON_TEXTURE_FORMAT_RGBA16_UNORM, "explosion index");
		a->flame_index = plain_texture(a->index_size[0], a->index_size[1], a->index_size[2], AERON_TEXTURE_FORMAT_RGBA8_UNORM,
									   "explosion flame index");
		a->glow   = plain_texture(a->glow_size3[0], a->glow_size3[1], a->glow_size3[2], AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM, "explosion glow");
		a->tables = plain_texture(TABLE_W, a->tables_h, 0, AERON_TEXTURE_FORMAT_RGBA16_FLOAT, "explosion tables");
		a->lut    = plain_texture(LUT_TAU, a->lut_h, 0, AERON_TEXTURE_FORMAT_RGBA16_FLOAT, "explosion lighting table");
		ok        = a->index && a->flame_index && a->glow && a->tables && a->lut;
	}
	/* a frame's region of the index (RGBA16) and of the flame index (RGBA8) */
	const size_t region_bytes = (size_t)a->res_w * a->res_h * a->res_h * 8, flame_region_bytes = region_bytes / 2;
	const size_t glow_bytes   = (size_t)a->glow_size * a->glow_size * a->glow_size; /* BC7: one byte per texel */
	const int    max_bricks   = ATLAS_SLOTS * ATLAS_SLOTS;
	uint8_t*     index        = ok ? malloc(region_bytes) : NULL;
	uint8_t*     flame_index  = ok ? malloc(flame_region_bytes) : NULL;
	uint8_t*     glow         = ok ? malloc(glow_bytes) : NULL;
	uint16_t*    tables       = ok ? malloc((size_t)TABLE_W * a->tables_h * 8) : NULL;
	uint16_t*    lut          = ok ? malloc((size_t)LUT_TAU * a->lut_h * 8) : NULL;
	size_t*      brick_at     = ok ? malloc(sizeof(size_t) * max_bricks * 2) : NULL; /* per brick, its entries in the region */
	ok                        = ok && index && flame_index && glow && tables && lut && brick_at;
	for (int f = 0; ok && f < a->frames; ++f) {
		/* the frame's tables: FrameInfo, the tables and the lighting table */
		FrameInfo        info;
		const PackChunk* tc = pack_find(p, f, PACK_LEVEL_TABLES);
		if (!pack_unpack(p, tc, &chunk, &cap) || tc->size < pack_tables_chunk_bytes()) {
			Aeron_LogError(VFX_LOG, "%s: frame %d's tables are missing or broken", path, f);
			ok = 0;
			break;
		}
		memcpy(&info, chunk, sizeof info);
		memcpy(tables + (size_t)TABLE_W * TABLE_ROWS * 4 * f, chunk + pack_tables_at(), (size_t)TABLE_W * TABLE_ROWS * 8);
		memcpy(lut + (size_t)LUT_TAU * LUT_COS * 4 * f, chunk + pack_lut_at(), (size_t)LUT_TAU * LUT_COS * 8);
		VfxFrame* fr    = &a->frame[f];
		fr->k           = info.k;
		fr->density_max = info.density_max;
		fr->glow_scale  = info.glow_scale;
		fr->opaque      = fminf(fmaxf(info.opaque, 0.0f), 1.0f);
		/* each Henyey-Greenstein lobe of the lighting table averages 1 / (4 pi) over the directions */
		float mix_sum = 0.0f;
		for (int q = 0; q < PACK_MIX; ++q)
			mix_sum += info.light_mix[q];
		for (int c = 0; c < 3; ++c)
			fr->fitted_light[c] = mix_sum * info.light_tints[c] / (4.0f * 3.14159265f);
		fr->empty       = info.box_hi[0] < info.box_lo[0];
		for (int ax = 0; ax < 3; ++ax) {
			/* numpy axis ax is texture axis 2 - ax; one voxel of margin */
			fr->box_min[2 - ax] = fmaxf(0.0f, (float)(info.box_lo[ax] - 1) / a->grid);
			fr->box_max[2 - ax] = fminf(1.0f, (float)(info.box_hi[ax] + 2) / a->grid);
		}
		/* the glow, without the pack's padding: glow_size rows of glow_size texels per slice */
		const PackChunk* gc = pack_find(p, f, PACK_LEVEL_GLOW);
		if (!pack_unpack(p, gc, &chunk, &cap) || gc->size < pack_glow_bytes((uint32_t)a->glow_size)) {
			Aeron_LogError(VFX_LOG, "%s: frame %d's glow is missing or broken", path, f);
			ok = 0;
			break;
		}
		const size_t glow_row = (size_t)a->glow_size / 4 * 16; /* a row of blocks */
		for (int x = 0; x < a->glow_size; ++x)
			for (int by = 0; by < a->glow_size / 4; ++by)
				memcpy(glow + ((size_t)x * (a->glow_size / 4) + by) * glow_row,
					   chunk + ((size_t)x * (PACK_GLOW_TALL / 4) + by) * (PACK_GLOW_ROW / 4) * 16, glow_row);
		int tu, tw;
		glow_tile_of(a, f, &tu, &tw);
		ok = Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture  = a->glow,
																  .x        = tu * a->glow_size,
																  .width    = a->glow_size,
																  .height   = a->glow_size,
																  .z        = tw * a->glow_size,
																  .depth    = a->glow_size,
																  .raw_data = glow,
																  .raw_size = (uint32_t)glow_bytes });
		/* The resident levels: each brick in the next free slot, in the pack's order (Morton), and its index entry
		 * with that slot. */
		memset(index, 0, region_bytes);
		memset(flame_index, 0, flame_region_bytes);
		for (int L = STREAMED_LEVELS; ok && L < a->levels; ++L) {
			const PackChunk*     c = a->level_chunk[(size_t)f * a->levels + L];
			const PackLevelHead* h = pack_unpack(p, c, &chunk, &cap) ? VfxLevelHead(a, c, chunk, L) : NULL;
			if (!h) {
				Aeron_LogError(VFX_LOG, "%s: frame %d level %d is broken", path, f, L);
				ok = 0;
				break;
			}
			const uint8_t* src  = chunk + h->index_at;
			const uint8_t* fsrc = chunk + h->flame_index_at;
			const uint32_t nb   = h->nb;
			for (int k = 0; k < max_bricks * 2; ++k)
				brick_at[k] = (size_t)-1;
			/* the index's texels are 8 bytes (an occupied brick's slot in the low bytes of r, g and b, alpha 0x8000 and
			 * more), the flame index's 4 */
			for (uint32_t x = 0; x < nb; ++x)
				for (uint32_t y = 0; y < nb; ++y)
					for (uint32_t z = 0; z < nb; ++z) {
						const size_t s  = ((size_t)x * h->index_rows + y) * PACK_INDEX_ROW + z;
						const size_t at = (((size_t)x * a->res_h + y) * a->res_w) + a->res_offset[L] + z;
						memcpy(index + at * 8, src + s * 8, 8);
						memcpy(flame_index + at * 4, fsrc + s * 4, 4);
						if (src[s * 8 + 7] & 0x80) {
							const int i = src[s * 8 + 2] * ATLAS_SLOTS + src[s * 8];
							brick_at[i] = at;
							if (fsrc[s * 4] != 255)
								brick_at[max_bricks + fsrc[s * 4 + 1] * ATLAS_SLOTS + fsrc[s * 4]] = at;
						}
					}
			for (uint32_t i = 0; ok && i < h->bricks; ++i) {
				uint8_t slot[3];
				ok = brick_at[i] != (size_t)-1 && atlas_place(&coarse, chunk + h->density_at, (int)h->rows, (int)(i % ATLAS_SLOTS),
															  (int)(i / ATLAS_SLOTS), slot);
				if (ok) {
					uint8_t* e = index + brick_at[i] * 8;
					e[0] = slot[0], e[2] = slot[1], e[4] = slot[2];
				}
			}
			for (uint32_t i = 0; ok && i < h->flame_bricks; ++i) {
				const size_t at = brick_at[max_bricks + i];
				ok = at != (size_t)-1 && atlas_place(&flames, chunk + h->flames_at, (int)h->flame_rows, (int)(i % ATLAS_SLOTS),
													 (int)(i / ATLAS_SLOTS), flame_index + at * 4);
			}
			if (!ok)
				Aeron_LogError(VFX_LOG, "%s: frame %d level %d: its bricks don't match its index", path, f, L);
		}
		int ru, rw;
		region_of(a, f, &ru, &rw);
		ok = ok &&
			 Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = a->index, .x = ru, .width = a->res_w, .height = a->res_h, .z = rw,
																  .depth = a->res_h, .raw_data = index, .raw_size = (uint32_t)region_bytes }) &&
			 Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = a->flame_index, .x = ru, .width = a->res_w, .height = a->res_h,
																  .z = rw, .depth = a->res_h, .raw_data = flame_index, .raw_size = (uint32_t)flame_region_bytes });
	}
	ok = ok && atlas_flush(&coarse) && atlas_flush(&flames);
	ok = ok &&
		 Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = a->tables, .width = TABLE_W, .height = a->tables_h, .raw_data = tables,
															  .raw_size = (uint32_t)((size_t)TABLE_W * a->tables_h * 8) }) &&
		 Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = a->lut, .width = LUT_TAU, .height = a->lut_h, .raw_data = lut,
															  .raw_size = (uint32_t)((size_t)LUT_TAU * a->lut_h * 8) });
	if (ok)
		Aeron_LogInfo(VFX_LOG, "%s: %d frames; resident: %u + %u bricks (levels %d to %d, their flames)", path, a->frames, bricks, flame_bricks,
					  STREAMED_LEVELS, a->levels - 1);
	free(coarse.layer), free(flames.layer);
	free(index), free(flame_index), free(glow), free(tables), free(lut), free(brick_at), free(chunk);
	return ok;
}

AeronVolumeEffectAsset* AeronVolumeEffect_Load(AeronVfs* vfs, AeronVfsRoot root, const char* yaml_path, const char* volume_path) {
	AeronConfigFile* cfg = NULL;
	AeronConfigError err;
	memset(&err, 0, sizeof err);
	if (!yaml_path || !volume_path || !AeronConfigFile_LoadYamlEx(vfs, root, yaml_path, &cfg, &err)) {
		Aeron_LogError(VFX_LOG, "%s: can't read it (%s)", yaml_path ? yaml_path : "(null)", err.message);
		return NULL;
	}
	uint8_t* data = NULL;
	size_t   size = 0;
	if (!AeronVfs_ReadAll(vfs, root, volume_path, 0, &data, &size)) {
		Aeron_LogError(VFX_LOG, "%s: can't read it", volume_path);
		AeronConfigFile_Destroy(cfg);
		return NULL;
	}
	PackView p = { data, size, (const PackHeader*)data, NULL };
	int      ok = size >= sizeof(PackHeader) && !memcmp(p.head->magic, "XWAVOL1", 8) && p.head->version == PACK_VERSION &&
			 sizeof(PackHeader) + (size_t)p.head->chunk_count * sizeof(PackChunk) <= size && p.head->brick == BRICK &&
			 p.head->slot == SLOT && p.head->levels >= 1 && p.head->levels <= MAX_LEVELS && p.head->frames >= 1 &&
			 p.head->grid >= BRICK && p.head->glow_size >= 4 && p.head->glow_size % 4 == 0 && p.head->glow_size + 4 <= GLOW_TALL + 4 &&
			 p.head->voxel > 0.0f;
	if (!ok) {
		Aeron_LogError(VFX_LOG, "%s: not a version %d explosion volume this renderer reads", volume_path, PACK_VERSION);
		free(data);
		AeronConfigFile_Destroy(cfg);
		return NULL;
	}
	p.chunks                  = (const PackChunk*)(data + sizeof(PackHeader));
	AeronVolumeEffectAsset* a = calloc(1, sizeof *a);
	ok                        = a != NULL;
	if (ok) {
		const AeronConfigNode* r = AeronConfigFile_Root(cfg);
		a->frames        = (int)p.head->frames;
		a->levels        = (int)p.head->levels;
		a->grid          = (int)p.head->grid;
		a->glow_size     = (int)p.head->glow_size;
		a->voxel         = p.head->voxel;
		memcpy(a->origin, p.head->origin, sizeof a->origin);
		a->frame_seconds = (float)node_float(r, "frame_seconds", 1.0 / 24.0);
		const AeronConfigNode* axes = node_at(r, "axes");
		const AeronConfigNode* dax  = node_at(axes, "density_axis");
		a->density_top              = (float)node_float(axes, "density_top", 0.0);
		if (dax && strcmp(AeronConfigNode_String(dax, "asset"), "asset") != 0)
			a->density_top = 0.0f; /* over each frame's densest voxel */
		AeronColourTreatment_Read(&a->treatment, node_at(r, "colour_treatment"), yaml_path, VFX_LOG);
		/* the light curve, if the pack has one: one RGB value per frame */
		const AeronConfigNode* light = node_at(r, "light");
		a->light_peak                = (float)node_float(r, "light_peak_fit_units", 0.0);
		if (light && a->light_peak > 0.0f && AeronConfigNode_SequenceCount(light) == (size_t)a->frames &&
			(a->light = calloc((size_t)a->frames, sizeof *a->light)) != NULL) {
			for (int f = 0; f < a->frames && a->light; ++f)
				if (node_floats(AeronConfigNode_SequenceGet(light, (size_t)f), a->light[f], 3) != 3) {
					Aeron_LogWarn(VFX_LOG, "%s: the light curve's frame %d isn't three numbers; the explosion gives no light", yaml_path, f);
					free(a->light);
					a->light = NULL;
				}
		}
		for (int L = 0; L < a->levels; ++L) {
			a->level_n[L]  = a->grid >> L;
			a->level_nb[L] = (a->level_n[L] + BRICK - 1) / BRICK;
		}
		ok = a->levels > STREAMED_LEVELS && a->level_nb[0] <= PACK_INDEX_ROW && a->level_nb[0] + a->level_nb[1] <= MAX_TEXTURE_SIZE &&
			 (int)AeronConfigNode_Int(node_at(r, "frames"), a->frames) == a->frames;
		if (!ok)
			Aeron_LogError(VFX_LOG, "%s and %s don't match, or the pack has fewer than %d levels", yaml_path, volume_path,
						   STREAMED_LEVELS + 1);
		a->frame = ok ? calloc((size_t)a->frames, sizeof *a->frame) : NULL;
		ok       = ok && a->frame && load_frames(a, &p, volume_path);
	}
	AeronConfigFile_Destroy(cfg);
	if (!ok) {
		free(data);
		AeronVolumeEffect_Release(a);
		return NULL;
	}
	/* the pack stays in memory: the streamed levels are unpacked from it */
	a->pack      = data;
	a->pack_size = size;
	VfxStream_Register(a);
	return a;
}

void AeronVolumeEffect_Release(AeronVolumeEffectAsset* a) {
	if (!a)
		return;
	VfxStream_Forget(a);
	AeronTexture* t[] = { a->coarse, a->flames, a->index, a->flame_index, a->glow, a->tables, a->lut };
	for (size_t i = 0; i < sizeof t / sizeof t[0]; ++i)
		if (t[i])
			Aeron_DestroyTexture(t[i]);
	free(a->level_chunk);
	free(a->light);
	free(a->pack);
	free(a->frame);
	free(a);
}

int AeronVolumeEffect_FrameCount(const AeronVolumeEffectAsset* a) {
	return a ? a->frames : 0;
}

int AeronVolumeEffect_Light(const AeronVolumeEffectAsset* a, float time, float rgb[3], float* radius) {
	if (!a || !a->light || !rgb)
		return 0;
	const float t  = fminf(fmaxf(time, 0.0f), (float)(a->frames - 1));
	const int   f0 = (int)t, f1 = f0 + 1 < a->frames ? f0 + 1 : f0;
	const float w  = t - (float)f0;
	/* the fire's radiance in the units the march draws it: times the colour treatment's exposure */
	const float scale = a->light_peak * AeronColourTreatment_Exposure(&a->treatment);
	for (int c = 0; c < 3; ++c)
		rgb[c] = ((1.0f - w) * a->light[f0][c] + w * a->light[f1][c]) * scale;
	if (radius) {
		const VfxFrame* fr = &a->frame[w < 0.5f ? f0 : f1];
		float           side = 0.0f;
		for (int c = 0; c < 3 && !fr->empty; ++c)
			side = fmaxf(side, (fr->box_max[c] - fr->box_min[c]) * (float)a->grid * a->voxel);
		*radius = 0.5f * side;
	}
	return 1;
}

float AeronVolumeEffect_Extent(const AeronVolumeEffectAsset* a) {
	float extent = 0.0f;
	for (int f = 0; a && f < a->frames; ++f)
		for (int t = 0; t < 3 && !a->frame[f].empty; ++t)
			extent = fmaxf(extent, (a->frame[f].box_max[t] - a->frame[f].box_min[t]) * (float)a->grid * a->voxel);
	return extent;
}

float AeronVolumeEffect_FrameSeconds(const AeronVolumeEffectAsset* a) {
	return a ? a->frame_seconds : 0.0f;
}

/* ---- the frame's list ---- */

static AeronSceneVolumeFx* fx_of(AeronScene3D* s) {
	if (!s->volume_fx) {
		s->volume_fx = calloc(1, sizeof *s->volume_fx);
		if (s->volume_fx) {
			s->volume_fx->resolution  = 0.5f;
			s->volume_fx->brightness  = 1.0f;
			s->volume_fx->to_sun[0]   = 1.0f;
			s->volume_fx->sun_color[0] = s->volume_fx->sun_color[1] = s->volume_fx->sun_color[2] = 1.0f;
			s->volume_fx->lighting = (AeronSceneVolumeEffectLighting) {
				.fitted_illuminance = 1.0f, .point_lights = 1.0f, .ambient = 1.0f, .shadow_steps = 0, .shadowed_lights = 4,
				.weak_light = 0.01f };
		}
	}
	return s->volume_fx;
}

void AeronSceneVolumeFx_Begin(AeronScene3D* s) {
	if (s->volume_fx)
		s->volume_fx->count = 0;
}

int AeronScene_AddVolumeEffect(AeronScene3D* s, const AeronSceneVolumeEffectDesc* desc) {
	AeronSceneVolumeFx* fx = s ? fx_of(s) : NULL;
	if (!fx || !desc || !desc->asset || !(desc->scale > 0.0f) || fx->count >= MAX_EFFECTS)
		return 0;
	fx->list[fx->count++] = *desc;
	return 1;
}

void AeronScene_SetVolumeEffectSun(AeronScene3D* s, const float to_sun[3], const float color[3]) {
	AeronSceneVolumeFx* fx = s ? fx_of(s) : NULL;
	if (!fx || !to_sun || !color)
		return;
	memcpy(fx->to_sun, to_sun, sizeof fx->to_sun);
	normalize3(fx->to_sun);
	memcpy(fx->sun_color, color, sizeof fx->sun_color);
}

void AeronScene_SetVolumeEffectLighting(AeronScene3D* s, const AeronSceneVolumeEffectLighting* lighting) {
	AeronSceneVolumeFx* fx = s ? fx_of(s) : NULL;
	if (!fx || !lighting)
		return;
	fx->lighting                    = *lighting;
	fx->lighting.fitted_illuminance = lighting->fitted_illuminance > 0.0f ? lighting->fitted_illuminance : 1.0f;
	fx->lighting.point_lights       = fmaxf(lighting->point_lights, 0.0f);
	fx->lighting.ambient            = fmaxf(lighting->ambient, 0.0f);
	fx->lighting.shadow_steps       = lighting->shadow_steps < 0 ? 0 : lighting->shadow_steps > MAX_SHADOW_STEPS ? MAX_SHADOW_STEPS : lighting->shadow_steps;
	fx->lighting.shadowed_lights    = lighting->shadowed_lights < 0 ? 0 : lighting->shadowed_lights > POINT_LIGHTS_PER_EFFECT ? POINT_LIGHTS_PER_EFFECT : lighting->shadowed_lights;
	fx->lighting.weak_light         = fmaxf(lighting->weak_light, 0.0f);
}

void AeronScene_SetVolumeEffectBrightness(AeronScene3D* s, float brightness) {
	AeronSceneVolumeFx* fx = s ? fx_of(s) : NULL;
	if (fx)
		fx->brightness = isfinite(brightness) && brightness >= 0.0f ? brightness : 1.0f;
}

/* AeronScene_SetVolumeEffectQuality, and the automatic quality's budget (QUALITY_*), for every scene and the whole
 * session: the work a frame can take per second of frames, Aeron_GpuLatePresentCount when last read, the late frames
 * that count toward a fall and when the first of them came, and until when late frames don't count. */
static AeronVolumeEffectQuality g_quality = AERON_VOLUME_EFFECT_QUALITY_HIGH;
static struct {
	double   rate;
	uint32_t late_seen;
	int      started, late_frames;
	uint64_t settle_until_us, first_late_us;
} g_budget = { QUALITY_START_RATE, 0, 0, 0, 0, 0 };

void AeronScene_SetVolumeEffectQuality(AeronVolumeEffectQuality quality) {
	g_quality = quality < AERON_VOLUME_EFFECT_QUALITY_PERFORMANCE ? AERON_VOLUME_EFFECT_QUALITY_PERFORMANCE
			  : quality > AERON_VOLUME_EFFECT_QUALITY_HIGH       ? AERON_VOLUME_EFFECT_QUALITY_HIGH
																	: quality;
}

AeronVolumeEffectQuality AeronScene_VolumeEffectQuality(void) { return g_quality; }

void AeronScene_SetVolumeEffectResolution(AeronScene3D* s, float scale) {
	AeronSceneVolumeFx* fx = s ? fx_of(s) : NULL;
	if (fx)
		fx->resolution = scale < 0.0f ? 0.0f : scale > 1.0f ? 1.0f : scale;
}

void AeronSceneVolumeFx_Settings(AeronScene3D* s, float to_sun[3], float sun_color[3], AeronSceneVolumeEffectLighting* lighting,
								 float* brightness) {
	AeronSceneVolumeFx* fx = fx_of(s);
	if (!fx) {
		static const float x[3] = { 1.0f, 0.0f, 0.0f }, white[3] = { 1.0f, 1.0f, 1.0f };
		memcpy(to_sun, x, sizeof x);
		memcpy(sun_color, white, sizeof white);
		*lighting   = (AeronSceneVolumeEffectLighting) { .fitted_illuminance = 1.0f, .point_lights = 1.0f, .ambient = 1.0f };
		*brightness = 1.0f;
		return;
	}
	memcpy(to_sun, fx->to_sun, sizeof fx->to_sun);
	memcpy(sun_color, fx->sun_color, sizeof fx->sun_color);
	*lighting   = fx->lighting;
	*brightness = fx->brightness;
}

int AeronSceneVolumeFx_Wanted(const AeronScene3D* s) {
	const AeronSceneVolumeFx* fx = s->volume_fx;
	return fx && !fx->failed && fx->count > 0 && fx->resolution > 0.0f;
}

/* ---- GPU objects ---- */

/* The volume effects' shaders, pipelines and samplers, which don't depend on a scene: made once, by
 * AeronVolumeEffect_PrepareGpu while loading or at the first frame with effects, and released with the renderer. The
 * pipelines took 5.4 ms on an M4 Pro, and 220 ms under Metal's shader validation: made at the first explosion, they
 * held up its frame. */
static struct {
	int                    tried, failed, hooked;
	AeronComputePipeline * light_pipe, *shadow_pipe, *density_pipe, *march_comp_pipe, *depth_pipe;
	AeronShader *          vs, *march_fs, *composite_fs, *upsample_fs;
	AeronGraphicsPipeline *march_pipe, *upsample_pipe;
	AeronSampler *         linear, *point;
} g_gpu;

static void gpu_release(void) {
	AeronComputePipeline* computes[5] = { g_gpu.light_pipe, g_gpu.shadow_pipe, g_gpu.density_pipe, g_gpu.march_comp_pipe,
										  g_gpu.depth_pipe };
	for (int i = 0; i < 5; ++i)
		if (computes[i])
			Aeron_DestroyComputePipeline(computes[i]);
	if (g_gpu.march_pipe)
		Aeron_DestroyGraphicsPipeline(g_gpu.march_pipe);
	if (g_gpu.upsample_pipe)
		Aeron_DestroyGraphicsPipeline(g_gpu.upsample_pipe);
	AeronShader* shaders[4] = { g_gpu.vs, g_gpu.march_fs, g_gpu.composite_fs, g_gpu.upsample_fs };
	for (int i = 0; i < 4; ++i)
		if (shaders[i])
			Aeron_DestroyShader(shaders[i]);
	if (g_gpu.linear)
		Aeron_DestroySampler(g_gpu.linear);
	if (g_gpu.point)
		Aeron_DestroySampler(g_gpu.point);
	const int hooked = g_gpu.hooked;
	memset(&g_gpu, 0, sizeof g_gpu);
	g_gpu.hooked = hooked;
}

/* Makes the shared shaders, pipelines and samplers, once; 0 if they can't be made. */
static int gpu_make(void) {
	if (g_gpu.tried)
		return !g_gpu.failed;
	g_gpu.tried = 1;
	if (!g_gpu.hooked) {
		Aeron_AddRenderShutdownHook(gpu_release);
		g_gpu.hooked = 1;
	}
	g_gpu.light_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                            = "scene_volume_light.comp",
		.sampler_count                   = 8,
		.readonly_storage_buffer_count   = 2,
		.readwrite_storage_texture_count = 1,
		.uniform_buffer_count            = 1,
		.thread_count_x                  = 8,
		.thread_count_y                  = 8,
		.thread_count_z                  = 1,
	});
	g_gpu.shadow_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                            = "scene_volume_shadow.comp",
		.sampler_count                   = 1,
		.readonly_storage_buffer_count   = 2,
		.readwrite_storage_texture_count = 1,
		.uniform_buffer_count            = 1,
		.thread_count_x                  = 8,
		.thread_count_y                  = 8,
		.thread_count_z                  = 1,
	});
	g_gpu.density_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                            = "scene_volume_density.comp",
		.sampler_count                   = 3,
		.readonly_storage_buffer_count   = 1,
		.readwrite_storage_texture_count = 2,
		.uniform_buffer_count            = 1,
		/* one group per column of a grid */
		.thread_count_x                  = 1,
		.thread_count_y                  = 1,
		.thread_count_z                  = LIGHT_ATLAS_SIZE,
	});
	g_gpu.vs           = AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert", AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	g_gpu.march_fs     = AeronSceneInternal_CompileFogShader("scene_volume_march.frag", AERON_SHADER_STAGE_FRAGMENT, 9, 2, 0, 2);
	g_gpu.composite_fs = AeronSceneInternal_CompileShader("scene_volume_composite.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	g_gpu.upsample_fs     = AeronSceneInternal_CompileShader("scene_volume_upsample.frag", AERON_SHADER_STAGE_FRAGMENT, 4, 1, 0);
	g_gpu.linear       = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
																 .mag_filter = AERON_FILTER_LINEAR,
																 .mip_filter = AERON_FILTER_NEAREST,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	g_gpu.point        = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_NEAREST,
																 .mag_filter = AERON_FILTER_NEAREST,
																 .mip_filter = AERON_FILTER_NEAREST,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	g_gpu.march_comp_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                            = "scene_volume_march.comp",
		.sampler_count                   = 12,
		.readonly_storage_texture_count  = 2,
		.readonly_storage_buffer_count   = 2,
		.readwrite_storage_texture_count = 2,
		.readwrite_storage_buffer_count  = 1,
		.uniform_buffer_count            = 2,
		.thread_count_x                  = 8,
		.thread_count_y                  = 8,
		.thread_count_z                  = 1,
	});
	if (g_gpu.march_fs) {
		/* the nearest first: each explosion goes under what is drawn (premultiplied colour and opacity) */
		const AeronBlendStateDesc under = { .enabled   = 1,
											.src_color = AERON_BLEND_ONE_MINUS_DST_ALPHA,
											.dst_color = AERON_BLEND_ONE,
											.color_op  = AERON_BLEND_OP_ADD,
											.src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
											.dst_alpha = AERON_BLEND_ONE,
											.alpha_op  = AERON_BLEND_OP_ADD };
		/* the explosion layer: the nearest start and the farthest end with MAX, the opacity "under" */
		const AeronColorTargetStateDesc targets[2] = {
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, under },
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			  { .enabled   = 1,
				.src_color = AERON_BLEND_ONE,
				.dst_color = AERON_BLEND_ONE,
				.color_op  = AERON_BLEND_OP_MAX,
				.src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
				.dst_alpha = AERON_BLEND_ONE,
				.alpha_op  = AERON_BLEND_OP_ADD } },
		};
		g_gpu.march_pipe = g_gpu.vs ? AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
									  .vertex_shader      = g_gpu.vs,
									  .fragment_shader    = g_gpu.march_fs,
									  .color_target_count = 2,
									  .color_targets      = targets,
									  .sample_count       = AERON_SAMPLE_COUNT_1 })
								: NULL;
	}
	g_gpu.depth_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) { .name                            = "scene_volume_depth.comp",
																			 .sampler_count                   = 1,
																			 .readwrite_storage_texture_count = 2,
																			 .uniform_buffer_count            = 1,
																			 .thread_count_x                  = 8,
																			 .thread_count_y                  = 8,
																			 .thread_count_z                  = 1 });
	if (g_gpu.vs && g_gpu.upsample_fs) {
		const AeronColorTargetStateDesc targets[3] = { { AERON_TEXTURE_FORMAT_RGBA16_FLOAT, AeronSceneInternal_BlendOpaque() },
													   { AERON_TEXTURE_FORMAT_RGBA16_FLOAT, AeronSceneInternal_BlendOpaque() },
													   { AERON_TEXTURE_FORMAT_RGBA16_FLOAT, AeronSceneInternal_BlendOpaque() } };
		g_gpu.upsample_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader = g_gpu.vs, .fragment_shader = g_gpu.upsample_fs, .color_target_count = 3, .color_targets = targets,
			.sample_count = AERON_SAMPLE_COUNT_1 });
	}
	g_gpu.failed = !g_gpu.light_pipe || !g_gpu.density_pipe || !g_gpu.shadow_pipe || !g_gpu.vs || !g_gpu.march_fs ||
				   !g_gpu.composite_fs || !g_gpu.linear || !g_gpu.point || !g_gpu.march_pipe || !g_gpu.march_comp_pipe ||
				   !g_gpu.depth_pipe || !g_gpu.upsample_pipe;
	if (g_gpu.failed)
		Aeron_LogError(VFX_LOG, "the volume effects' shaders can't be made; they are off");
	return !g_gpu.failed;
}

int AeronVolumeEffect_PrepareGpu(void) { return gpu_make() && VfxStream_Prepare(); }

/* The scene's GPU objects: the shared ones (gpu_make), and its own buffers. */
static int fx_create(AeronSceneVolumeFx* fx) {
	if (fx->tried)
		return !fx->failed;
	fx->tried = 1;
	if (!gpu_make()) {
		fx->failed = 1;
		return 0;
	}
	fx->light_pipe = g_gpu.light_pipe, fx->shadow_pipe = g_gpu.shadow_pipe, fx->density_pipe = g_gpu.density_pipe;
	fx->march_comp_pipe = g_gpu.march_comp_pipe, fx->depth_pipe = g_gpu.depth_pipe;
	fx->vs = g_gpu.vs, fx->march_fs = g_gpu.march_fs, fx->composite_fs = g_gpu.composite_fs, fx->upsample_fs = g_gpu.upsample_fs;
	fx->march_pipe = g_gpu.march_pipe, fx->upsample_pipe = g_gpu.upsample_pipe;
	fx->linear = g_gpu.linear, fx->point = g_gpu.point;
	fx->jobs         = Aeron_CreateBuffer(&(AeronBufferDesc) { .size       = sizeof(VolumeLightJob) * MAX_EFFECTS,
															   .usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
															   .debug_name = "explosion light jobs" });
	fx->density_jobs = Aeron_CreateBuffer(&(AeronBufferDesc) { .size       = sizeof(VolumeLightJob) * MAX_EFFECTS,
															   .usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
															   .debug_name = "explosion density jobs" });
	fx->point_lights = Aeron_CreateBuffer(&(AeronBufferDesc) { .size       = sizeof fx->lights,
															   .usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
															   .debug_name = "explosion point lights" });
	fx->work_buf     = Aeron_CreateBuffer(&(AeronBufferDesc) { .size       = 2 * sizeof(uint32_t),
															   .usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_WRITE,
															   .debug_name = "explosion march work" });
	fx->work_rb      = Aeron_CreateBufferReadback(2 * sizeof(uint32_t));
	fx->march_params = Aeron_CreateBuffer(&(AeronBufferDesc) { .size       = sizeof fx->comp_params,
															   .usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
															   .debug_name = "explosion march settings" });
	fx->failed = !fx->jobs || !fx->density_jobs || !fx->point_lights || !fx->march_params || !fx->work_buf || !fx->work_rb;
	if (fx->failed)
		Aeron_LogError(VFX_LOG, "the volume effects' buffers can't be made; they are off");
	return !fx->failed;
}

static void fx_destroy_coarse(AeronSceneVolumeFx* fx) {
	AeronRenderTarget** rts[5] = { &fx->coarse_rt, &fx->coarse_layer_rt, &fx->coarse_depth_rt, &fx->edge_rt, &fx->march_depth_rt };
	for (int i = 0; i < 5; ++i)
		if (*rts[i]) {
			Aeron_DestroyRenderTarget(*rts[i]);
			*rts[i] = NULL;
		}
}

/* Releases the scene's own objects: the shaders, pipelines and samplers are shared (gpu_make). */
void AeronSceneVolumeFx_Release(AeronScene3D* s) {
	AeronSceneVolumeFx* fx = s->volume_fx;
	if (!fx)
		return;
	if (fx->march_params)
		Aeron_DestroyBuffer(fx->march_params);
	if (fx->march_masks)
		Aeron_DestroyBuffer(fx->march_masks);
	if (fx->work_buf)
		Aeron_DestroyBuffer(fx->work_buf);
	if (fx->work_rb)
		Aeron_DestroyBufferReadback(fx->work_rb);
	free(fx->masks);
	if (fx->composite_pipe)
		Aeron_DestroyGraphicsPipeline(fx->composite_pipe);
	if (fx->light_atlas)
		Aeron_DestroyTexture(fx->light_atlas);
	if (fx->density_atlas)
		Aeron_DestroyTexture(fx->density_atlas);
	if (fx->tau_atlas)
		Aeron_DestroyTexture(fx->tau_atlas);
	if (fx->shadow_atlas)
		Aeron_DestroyTexture(fx->shadow_atlas);
	if (fx->jobs)
		Aeron_DestroyBuffer(fx->jobs);
	if (fx->density_jobs)
		Aeron_DestroyBuffer(fx->density_jobs);
	if (fx->point_lights)
		Aeron_DestroyBuffer(fx->point_lights);
	if (fx->march_rt)
		Aeron_DestroyRenderTarget(fx->march_rt);
	if (fx->layer_rt)
		Aeron_DestroyRenderTarget(fx->layer_rt);
	fx_destroy_coarse(fx);
	free(fx);
	s->volume_fx = NULL;
}

/* ---- per view ---- */

/* The set resolution's march pixels, in render pixels. */
static int fx_base_block(const AeronSceneVolumeFx* fx) {
	const int block = (int)lroundf(1.0f / fx->resolution);
	return block < 1 ? 1 : block > 4 ? 4 : block;
}

/* The march targets at the view's size, and the part this frame marches; 0 on failure. */
static int fx_target(AeronSceneVolumeFx* fx, const AeronRectI* viewport) {
	fx->base_block = fx_base_block(fx);
	fx->block      = fx->quality_block > fx->base_block ? fx->quality_block : fx->base_block;
	fx->march_w = (viewport->width + fx->block - 1) / fx->block, fx->march_h = (viewport->height + fx->block - 1) / fx->block;
	const int w = (viewport->width + fx->base_block - 1) / fx->base_block, h = (viewport->height + fx->base_block - 1) / fx->base_block;
	if (fx->march_rt && fx->layer_rt && fx->coarse_rt && fx->march_depth_rt && fx->alloc_w == w && fx->alloc_h == h)
		return 1;
	fx_destroy_coarse(fx);
	if (fx->march_rt)
		Aeron_DestroyRenderTarget(fx->march_rt);
	if (fx->layer_rt)
		Aeron_DestroyRenderTarget(fx->layer_rt);
	/* written by the compute march */
	fx->march_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) { .width      = w,
																	   .height     = h,
																	   .format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
																	   .usage      = AERON_TEXTURE_USAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE,
																	   .debug_name = "explosion march" });
	/* read as a storage texture by what is drawn after the explosions, as the fog volume is */
	fx->layer_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width      = w,
		.height     = h,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ |
				 AERON_TEXTURE_USAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE,
		.debug_name = "explosion layer",
	});
	/* the coarse march's targets, at half the march's size, written and read by the compute march, and the edge
	 * marks, which the fragment march reads as a storage texture */
	const int cw = (w + 1) / 2, ch = (h + 1) / 2;
	fx->coarse_rt       = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
			  .width = cw, .height = ch, .format = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			  .usage = AERON_TEXTURE_USAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE, .debug_name = "explosion coarse march" });
	fx->coarse_layer_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width = cw, .height = ch, .format = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage = AERON_TEXTURE_USAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE, .debug_name = "explosion coarse layer" });
	fx->coarse_depth_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) { .width      = cw,
																			  .height     = ch,
																			  .format     = AERON_TEXTURE_FORMAT_R32_FLOAT,
																			  .usage      = AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ |
																					   AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
																			  .debug_name = "explosion coarse depth" });
	fx->edge_rt         = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width      = w,
		.height     = h,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ,
		.debug_name = "explosion coarse march's edges",
	});
	fx->march_depth_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) { .width      = w,
																			 .height     = h,
																			 .format     = AERON_TEXTURE_FORMAT_R32_FLOAT,
																			 .usage      = AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ |
																					  AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
																			 .debug_name = "explosion march depth" });
	/* the compute march's tiles: the march's, and the coarse image's at most */
	fx->mask_tiles = ((w + 7) / 8) * ((h + 7) / 8) + ((cw + 7) / 8) * ((ch + 7) / 8);
	free(fx->masks);
	fx->masks = calloc((size_t)fx->mask_tiles * 2u, sizeof *fx->masks);
	if (fx->march_masks)
		Aeron_DestroyBuffer(fx->march_masks);
	fx->march_masks = Aeron_CreateBuffer(&(AeronBufferDesc) {
		.size       = (uint32_t)((size_t)fx->mask_tiles * 2u * sizeof *fx->masks),
		.usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
		.debug_name = "explosion march tiles" });
	fx->alloc_w = w, fx->alloc_h = h;
	return fx->march_rt != NULL && fx->layer_rt != NULL && fx->coarse_rt != NULL && fx->coarse_layer_rt != NULL &&
		   fx->coarse_depth_rt != NULL && fx->edge_rt != NULL && fx->march_depth_rt != NULL && fx->masks != NULL && fx->march_masks != NULL;
}

/* The shadow grids' atlas, at least `depth` texels deep (32 at first, then
 * doubling). The light pass reads it on every frame, so it exists even
 * without shadows. */
static int fx_shadow_atlas(AeronSceneVolumeFx* fx, int depth) {
	if (fx->shadow_atlas && fx->shadow_depth >= depth)
		return 1;
	int d = 32;
	while (d < depth)
		d *= 2;
	if (d > SHADOW_ATLAS_MAX_DEPTH)
		return 0;
	if (fx->shadow_atlas)
		Aeron_DestroyTexture(fx->shadow_atlas);
	fx->shadow_atlas = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width      = SHADOW_ATLAS_SIZE,
		.height     = SHADOW_ATLAS_SIZE,
		.depth      = d,
		.mip_count  = 1,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
		.debug_name = "explosion shadow grids",
	});
	fx->shadow_depth = fx->shadow_atlas ? d : 0;
	return fx->shadow_atlas != NULL;
}

/* Whether two light jobs give the same density and optical depth toward the sun (scene_volume_density.comp): the same
 * fields but the lights (point_lights, point_scale, ambient_scale, shadows). */
static int density_key_equal(const VolumeLightJob* a, const VolumeLightJob* b) {
	return memcmp(a, b, offsetof(VolumeLightJob, point_lights)) == 0 && memcmp(a->tables, b->tables, sizeof a->tables) == 0;
}

static int fx_light_atlas(AeronSceneVolumeFx* fx, int depth) {
	if (fx->light_atlas && fx->light_depth >= depth)
		return 1;
	/* in steps of 256: doubling would make 2048 for 1100 */
	const int d = (depth + 255) / 256 * 256;
	if (d > LIGHT_ATLAS_MAX_DEPTH)
		return 0;
	if (fx->light_atlas)
		Aeron_DestroyTexture(fx->light_atlas);
	if (fx->density_atlas)
		Aeron_DestroyTexture(fx->density_atlas);
	if (fx->tau_atlas)
		Aeron_DestroyTexture(fx->tau_atlas);
	++fx->atlas_generation;
	fx->light_atlas = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width      = LIGHT_ATLAS_SIZE,
		.height     = LIGHT_ATLAS_SIZE,
		.depth      = d,
		.mip_count  = 1,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
		.debug_name = "explosion light grids",
	});
	/* 32-bit floats: the sun's optical depth adds them up, as it did when it read the bricks itself */
	fx->density_atlas = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width      = LIGHT_ATLAS_SIZE,
		.height     = LIGHT_ATLAS_SIZE,
		.depth      = d,
		.mip_count  = 1,
		.format     = AERON_TEXTURE_FORMAT_R32_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
		.debug_name = "explosion light grids' density",
	});
	fx->tau_atlas = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width      = LIGHT_ATLAS_SIZE,
		.height     = LIGHT_ATLAS_SIZE,
		.depth      = d,
		.mip_count  = 1,
		.format     = AERON_TEXTURE_FORMAT_R32_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
		.debug_name = "explosion light grids' optical depth",
	});
	if (!fx->light_atlas || !fx->density_atlas || !fx->tau_atlas) {
		if (fx->light_atlas)
			Aeron_DestroyTexture(fx->light_atlas);
		if (fx->density_atlas)
			Aeron_DestroyTexture(fx->density_atlas);
		if (fx->tau_atlas)
			Aeron_DestroyTexture(fx->tau_atlas);
		fx->light_atlas = NULL, fx->density_atlas = NULL, fx->tau_atlas = NULL;
	}
	fx->light_depth = fx->light_atlas ? d : 0;
	return fx->light_atlas != NULL;
}

/* The scene's point lights that reach an explosion, into fx->lights from
 * fx->light_count on, in its texture coordinates: `rot` turns the volume's
 * axes into the scene's, `centre` and `radius` bound its box (scene units).
 * The lights are the scene's own, packed once per frame as its upload packs
 * them (fx->scene_lights; the merged spot lights it adds for far views stand
 * for these). With more than POINT_LIGHTS_PER_EFFECT,
 * the ones giving the most light at the centre are kept. They are sorted
 * by that light, the brightest first, so the shadow budget
 * (AeronSceneVolumeEffectLighting.shadowed_lights) goes to the first ones.
 * Returns how many. */
static int effect_lights(AeronSceneVolumeFx* fx, const AeronSceneVolumeEffectDesc* d,
						 const AeronVolumeEffectAsset* a, const float rot[9], const float centre[3], float radius) {
	if (fx->lighting.point_lights <= 0.0f)
		return 0;
	VolumePointLight* out = &fx->lights[fx->light_count];
	/* the brightest lights' numbers in fx->scene_lights and how much light each gives; only those are packed */
	float             score[POINT_LIGHTS_PER_EFFECT];
	int               pick[POINT_LIGHTS_PER_EFFECT];
	int               count = 0, weakest = -1;
	const float       n = (float)a->grid, scale = d->scale;
	for (int i = 0; i < fx->scene_light_count; ++i) {
		const AeronScenePointLightGPU* l     = &fx->scene_lights[i].l;
		const float                    range = fx->scene_lights[i].range, weak = fx->scene_lights[i].weak;
		const float to[3] = { l->position_range[0] - centre[0], l->position_range[1] - centre[1],
							  l->position_range[2] - centre[2] };
		/* beyond its reach: what it lights, up to its range or where it falls under the weak share */
		const float reach = radius + fminf(range, weak) + l->half_axis[3];
		const float dist2 = dot3(to, to);
		if (dist2 > reach * reach)
			continue;
		const float dist   = sqrtf(dist2);
		const float own[3] = { l->position_range[0] - d->position[0], l->position_range[1] - d->position[1],
							   l->position_range[2] - d->position[2] };
		if (dist > reach || sqrtf(dot3(own, own)) < OWN_LIGHT_FRACTION * radius)
			continue;
		/* how much light it gives at the centre, to keep the brightest */
		const float near = fmaxf(dist - l->half_axis[3], 0.5f * radius);
		const float e    = fx->scene_lights[i].peak / (near * near);
		int         slot = count;
		if (count == POINT_LIGHTS_PER_EFFECT) {
			/* the weakest kept light, found again only after one was replaced */
			if (weakest < 0) {
				weakest = 0;
				for (int k = 1; k < count; ++k)
					if (score[k] < score[weakest])
						weakest = k;
			}
			if (score[weakest] >= e)
				continue;
			slot    = weakest;
			weakest = -1;
		} else {
			++count;
		}
		score[slot] = e;
		pick[slot]  = i;
	}
	/* the brightest first (insertion sort: at most POINT_LIGHTS_PER_EFFECT) */
	for (int i = 1; i < count; ++i)
		for (int k = i; k > 0 && score[k] > score[k - 1]; --k) {
			const float sk = score[k];
			const int   pk = pick[k];
			score[k] = score[k - 1], pick[k] = pick[k - 1];
			score[k - 1] = sk, pick[k - 1] = pk;
		}
	for (int k = 0; k < count; ++k) {
		const AeronScenePointLightGPU* l    = &fx->scene_lights[pick[k]].l;
		const uint32_t                 kind = fx->scene_lights[pick[k]].kind;
		const float                    weak = fx->scene_lights[pick[k]].weak;
		VolumePointLight*              g    = &out[k];
		memset(g, 0, sizeof *g);
		/* the position: scene -> volume metres -> texture coordinates (texture axis t is volume axis 2 - t) */
		const float rel[3] = { (l->position_range[0] - d->position[0]) / scale, (l->position_range[1] - d->position[1]) / scale,
							   (l->position_range[2] - d->position[2]) / scale };
		float       local[3], axis[3], dir[3];
		mat3_tmul(rot, rel, local);
		mat3_tmul(rot, l->half_axis, axis);
		mat3_tmul(rot, l->direction, dir);
		for (int t = 0; t < 3; ++t) {
			g->position[t]  = ((local[2 - t] - a->origin[2 - t]) / a->voxel + 0.5f) / n;
			g->half_axis[t] = axis[2 - t] / scale;
			g->direction[t] = dir[2 - t];
			/* the illuminance 1 m of the simulation away: 1 / scale^2 of the scene's 1 unit away */
			g->color[t] = l->color[t] / (scale * scale);
		}
		g->position[3]  = l->position_range[3] * scale * scale;
		g->spot[2]      = weak < INFINITY ? (weak / scale) * (weak / scale) : 1e30f;
		g->color[3]     = (l->color[3] / scale) * (l->color[3] / scale);
		g->half_axis[3] = l->half_axis[3] > 0.0f ? scale / l->half_axis[3] : 0.0f;
		if (kind == 1) {
			g->direction[3] = 2.0f;
			g->spot[0]      = l->direction[3];
			g->spot[1]      = l->half_axis[0];
			g->half_axis[0] = g->half_axis[1] = g->half_axis[2] = g->half_axis[3] = 0.0f;
		} else if (l->color[3] < 0.0f) {
			g->direction[3] = 1.0f;
		}
	}
	return count;
}

/* The scissor of a box (centre and half extents along three axes, scene
 * space) in march pixels; the whole target when a corner is behind the
 * camera. 0 when it is off screen. */
static int box_rect(const AeronScene3D* s, const AeronSceneVolumeFx* fx, const float view_proj[16], const float centre[3],
					const float axes[3][3], AeronRectI* out) {
	float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
	for (int c = 0; c < 8; ++c) {
		float p[3];
		for (int a = 0; a < 3; ++a)
			p[a] = centre[a] + ((c & 1) ? 1.0f : -1.0f) * axes[0][a] + ((c & 2) ? 1.0f : -1.0f) * axes[1][a] +
				   ((c & 4) ? 1.0f : -1.0f) * axes[2][a];
		const float* m = view_proj;
		const float  x = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
		const float  y = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
		const float  w = m[12] * p[0] + m[13] * p[1] + m[14] * p[2] + m[15];
		if (w <= s->camera.near_z * 0.5f) {
			*out = (AeronRectI) { 0, 0, fx->march_w, fx->march_h };
			return 1;
		}
		const float nx = x / w, ny = y / w;
		lo[0] = fminf(lo[0], nx), hi[0] = fmaxf(hi[0], nx);
		lo[1] = fminf(lo[1], ny), hi[1] = fmaxf(hi[1], ny);
	}
	/* NDC to the viewport's pixels (y down), then to march pixels */
	const float vw = (float)s->camera.viewport.width / fx->block, vh = (float)s->camera.viewport.height / fx->block;
	int         x0 = (int)floorf((lo[0] * 0.5f + 0.5f) * vw) - 1, x1 = (int)ceilf((hi[0] * 0.5f + 0.5f) * vw) + 1;
	int         y0 = (int)floorf((0.5f - hi[1] * 0.5f) * vh) - 1, y1 = (int)ceilf((0.5f - lo[1] * 0.5f) * vh) + 1;
	x0 = x0 < 0 ? 0 : x0, y0 = y0 < 0 ? 0 : y0;
	x1 = x1 > fx->march_w ? fx->march_w : x1, y1 = y1 > fx->march_h ? fx->march_h : y1;
	if (x1 <= x0 || y1 <= y0)
		return 0;
	*out = (AeronRectI) { x0, y0, x1 - x0, y1 - y0 };
	return 1;
}

/* Whether draw a goes before draw b (ORDER_OVERLAP). */
static int draw_before(const VfxDraw* a, const VfxDraw* b) {
	if (fabsf(a->distance - b->distance) > ORDER_OVERLAP * fminf(a->radius, b->radius))
		return a->distance < b->distance;
	if (a->last_rank >= 0 && b->last_rank >= 0)
		return a->last_rank < b->last_rank;
	if (a->radius != b->radius)
		return a->radius > b->radius;
	return a->id < b->id;
}

/* Sorts the draws into the march's order (ORDER_OVERLAP) and remembers it for the next frame. The rule isn't a strict
 * ordering when three explosions are close in depth, so a plain sort can't be used. Instead, this starts from last
 * frame's order, inserts the new draws by the rule, then runs an insertion sort, which only compares neighbours, to
 * move the draws that came clearly nearer. */
static void order_draws(AeronSceneVolumeFx* fx) {
	int order[MAX_EFFECTS], n = 0;
	for (int i = 0; i < fx->draw_count; ++i) {
		VfxDraw* dr   = &fx->draws[i];
		dr->last_rank = -1;
		for (int k = 0; k < fx->order_count && dr->id && dr->last_rank < 0; ++k)
			if (fx->order_id[k] == dr->id)
				dr->last_rank = k;
	}
	/* last frame's order */
	for (int i = 0; i < fx->draw_count; ++i) {
		if (fx->draws[i].last_rank < 0)
			continue;
		int j = n++;
		for (; j > 0 && fx->draws[order[j - 1]].last_rank > fx->draws[i].last_rank; --j)
			order[j] = order[j - 1];
		order[j] = i;
	}
	/* each new draw goes before the first draw it goes before */
	for (int i = 0; i < fx->draw_count; ++i) {
		if (fx->draws[i].last_rank >= 0)
			continue;
		int at = 0;
		while (at < n && !draw_before(&fx->draws[i], &fx->draws[order[at]]))
			++at;
		for (int j = n++; j > at; --j)
			order[j] = order[j - 1];
		order[at] = i;
	}
	for (int i = 1; i < n; ++i) {
		const int x = order[i];
		int       j = i;
		for (; j > 0 && draw_before(&fx->draws[x], &fx->draws[order[j - 1]]); --j)
			order[j] = order[j - 1];
		order[j] = x;
	}
	for (int i = 0; i < n; ++i)
		fx->sorted[i] = fx->draws[order[i]];
	memcpy(fx->draws, fx->sorted, sizeof fx->draws[0] * (size_t)n);
	fx->order_count = fx->draw_count;
	for (int i = 0; i < fx->draw_count; ++i)
		fx->order_id[i] = fx->draws[i].id;
}

/* The composite's pipeline, for the forward pass's format and samples. */
static int fx_composite_pipeline(const AeronScene3D* s, AeronSceneVolumeFx* fx) {
	if (fx->composite_pipe && fx->composite_format == s->color_format && fx->composite_samples == s->sample_count)
		return 1;
	if (fx->composite_pipe)
		Aeron_DestroyGraphicsPipeline(fx->composite_pipe);
	/* premultiplied "over"; the target's alpha is kept */
	const AeronBlendStateDesc blend = { .enabled   = 1,
										.src_color = AERON_BLEND_ONE,
										.dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
										.color_op  = AERON_BLEND_OP_ADD,
										.src_alpha = AERON_BLEND_ZERO,
										.dst_alpha = AERON_BLEND_ONE,
										.alpha_op  = AERON_BLEND_OP_ADD };
	fx->composite_pipe              = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
        .vertex_shader   = fx->vs,
        .fragment_shader = fx->composite_fs,
        .color_format    = s->color_format,
        .depth_format    = AERON_TEXTURE_FORMAT_D32_FLOAT,
        .blend           = blend,
        .sample_count    = s->sample_count,
    });
	fx->composite_format  = s->color_format;
	fx->composite_samples = s->sample_count;
	if (!fx->composite_pipe)
		Aeron_LogError(VFX_LOG, "the explosions' composite pipeline can't be made");
	return fx->composite_pipe != NULL;
}

/* Sets up the view's explosions and records their light pass. Before the
 * scene's render passes. */
/* Whether a box (centre and half extents along three axes, scene space)
 * can be seen with view-projection `view_proj`: some of it is in front of
 * the near plane and inside the viewport. */
static int box_visible(const float view_proj[16], float near_z, const float centre[3], const float axes[3][3]) {
	float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
	for (int c = 0; c < 8; ++c) {
		float p[3];
		for (int a = 0; a < 3; ++a)
			p[a] = centre[a] + ((c & 1) ? 1.0f : -1.0f) * axes[0][a] + ((c & 2) ? 1.0f : -1.0f) * axes[1][a] +
				   ((c & 4) ? 1.0f : -1.0f) * axes[2][a];
		const float* m = view_proj;
		const float  w = m[12] * p[0] + m[13] * p[1] + m[14] * p[2] + m[15];
		if (w <= near_z * 0.5f)
			return 1;
		const float x = (m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3]) / w;
		const float y = (m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7]) / w;
		lo[0] = fminf(lo[0], x), hi[0] = fmaxf(hi[0], x);
		lo[1] = fminf(lo[1], y), hi[1] = fmaxf(hi[1], y);
	}
	return hi[0] >= -1.0f && lo[0] <= 1.0f && hi[1] >= -1.0f && lo[1] <= 1.0f;
}

/* What explosion `id` got the frame before, or NULL. */
static const VfxLast* last_of(const AeronSceneVolumeFx* fx, uint32_t id) {
	for (int k = 0; k < fx->last_count && id; ++k)
		if (fx->last[k].id == id)
			return &fx->last[k];
	return NULL;
}

/* The level for level of detail `lod`: the nearest one, or `before` (-1: none) until `lod` moves LEVEL_HYSTERESIS past
 * the halfway point to another level. */
static int stable_level(float lod, int before) {
	if (before >= 0 && fabsf(lod - (float)before) < 0.5f + LEVEL_HYSTERESIS)
		return before;
	return (int)roundf(lod);
}

/* An explosion's frame in the scene: its orientation and box, how far it is, its light grid's axes and size, and the
 * levels the light grid and the march read (the march's from the centre camera, as each view picks its own in
 * AeronSceneVolumeFx_Prepare). */
typedef struct VfxSetup {
	float rot[9], centre[3], axes[3][3], box_half_local[3], dist;
	float to_light[3], gaxes[3][3], half[3], box_centre[3], cell_m;
	float fraction; /* half its largest side over the half width the centre camera sees at its distance */
	int   res, light_level, march_level;
} VfxSetup;

/* What of explosion `d`'s setup depends on its light grid's size `res`: the cells' width and the level the grid
 * reads. */
static void setup_grid(const AeronSceneVolumeFx* fx, const AeronSceneVolumeEffectDesc* d, VfxSetup* o, int res) {
	const AeronVolumeEffectAsset* a      = d->asset;
	const float                   size_m = (float)a->grid * a->voxel;
	o->res                               = res;
	o->cell_m                            = fmaxf(fmaxf(o->half[0], o->half[1]), o->half[2]) * 2.0f * size_m / (float)o->res;
	const VfxLast* before                = last_of(fx, d->id);
	const float    light                 = fminf(fmaxf(log2f(o->cell_m / a->voxel), 0.0f), (float)(a->levels - 1));
	o->light_level                       = stable_level(light, before ? before->light_level : -1);
}

/* 0 when no view sees frame f of explosion d. `res` is its light grid's size (0: by its size on screen). */
static int effect_setup(const AeronScene3D* s, const AeronSceneVolumeFx* fx, const AeronSceneVolumeEffectDesc* d, int f,
						const float (*view_proj)[16], int views, int res, VfxSetup* o) {
	const AeronVolumeEffectAsset* a   = d->asset;
	const VfxFrame*               fr  = &a->frame[f];
	const AeronSceneCamera*       cam = &s->camera;
	float                         q[4] = { d->rotation[0], d->rotation[1], d->rotation[2], d->rotation[3] };
	const float                   qn   = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
	if (!(qn > 0.0f))
		q[0] = 1.0f, q[1] = q[2] = q[3] = 0.0f;
	else
		q[0] /= qn, q[1] /= qn, q[2] /= qn, q[3] /= qn;
	quat_to_mat3(q, o->rot); /* volume -> scene */
	const float n = (float)a->grid, size_m = n * a->voxel;
	/* the box: texture coordinates to volume metres (texture axis t is volume axis 2 - t) */
	float box_c_local[3];
	for (int t = 0; t < 3; ++t) {
		box_c_local[2 - t]       = a->origin[2 - t] + (0.5f * (fr->box_min[t] + fr->box_max[t]) * n - 0.5f) * a->voxel;
		o->box_half_local[2 - t] = 0.5f * (fr->box_max[t] - fr->box_min[t]) * size_m;
	}
	mat3_mul(o->rot, box_c_local, o->centre);
	for (int a3 = 0; a3 < 3; ++a3)
		o->centre[a3] = o->centre[a3] * d->scale + d->position[a3];
	for (int ax = 0; ax < 3; ++ax) {
		const float e[3] = { ax == 0 ? o->box_half_local[0] : 0.0f, ax == 1 ? o->box_half_local[1] : 0.0f, ax == 2 ? o->box_half_local[2] : 0.0f };
		mat3_mul(o->rot, e, o->axes[ax]);
		for (int a3 = 0; a3 < 3; ++a3)
			o->axes[ax][a3] *= d->scale;
	}
	int seen = 0;
	for (int v = 0; v < views && v < AERON_MAX_VIEWS && !seen; ++v)
		seen = box_visible(view_proj[v], cam->near_z, o->centre, (const float(*)[3])o->axes);
	if (!seen)
		return 0;
	const float dv[3] = { o->centre[0] - cam->pos[0], o->centre[1] - cam->pos[1], o->centre[2] - cam->pos[2] };
	o->dist           = fmaxf(sqrtf(dot3(dv, dv)), 1e-3f);
	/* the light grid: 64^3 above 12% of the march's width, 32^3 below. 128^3 for close explosions cost 0.16 ms more
	 * for barely visible differences. */
	const float tan_h  = tanf(cam->h_half_rad);
	float       extent = 0.0f;
	for (int t = 0; t < 3; ++t)
		extent = fmaxf(extent, (fr->box_max[t] - fr->box_min[t]) * size_m);
	const float fraction = 0.5f * extent * d->scale / (o->dist * tan_h);
	o->fraction          = fraction;
	o->res               = res > 0 ? res : fraction > LARGE_GRID_FRACTION ? LIGHT_ATLAS_SIZE : SMALL_GRID;
	mat3_tmul(o->rot, fx->to_sun, o->to_light);
	normalize3(o->to_light);
	/* the light grid's axes in texture coordinates: z along the light's travel */
	float* az = o->gaxes[2];
	float* ax = o->gaxes[0];
	float* ay = o->gaxes[1];
	az[0] = -o->to_light[2], az[1] = -o->to_light[1], az[2] = -o->to_light[0];
	const float ref[3] = { fabsf(az[0]) < 0.9f ? 1.0f : 0.0f, fabsf(az[0]) < 0.9f ? 0.0f : 1.0f, 0.0f };
	cross3(ref, az, ax);
	normalize3(ax);
	cross3(az, ax, ay);
	for (int t = 0; t < 3; ++t)
		o->box_centre[t] = 0.5f * (fr->box_min[t] + fr->box_max[t]);
	for (int g = 0; g < 3; ++g) {
		o->half[g] = 0.0f;
		for (int t = 0; t < 3; ++t)
			o->half[g] += fabsf(o->gaxes[g][t]) * 0.5f * (fr->box_max[t] - fr->box_min[t]);
		o->half[g] = fmaxf(o->half[g], 1e-4f);
	}
	setup_grid(fx, d, o, o->res);
	const VfxLast* before = last_of(fx, d->id);
	/* the march's level: one step per march pixel's width at the explosion's centre, at least one voxel */
	int block = (int)lroundf(1.0f / fx->resolution);
	block     = block < 1 ? 1 : block > 4 ? 4 : block;
	const float march_px = 2.0f * tan_h * (float)block / (float)(cam->viewport.width > 0 ? cam->viewport.width : 1);
	const float pixel_m  = o->dist * march_px / d->scale;
	const float lod      = fminf(fmaxf(0.0f, log2f(pixel_m / a->voxel)), (float)(a->levels - 1));
	o->march_level       = stable_level(lod, before ? before->march_level : -1);
	return 1;
}

/* Asks for the streamed levels a frame is read at with the march at level `march` and the light grid at `light`:
 * those levels, and level 1 for the temperature at level 0. */
static void want_levels(const AeronVolumeEffectAsset* a, int f, int march, int light, float seconds_until_due) {
	const int want[4] = { march, march == 0 ? 1 : -1, light, light == 0 ? 1 : -1 };
	for (int k = 0; k < 4; ++k)
		if (want[k] >= 0 && want[k] < STREAMED_LEVELS)
			VfxStream_Want(a, f, want[k], seconds_until_due);
}

/* The automatic quality, once per frame before the views (QUALITY_*): reads the march's work, updates the budget, and
 * chooses the march pixels' width for this frame's views. */
static void quality_update(AeronSceneVolumeFx* fx) {
	const int base = fx_base_block(fx);
	++fx->frame_serial;
	if (g_quality == AERON_VOLUME_EFFECT_QUALITY_HIGH) {
		fx->quality_block = base, fx->work_known = 0, fx->finer_since_us = 0;
		return;
	}
	/* the work per frame since the last count read, at the set resolution: each tile's first pixel was counted, times
	 * the square of its march pixels' width (march_dispatch) */
	uint32_t got[2];
	if (Aeron_PollBufferReadback(fx->work_rb, got) && got[1] != fx->work_serial) {
		if (fx->work_known && got[1] - fx->work_serial < 1000u)
			fx->work = (double)(uint32_t)(got[0] - fx->work_total) * 64.0 / (double)(base * base) / (double)(got[1] - fx->work_serial);
		fx->work_total = got[0], fx->work_serial = got[1], fx->work_known = 1;
	}
	if (fx->count == 0)
		fx->work = 0.0;
	/* the budget */
	const uint64_t now        = Aeron_NowUs();
	const uint32_t late_count = Aeron_GpuLatePresentCount();
	const uint32_t late       = g_budget.started ? late_count - g_budget.late_seen : 0u;
	g_budget.late_seen = late_count, g_budget.started = 1;
	const double rate   = Aeron_PresentationRate() > 1.0 ? Aeron_PresentationRate() : 60.0;
	const int    block  = fx->quality_block > base ? fx->quality_block : base;
	const double cost   = fx->work * (double)(base * base) / (double)(block * block);
	const double budget = g_budget.rate / rate;
	/* late frames the explosions likely caused: their work at the set resolution is near the budget or over it */
	if (late && now >= g_budget.settle_until_us && fx->work >= QUALITY_LATE_MIN * budget) {
		if (!g_budget.late_frames || now - g_budget.first_late_us > (uint64_t)(QUALITY_LATE_WINDOW_S * 1e6))
			g_budget.late_frames = 0, g_budget.first_late_us = now;
		g_budget.late_frames += (int)(late < 100u ? late : 100u);
		const double lower = fmax(QUALITY_MIN_RATE, QUALITY_LATE_SHARE * cost * rate);
		if (g_budget.late_frames >= QUALITY_LATE_FRAMES) {
			g_budget.late_frames = 0;
			if (lower < g_budget.rate) {
				g_budget.rate            = lower;
				g_budget.settle_until_us = now + (uint64_t)(QUALITY_SETTLE_S * 1e6);
				Aeron_LogDebug(VFX_LOG, "explosions' budget: %.0f steps a frame, after late frames", g_budget.rate / rate);
			}
		}
	}
	/* the finest march pixels whose work fits: coarser ones at once, finer ones one step at a time */
	const double fit  = (g_quality == AERON_VOLUME_EFFECT_QUALITY_PERFORMANCE ? 0.5 : 1.0) * g_budget.rate / rate;
	int          want = base;
	while (want < QUALITY_MAX_BLOCK && fx->work * (double)(base * base) / (double)(want * want) > fit)
		++want;
	int next = block;
	if (want > block) {
		next = want, fx->finer_since_us = 0;
	} else if (want < block &&
			   fx->work * (double)(base * base) / (double)((block - 1) * (block - 1)) <= QUALITY_FINER_SHARE * fit) {
		if (!fx->finer_since_us)
			fx->finer_since_us = now;
		else if (now - fx->finer_since_us >= (uint64_t)(QUALITY_FINER_S * 1e6))
			next = block - 1, fx->finer_since_us = 0;
	} else {
		fx->finer_since_us = 0;
	}
	if (next != block)
		Aeron_LogDebug(VFX_LOG, "march pixels %d render pixels wide (work %.0f a frame, budget %.0f)", next, fx->work, fit);
	fx->quality_block = next;
}

int AeronSceneVolumeFx_PrepareFrame(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneVolumeFx* fx = s->volume_fx;
	if (fx) {
		fx->frame_ready = 0, fx->light_count = 0;
		for (int i = 0; i < MAX_EFFECTS; ++i)
			fx->grids[i].ok = 0;
		quality_update(fx);
	}
	if (!AeronSceneVolumeFx_Wanted(s))
		return 1;
	if (!fx_create(fx))
		return 1;
	/* the scene's point lights, packed once for every explosion's choice; those without a finite range never are */
	fx->scene_light_count = 0;
	for (int i = 0; i < s->light_count && fx->lighting.point_lights > 0.0f && fx->scene_light_count < AERON_SCENE_MAX_LIGHTS; ++i) {
		AeronScenePointLightGPU l;
		const uint32_t          kind = AeronSceneInternal_PackPointLight(&s->lights[i], &l);
		if (!(l.position_range[3] < INFINITY) || !(l.position_range[3] > 0.0f))
			continue;
		const float peak = fmaxf(fmaxf(l.color[0], l.color[1]), l.color[2]);
		/* where its light falls under the weak share of the fitted illuminance: farther, it's skipped */
		const float weak = fx->lighting.weak_light > 0.0f
							   ? sqrtf(peak * fx->lighting.point_lights / (fx->lighting.weak_light * fx->lighting.fitted_illuminance))
							   : INFINITY;
		fx->scene_lights[fx->scene_light_count].l     = l;
		fx->scene_lights[fx->scene_light_count].kind  = kind;
		fx->scene_lights[fx->scene_light_count].range = 1.0f / sqrtf(l.position_range[3]);
		fx->scene_lights[fx->scene_light_count].peak  = peak;
		fx->scene_lights[fx->scene_light_count].weak  = weak;
		++fx->scene_light_count;
	}
	/* The centre camera picks the grids' sizes, as it picks the levels of detail for all views. An explosion gets
	 * a grid when some view can see it. */
	const int views = s->view_count > 0 ? s->view_count : 1;
	float     view_proj[AERON_MAX_VIEWS][16];
	for (int v = 0; v < views && v < AERON_MAX_VIEWS; ++v)
		AeronSceneInternal_ViewProjection(s, v, view_proj[v]);
	/* The explosions some view sees, the largest on screen first: they get the large light grids, and the streaming
	 * pool's budget. */
	int   grid_res[MAX_EFFECTS], lod_march[MAX_EFFECTS], lod_light[MAX_EFFECTS], floor_level[MAX_EFFECTS], order[MAX_EFFECTS], seen = 0;
	float fraction[MAX_EFFECTS];
	/* each explosion's setup for the frame it shows, made once: then its light grid's size, then its grid's place */
	VfxSetup setups[MAX_EFFECTS];
	for (int i = 0; i < fx->count; ++i) {
		const AeronSceneVolumeEffectDesc* d = &fx->list[i];
		const AeronVolumeEffectAsset*     a = d->asset;
		const int                         f = (int)floorf(d->time);
		VfxSetup                          su;
		grid_res[i] = 0, floor_level[i] = 0;
		if (f < 0 || f >= a->frames || a->frame[f].empty || !effect_setup(s, fx, d, f, (const float(*)[16])view_proj, views, 0, &su))
			continue;
		setups[i]   = su;
		fraction[i] = su.fraction;
		int k = seen++;
		for (; k > 0 && fraction[order[k - 1]] < su.fraction; --k)
			order[k] = order[k - 1];
		order[k] = i;
	}
	/* the large grids go to the MAX_LARGE_GRIDS largest explosions over LARGE_GRID_FRACTION; those that had one last
	 * frame count as larger (GRID_HYSTERESIS) */
	float grid_rank_size[MAX_EFFECTS];
	for (int k = 0; k < seen; ++k) {
		const VfxLast* before   = last_of(fx, fx->list[order[k]].id);
		grid_rank_size[order[k]] = fraction[order[k]] * (before && before->large ? GRID_HYSTERESIS : 1.0f);
	}
	for (int k = 0; k < seen; ++k) {
		const int                         i = order[k];
		const AeronSceneVolumeEffectDesc* d = &fx->list[i];
		int                               larger = 0;
		for (int m = 0; m < seen; ++m)
			larger += grid_rank_size[order[m]] > grid_rank_size[i] || (grid_rank_size[order[m]] == grid_rank_size[i] && m < k);
		grid_res[i] = larger < MAX_LARGE_GRIDS && grid_rank_size[i] > LARGE_GRID_FRACTION ? LIGHT_ATLAS_SIZE : SMALL_GRID;
		setup_grid(fx, d, &setups[i], grid_res[i]);
		lod_march[i] = setups[i].march_level, lod_light[i] = setups[i].light_level;
	}
	/* The streaming pool's budget: in that order, each explosion gets the finest levels whose rows still fit in what
	 * the larger ones left, for the frame it shows and the next one. Explosions showing the same frame share its
	 * levels. When the explosions ask for more than the pool holds, the smallest are read a level coarser, the same
	 * ones from frame to frame, instead of whichever got into the pool first, which made explosions flicker between
	 * their levels. */
	int cap[2];
	VfxStream_Capacity(cap);
	typedef struct { const AeronVolumeEffectAsset* a; int f, L; } Key;
	Key keys[MAX_EFFECTS * 8];
	int key_count = 0, used[3] = { 0, 0, 0 };
	for (int k = 0; k < seen && cap[0] > 0; ++k) {
		const int                     i = order[k];
		const AeronVolumeEffectAsset* a = fx->list[i].asset;
		const int                     f = (int)floorf(fx->list[i].time);
		if (!grid_res[i])
			continue;
		/* the level it had the frame before, if it was drawn */
		const VfxLast* last   = last_of(fx, fx->list[i].id);
		const int      before = last ? last->budget_level : -1;
		int lv = 0;
		for (; lv < STREAMED_LEVELS; ++lv) {
			const float share = lv < before ? POOL_BUDGET - POOL_HYSTERESIS : POOL_BUDGET;
			const int m = lod_march[i] > lv ? lod_march[i] : lv, l = lod_light[i] > lv ? lod_light[i] : lv;
			const int want[4] = { m, m == 0 ? 1 : -1, l, l == 0 ? 1 : -1 };
			int       add[3]  = { 0, 0, 0 }, n = key_count;
			for (int ff = f; ff <= f + 1 && ff < a->frames; ++ff)
				for (int w = 0; w < 4; ++w) {
					const int L = want[w];
					if (L < 0 || L >= STREAMED_LEVELS || a->frame[ff].empty)
						continue;
					int dup = 0;
					for (int q = 0; q < n && !dup; ++q)
						dup = keys[q].a == a && keys[q].f == ff && keys[q].L == L;
					if (dup)
						continue;
					const PackChunk* c = a->level_chunk[(size_t)ff * a->levels + L];
					add[L] += c->rows, add[2] += c->flame_rows;
					keys[n++] = (Key) { a, ff, L };
				}
			/* level 0's density and the flames share the BC4 atlas */
			const int fits = used[0] + used[2] + add[0] + add[2] <= (int)(share * (float)cap[0]) &&
							 used[1] + add[1] <= (int)(share * (float)cap[1]);
			if (fits) {
				key_count = n;
				for (int t = 0; t < 3; ++t)
					used[t] += add[t];
				break;
			}
		}
		floor_level[i] = lv;
	}
	/* this frame's choices, for next frame's hysteresis. AeronSceneVolumeFx_Prepare also takes the march levels from
	 * here, so it uses the levels that are streamed. */
	fx->last_count = 0;
	for (int k = 0; k < seen; ++k) {
		const int i = order[k];
		if (fx->list[i].id && grid_res[i])
			fx->last[fx->last_count++] = (VfxLast) { .id           = fx->list[i].id,
													 .budget_level = cap[0] > 0 ? floor_level[i] : -1,
													 .large        = grid_res[i] == LIGHT_ATLAS_SIZE,
													 .march_level  = lod_march[i],
													 .light_level  = lod_light[i] };
	}
	/* The frames the explosions show and the ones after: their streamed levels are asked for, then copied when
	 * they're due (volume_stream.c). */
	for (int k = 0; k < seen; ++k) {
		const int                         i = order[k];
		const AeronSceneVolumeEffectDesc* d = &fx->list[i];
		const AeronVolumeEffectAsset*     a = d->asset;
		const int                         f = (int)floorf(d->time);
		if (!grid_res[i])
			continue;
		const int m = lod_march[i] > floor_level[i] ? lod_march[i] : floor_level[i], l = lod_light[i] > floor_level[i] ? lod_light[i] : floor_level[i];
		want_levels(a, f, m, l, 0.0f);
		if (f + 1 < a->frames && !a->frame[f + 1].empty)
			want_levels(a, f + 1, m, l, ((float)(f + 1) - d->time) * a->frame_seconds);
	}
	if (!VfxStream_Update(cmd))
		return 0;
	/* the light grids' places: large grids in slabs of their own, small ones four to a slab */
	int light_z = 0, small_z = 0, small_q = 4, shadow_z = 0, grid_count = 0;
	for (int i = 0; i < fx->count; ++i) {
		const AeronSceneVolumeEffectDesc* d = &fx->list[i];
		const AeronVolumeEffectAsset*     a = d->asset;
		const int                         f = (int)floorf(d->time);
		/* its setup from the first loop: the levels it reads now are this frame's choices, which it made */
		if (!grid_res[i])
			continue;
		VfxSetup su    = setups[i];
		su.march_level = su.march_level > floor_level[i] ? su.march_level : floor_level[i];
		su.light_level = su.light_level > floor_level[i] ? su.light_level : floor_level[i];
		/* When the frame isn't on the GPU at the levels it's read at yet, the explosion keeps the frame before if that
		 * one still is (it's late), else it shows this one at a coarser level meanwhile. */
		int shown = f;
		if ((usable_level(a, f, su.march_level) != su.march_level || usable_level(a, f, su.light_level) != su.light_level) && f > 0 &&
			!a->frame[f - 1].empty && usable_level(a, f - 1, su.march_level) == su.march_level &&
			usable_level(a, f - 1, su.light_level) == su.light_level) {
			const int march = su.march_level, light = su.light_level;
			if (!effect_setup(s, fx, d, f - 1, (const float(*)[16])view_proj, views, grid_res[i], &su))
				continue;
			su.march_level = march, su.light_level = light;
			shown = f - 1;
			VfxStream_CountLate();
			want_levels(a, shown, march, light, 0.0f);
		}
		const VfxFrame* fr = &a->frame[shown];
		/* its light grid's place */
		int at[3] = { 0, 0, light_z }, depth = light_z + su.res;
		if (su.res != LIGHT_ATLAS_SIZE) {
			const int z = small_q < 4 ? small_z : light_z;
			const int q = small_q < 4 ? small_q : 0;
			at[0] = (q & 1) * SMALL_GRID, at[1] = (q >> 1) * SMALL_GRID, at[2] = z;
			depth = small_q < 4 ? light_z : light_z + SMALL_GRID;
		}
		if (!fx_light_atlas(fx, depth)) {
			/* MAX_EFFECTS grids always fit; this is when the GPU can't make the atlas */
			if (!fx->light_full_logged)
				Aeron_LogWarn(VFX_LOG, "the light grids' atlas can't grow to %d; explosions past it are skipped", depth);
			fx->light_full_logged = 1;
			continue;
		}
		if (su.res != LIGHT_ATLAS_SIZE) {
			if (small_q >= 4)
				small_z = light_z, small_q = 0;
			++small_q;
		}
		light_z = depth;
		const int   res    = su.res;
		const float size_m = (float)a->grid * a->voxel;
		VfxGrid*    gr     = &fx->grids[i];
		memcpy(gr->to_light, su.to_light, sizeof gr->to_light);
		const float* ax_ = su.gaxes[0];
		const float* ay  = su.gaxes[1];
		const float* az  = su.gaxes[2];
		const float* half = su.half, *box_centre = su.box_centre;
		const float  cell_m = su.cell_m;
		const int    LL     = usable_level(a, shown, su.light_level);
		VfxPlace     pl;
		if (!frame_place(a, shown, LL, &pl))
			continue;
		int tu, tw;
		glow_tile_of(a, shown, &tu, &tw);
		VolumeLightJob* job = &gr->job;
		memset(job, 0, sizeof *job);
		for (int t = 0; t < 3; ++t) {
			job->density_min[t] = fr->box_min[t], job->density_max[t] = fr->box_max[t];
			job->centre[t]      = box_centre[t];
			job->half_size[t]   = half[t];
			job->axis_x[t] = ax_[t], job->axis_y[t] = ay[t], job->axis_z[t] = az[t];
			job->atlas_scale[t] = 1.0f / (float)pl.density_size[t];
		}
		job->params[0]       = fr->k * fr->density_max * 2.0f * half[2] * size_m / (float)(res - 1);
		job->params[3]       = fr->glow_scale;
		job->level[0]        = (float)a->level_n[LL];
		job->level[1]        = (float)a->level_nb[LL];
		job->level[2]        = (float)pl.u;
		job->level[3]        = LL == 0 ? 1.0f : 0.0f;
		job->atlas_offset[0] = (float)at[0];
		job->atlas_offset[1] = (float)at[1];
		job->atlas_offset[2] = (float)at[2];
		job->atlas_offset[3] = (float)res;
		job->region[0]       = (float)pl.w;
		job->region[1]       = (float)tu;
		job->region[2]       = (float)tw;
		if (LL == 0) {
			job->temp_level[0] = (float)a->level_n[1];
			job->temp_level[1] = (float)a->level_nb[1];
			job->temp_level[2] = (float)pl.temp_u;
			job->temp_level[3] = 1.0f;
		}
		for (int t = 0; t < 3; ++t)
			job->temp_atlas[t] = 1.0f / (float)pl.coarse_size[t];
		job->tables[0] = 1.0f / (float)a->tables_h;
		job->tables[1] = (float)(TABLE_ROWS * shown);
		job->tables[2] = a->density_top > 0.0f ? fr->density_max / a->density_top : 1.0f;
		/* The point lights and the ambient light, in the asset's units: a light giving the fitted illuminance
		 * lights the smoke as the fitted sun does without shadows, fr->fitted_light per unit of albedo. The
		 * environment's mean radiance L gives as much light as an illuminance of 4 pi L from one direction. */
		const AeronSceneVolumeEffectLighting* lt     = &fx->lighting;
		const float                           radius = d->scale * sqrtf(dot3(su.box_half_local, su.box_half_local));
		const int                             nl     = effect_lights(fx, d, a, su.rot, su.centre, radius);
		const int ambient = s->pbr_environment_set && s->pbr_environment.diffuse && s->pbr_environment.sampler;
		job->point_lights[0] = (float)fx->light_count;
		job->point_lights[1] = (float)nl;
		job->point_lights[2] = size_m;
		job->point_lights[3] = (float)lt->shadow_steps;
		/* the shadowed lights' block in the shadow atlas: half the cells per axis, cres deep per four lights */
		int       shadowed = lt->shadow_steps > 0 ? (nl < lt->shadowed_lights ? nl : lt->shadowed_lights) : 0;
		const int cres     = res / 2 > 2 ? res / 2 : 2;
		const int blocks   = (shadowed + 3) / 4;
		if (shadowed > 0 && !fx_shadow_atlas(fx, shadow_z + blocks * cres)) {
			if (!fx->shadow_full_logged)
				Aeron_LogWarn(VFX_LOG, "the shadow grids' atlas is full; some lights light the smoke without shadows");
			fx->shadow_full_logged = 1;
			shadowed               = 0;
		}
		job->shadows[0] = (float)shadowed;
		job->shadows[1] = (float)cres;
		job->shadows[2] = (float)shadow_z;
		if (shadowed > 0)
			shadow_z += ((shadowed + 3) / 4) * cres;
		fx->light_count += nl;
		for (int c = 0; c < 3; ++c) {
			const float unit       = fr->fitted_light[c] * d->smoke_lighting / lt->fitted_illuminance;
			job->point_scale[c]    = unit * lt->point_lights;
			job->ambient_scale[c]  = ambient ? unit * 4.0f * 3.14159265f * lt->ambient * s->pbr_environment.diffuse_strength : 0.0f;
		}
		job->point_scale[3]   = fr->k * fr->density_max;
		job->ambient_scale[3] = 0.25f * cell_m * cell_m;

		/* the light grid's place in the atlas (the faces of the box on the outer cells' centres); along z in
		 * texels for now, as the atlas may still grow (divided by its depth below) */
		const float scale_atlas[3] = { 1.0f / LIGHT_ATLAS_SIZE, 1.0f / LIGHT_ATLAS_SIZE, 1.0f };
		const float offset[3]      = { (float)at[0], (float)at[1], (float)at[2] };
		float*      rows[3]        = { gr->light_x, gr->light_y, gr->light_z };
		for (int g = 0; g < 3; ++g) {
			float dot_centre = 0.0f;
			for (int t = 0; t < 3; ++t) {
				rows[g][t] = su.gaxes[g][t] / (2.0f * half[g]) * (float)(res - 1) * scale_atlas[g];
				dot_centre += box_centre[t] * rows[g][t];
			}
			gr->light_origin[g] = scale_atlas[g] * (offset[g] + 0.5f * (float)res) - dot_centre;
		}
		gr->ok          = 1;
		gr->min_level   = floor_level[i];
		gr->asset       = a;
		gr->frame       = shown;
		gr->streamed    = LL < STREAMED_LEVELS;
		gr->place       = pl;
		++grid_count;
	}
	if (grid_count == 0)
		return 1;
	/* the grids' z along the atlas's depth, now that it's final */
	for (int i = 0; i < fx->count; ++i) {
		VfxGrid* gr = &fx->grids[i];
		if (!gr->ok)
			continue;
		for (int t = 0; t < 3; ++t)
			gr->light_z[t] /= (float)fx->light_depth;
		gr->light_origin[2] /= (float)fx->light_depth;
	}
	/* The passes' jobs, grouped by asset, grid size and where their level is (the asset's textures or the pool),
	 * one dispatch per group: each dispatch is sized to its grids, as threads past a grid's size still cost their
	 * launch (32 explosions with 32^3 grids in dispatches sized for 64^3 spent 0.9 ms in the density and light
	 * passes). */
	VolumeLightJob                jobs[MAX_EFFECTS];
	const AeronVolumeEffectAsset* group[MAX_EFFECTS];
	const VfxPlace*               group_place[MAX_EFFECTS];
	int                           group_res[MAX_EFFECTS], group_streamed[MAX_EFFECTS], group_first[MAX_EFFECTS + 1], groups = 0,
		job_count = 0;
	for (int i = 0; i < fx->count; ++i) {
		const VfxGrid* gi = &fx->grids[i];
		if (!gi->ok)
			continue;
		const int res  = (int)gi->job.atlas_offset[3];
		int       seen = 0;
		for (int g = 0; g < groups; ++g)
			seen |= group[g] == gi->asset && group_res[g] == res && group_streamed[g] == gi->streamed;
		if (seen)
			continue;
		group[groups]          = gi->asset;
		group_res[groups]      = res;
		group_streamed[groups] = gi->streamed;
		group_place[groups]    = &gi->place;
		group_first[groups]    = job_count;
		for (int k = i; k < fx->count; ++k) {
			const VfxGrid* gk = &fx->grids[k];
			if (gk->ok && gk->asset == group[groups] && (int)gk->job.atlas_offset[3] == res && gk->streamed == gi->streamed)
				jobs[job_count++] = gk->job;
		}
		++groups;
	}
	group_first[groups] = job_count;
	if (!Aeron_UploadBufferDataCmd(cmd, fx->jobs, 0, jobs, (uint32_t)(sizeof(VolumeLightJob) * (size_t)job_count)))
		return 0;
	if (fx->light_count > 0 &&
		!Aeron_UploadBufferDataCmd(cmd, fx->point_lights, 0, fx->lights, (uint32_t)(sizeof fx->lights[0] * (size_t)fx->light_count)))
		return 0;
	/* the scene's diffuse environment, for the ambient light (a white cube, unused, without one) */
	const int     environment = s->pbr_environment_set && s->pbr_environment.diffuse && s->pbr_environment.sampler;
	AeronTexture* env_cube    = environment ? s->pbr_environment.diffuse : AeronSceneInternal_WhiteCubeTexture();
	AeronSampler* env_sampler = environment ? s->pbr_environment.sampler : fx->linear;
	/* the density at the grids' cells, for the grids whose density and optical depth aren't in the atlases yet, then
	 * the grids */
	VolumeLightJob dense_jobs[MAX_EFFECTS];
	int            dense_first[MAX_EFFECTS + 1], dense_count = 0;
	const int      kept_valid = fx->density_done_generation == fx->atlas_generation;
	for (int g = 0; g < groups; ++g) {
		dense_first[g] = dense_count;
		for (int k = group_first[g]; k < group_first[g + 1]; ++k) {
			/* the jobs usually come in last frame's order, so the job in the same place is checked first */
			int done = kept_valid && k < fx->density_done_count && fx->density_done_asset[k] == group[g] &&
					   fx->density_done_streamed[k] == group_streamed[g] && density_key_equal(&fx->density_done[k], &jobs[k]);
			for (int m = 0; kept_valid && m < fx->density_done_count && !done; ++m)
				done = fx->density_done_asset[m] == group[g] && fx->density_done_streamed[m] == group_streamed[g] &&
					   density_key_equal(&fx->density_done[m], &jobs[k]);
			if (!done)
				dense_jobs[dense_count++] = jobs[k];
		}
	}
	dense_first[groups] = dense_count;
	for (int g = 0; g < groups; ++g)
		for (int k = group_first[g]; k < group_first[g + 1]; ++k) {
			fx->density_done[k]          = jobs[k];
			fx->density_done_asset[k]    = group[g];
			fx->density_done_streamed[k] = group_streamed[g];
		}
	fx->density_done_count      = job_count;
	fx->density_done_generation = fx->atlas_generation;
	if (dense_count > 0 &&
		!Aeron_UploadBufferDataCmd(cmd, fx->density_jobs, 0, dense_jobs, (uint32_t)(sizeof(VolumeLightJob) * (size_t)dense_count)))
		return 0;
	AeronComputeTextureBinding density_write[2] = { { fx->density_atlas, 0, 0, 0 }, { fx->tau_atlas, 0, 0, 0 } };
	AeronComputePass*          dp               = dense_count == 0 ? NULL : Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd, .write_textures = density_write, .write_texture_count = 2, .debug_label = "Explosion light grids' density" });
	if (dense_count > 0 && !dp)
		return 0;
	if (dp)
		Aeron_BindComputePipeline(dp, fx->density_pipe);
	for (int g = 0; dp && g < groups; ++g) {
		const VfxPlace* pl    = group_place[g];
		const int       count = dense_first[g + 1] - dense_first[g];
		if (count == 0)
			continue;
		VolumeDensityUniforms du = { .index_scale = { 1.0f / pl->index_size[0], 1.0f / pl->index_size[1], 1.0f / pl->index_size[2], 0.0f },
									 .jobs        = { (float)dense_first[g], (float)count, 0.0f, 0.0f } };
		Aeron_BindComputeTextureSampler(dp, 0, pl->coarse, fx->linear);
		Aeron_BindComputeTextureSampler(dp, 1, pl->density, fx->linear);
		Aeron_BindComputeTextureSampler(dp, 2, pl->index, fx->point);
		Aeron_BindComputeStorageBuffer(dp, 0, fx->density_jobs);
		Aeron_BindComputeUniformData(dp, 0, &du, sizeof du);
		Aeron_DispatchCompute(dp, (uint32_t)group_res[g], (uint32_t)group_res[g], (uint32_t)count);
	}
	if (dp)
		Aeron_EndComputePass(dp);
	/* the shadowed lights, on grids half as fine; skipped when no explosion has any */
	if (!fx_shadow_atlas(fx, 1))
		return 0;
	if (shadow_z > 0) {
		AeronComputeTextureBinding shadow_write = { fx->shadow_atlas, 0, 0, 0 };
		AeronComputePass*          sp           = Aeron_BeginComputePass(&(AeronComputePassDesc) {
			.command_buffer = cmd, .write_textures = &shadow_write, .write_texture_count = 1, .debug_label = "Explosion shadow grids" });
		if (!sp)
			return 0;
		Aeron_BindComputePipeline(sp, fx->shadow_pipe);
		Aeron_BindComputeTextureSampler(sp, 0, fx->density_atlas, fx->point);
		Aeron_BindComputeStorageBuffer(sp, 0, fx->jobs);
		Aeron_BindComputeStorageBuffer(sp, 1, fx->point_lights);
		for (int g = 0; g < groups; ++g) {
			const int            count = group_first[g + 1] - group_first[g];
			const int            cres  = group_res[g] / 2 > 2 ? group_res[g] / 2 : 2;
			VolumeShadowUniforms su    = { .jobs          = { (float)group_first[g], (float)count, (float)cres, 0.0f },
										   .density_scale = { 1.0f / LIGHT_ATLAS_SIZE, 1.0f / LIGHT_ATLAS_SIZE, 1.0f / (float)fx->light_depth, 0.0f } };
			Aeron_BindComputeUniformData(sp, 0, &su, sizeof su);
			Aeron_DispatchCompute(sp, (uint32_t)(cres + 7) / 8, (uint32_t)(cres + 7) / 8, (uint32_t)(count * cres));
		}
		Aeron_EndComputePass(sp);
	}
	AeronComputeTextureBinding write = { fx->light_atlas, 0, 0, 0 };
	AeronComputePass*          cp    = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd, .write_textures = &write, .write_texture_count = 1, .debug_label = "Explosion light grids" });
	if (!cp)
		return 0;
	Aeron_BindComputePipeline(cp, fx->light_pipe);
	for (int g = 0; g < groups; ++g) {
		const AeronVolumeEffectAsset* a     = group[g];
		const VfxPlace*               pl    = group_place[g];
		const int                     count = group_first[g + 1] - group_first[g];
		VolumeLightUniforms lu = { .index_scale = { 1.0f / pl->index_size[0], 1.0f / pl->index_size[1], 1.0f / pl->index_size[2], 0.0f },
								   .glow        = { (float)a->glow_size, 1.0f / a->glow_size3[0], 1.0f / a->glow_size3[2], (float)GLOW_TALL },
								   .jobs        = { (float)group_first[g], (float)count, (float)group_res[g], 0.0f },
								   .shadow_scale = { 1.0f / SHADOW_ATLAS_SIZE, 1.0f / SHADOW_ATLAS_SIZE, 1.0f / (float)fx->shadow_depth, 0.0f },
								   .density_scale = { 1.0f / LIGHT_ATLAS_SIZE, 1.0f / LIGHT_ATLAS_SIZE, 1.0f / (float)fx->light_depth, 0.0f } };
		Aeron_BindComputeTextureSampler(cp, 0, pl->coarse, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 1, pl->index, fx->point);
		Aeron_BindComputeTextureSampler(cp, 2, a->glow, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 3, a->tables, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 4, env_cube, env_sampler);
		Aeron_BindComputeTextureSampler(cp, 5, fx->density_atlas, fx->point);
		Aeron_BindComputeTextureSampler(cp, 6, fx->shadow_atlas, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 7, fx->tau_atlas, fx->point);
		Aeron_BindComputeStorageBuffer(cp, 0, fx->jobs);
		Aeron_BindComputeStorageBuffer(cp, 1, fx->point_lights);
		Aeron_BindComputeUniformData(cp, 0, &lu, sizeof lu);
		Aeron_DispatchCompute(cp, (uint32_t)(group_res[g] + 7) / 8, (uint32_t)(group_res[g] + 7) / 8, (uint32_t)(count * group_res[g]));
	}
	Aeron_EndComputePass(cp);
	fx->frame_ready = 1;
	return 1;
}

int AeronSceneVolumeFx_Prepare(AeronScene3D* s, AeronCommandBuffer* cmd) {
	(void)cmd;
	AeronSceneVolumeFx* fx = s->volume_fx;
	if (fx)
		fx->draw_count = 0, fx->marched = 0;
	if (!fx || !fx->frame_ready || !AeronSceneVolumeFx_Wanted(s))
		return 1;
	if (!fx_target(fx, &s->camera.viewport))
		return 1;
	const AeronSceneCamera* cam = &s->camera;
	float                   eye_to_world[9]; /* rows: the world->eye rotation */
	quat_to_mat3(cam->ori, eye_to_world);
	/* the projection's offsets, the temporal jitter included, as the scene's depth was drawn */
	float off_x = cam->proj_x_offset, off_y = cam->proj_y_offset;
	if (cam->viewport.width > 0 && cam->viewport.height > 0) {
		off_x += 2.0f * s->temporal_jitter[0] / (float)cam->viewport.width;
		off_y -= 2.0f * s->temporal_jitter[1] / (float)cam->viewport.height;
	}
	const float tan_h = tanf(cam->h_half_rad), tan_v = tanf(cam->v_half_rad);
	/* a pixel's ray in eye space: forward + ndc.x * right + ndc.y * up (eye y points down) */
	const float  eye_fwd[3] = { -off_x * tan_h, off_y * tan_v, 1.0f }, eye_right[3] = { tan_h, 0.0f, 0.0f }, eye_up[3] = { 0.0f, -tan_v, 0.0f };
	float        w_fwd[3], w_right[3], w_up[3];
	mat3_tmul(eye_to_world, eye_fwd, w_fwd);
	mat3_tmul(eye_to_world, eye_right, w_right);
	mat3_tmul(eye_to_world, eye_up, w_up);
	const float* view_proj = s->jittered_view_proj;
	/* a march pixel's width per unit of view depth, and the set resolution's, which the levels follow: wider march
	 * pixels (the automatic quality) keep the explosions' detail and only lose sharpness */
	const float march_px = 2.0f * tan_h * (float)fx->block / (float)cam->viewport.width;
	const float level_px = 2.0f * tan_h * (float)fx->base_block / (float)cam->viewport.width;

	for (int i = 0; i < fx->count; ++i) {
		const AeronSceneVolumeEffectDesc* d  = &fx->list[i];
		const AeronVolumeEffectAsset*     a  = d->asset;
		const VfxGrid*                    gr = &fx->grids[i];
		if (!gr->ok || fx->draw_count >= MAX_EFFECTS)
			continue;
		const int       f  = gr->frame; /* the frame PrepareFrame chose */
		const VfxFrame* fr = &a->frame[f];
		float           rot[9];
		float           q[4] = { d->rotation[0], d->rotation[1], d->rotation[2], d->rotation[3] };
		const float     qn   = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
		if (!(qn > 0.0f))
			q[0] = 1.0f, q[1] = q[2] = q[3] = 0.0f;
		else
			q[0] /= qn, q[1] /= qn, q[2] /= qn, q[3] /= qn;
		quat_to_mat3(q, rot); /* volume -> scene */
		const float n = (float)a->grid, size_m = n * a->voxel;
		/* the box: texture coordinates to volume metres (texture axis t is volume axis 2 - t) */
		float box_c_local[3], box_half_local[3];
		for (int t = 0; t < 3; ++t) {
			box_c_local[2 - t]    = a->origin[2 - t] + (0.5f * (fr->box_min[t] + fr->box_max[t]) * n - 0.5f) * a->voxel;
			box_half_local[2 - t] = 0.5f * (fr->box_max[t] - fr->box_min[t]) * size_m;
		}
		float centre[3], axes[3][3];
		mat3_mul(rot, box_c_local, centre);
		for (int a3 = 0; a3 < 3; ++a3)
			centre[a3] = centre[a3] * d->scale + d->position[a3];
		for (int ax = 0; ax < 3; ++ax) {
			const float e[3] = { ax == 0 ? box_half_local[0] : 0.0f, ax == 1 ? box_half_local[1] : 0.0f, ax == 2 ? box_half_local[2] : 0.0f };
			mat3_mul(rot, e, axes[ax]);
			for (int a3 = 0; a3 < 3; ++a3)
				axes[ax][a3] *= d->scale;
		}
		VfxDraw* dr = &fx->draws[fx->draw_count];
		if (!box_rect(s, fx, view_proj, centre, (const float(*)[3])axes, &dr->rect))
			continue;
		const float dv[3] = { centre[0] - cam->pos[0], centre[1] - cam->pos[1], centre[2] - cam->pos[2] };
		const float dist  = fmaxf(sqrtf(dot3(dv, dv)), 1e-3f);
		const float dp[3] = { d->position[0] - cam->pos[0], d->position[1] - cam->pos[1], d->position[2] - cam->pos[2] };
		dr->asset         = a;
		dr->distance      = sqrtf(dot3(dp, dp));
		dr->id            = d->id;
		dr->radius        = d->scale * sqrtf(dot3(box_half_local, box_half_local));
		dr->opaque        = fr->opaque;
		/* the level: one step per march pixel's width at the explosion's centre, at least one voxel; or the finest
		 * coarser one on the GPU, while a streamed level isn't there yet */
		const float    pixel_m = dist * level_px / d->scale; /* in simulation metres */
		const float    lod     = fminf(fmaxf(0.0f, log2f(pixel_m / a->voxel)), (float)(a->levels - 1));
		const VfxLast* last    = last_of(fx, d->id);
		const int      want    = stable_level(lod, last ? last->march_level : -1);
		const int      L       = usable_level(a, f, want > gr->min_level ? want : gr->min_level);
		if (!frame_place(a, f, L, &dr->place))
			continue;
		/* how wide its level's voxels are on the march's pixels at the far side of its box, for the coarse march */
		dr->voxel_px = a->voxel * exp2f((float)L) / ((dist + dr->radius) * march_px / d->scale);
		const VfxPlace* pl = &dr->place;
		/* the camera in the volume's axes; the sun's direction and the light grid's place come from the frame */
		const float* to_light = gr->to_light;
		float        cam_local[3], r_fwd[3], r_right[3], r_up[3];
		const float  rel[3] = { (cam->pos[0] - d->position[0]) / d->scale, (cam->pos[1] - d->position[1]) / d->scale,
								(cam->pos[2] - d->position[2]) / d->scale };
		mat3_tmul(rot, rel, cam_local);
		mat3_tmul(rot, w_fwd, r_fwd);
		mat3_tmul(rot, w_right, r_right);
		mat3_tmul(rot, w_up, r_up);
		VolumeMarchUniforms* u = &dr->u;
		memset(u, 0, sizeof *u);
		for (int t = 0; t < 3; ++t) {
			u->camera_tex[t]  = ((cam_local[2 - t] - a->origin[2 - t]) / a->voxel + 0.5f) / n;
			u->ray_forward[t] = r_fwd[t], u->ray_right[t] = r_right[t], u->ray_up[t] = r_up[t];
			u->density_min[t] = fr->box_min[t], u->density_max[t] = fr->box_max[t];
			u->to_light[t]    = to_light[t];
			u->light_scale[t] = fx->sun_color[t] * d->smoke_lighting;
		}
		/* march pixel m covers the viewport's pixels from m * block: its centre's NDC */
		u->viewport[0]   = 2.0f * (float)fx->block / (float)cam->viewport.width;
		u->viewport[1]   = 2.0f * (float)fx->block / (float)cam->viewport.height;
		u->viewport[2]   = (float)fx->block;
		u->viewport[3]   = cam->near_z / d->scale;
		u->depth_rect[0] = (float)cam->viewport.x;
		u->depth_rect[1] = (float)cam->viewport.y;
		u->depth_rect[2] = (float)s->render_w;
		u->depth_rect[3] = (float)s->render_h;
		const float level_scale = exp2f((float)L);
		u->march[0]      = a->voxel * level_scale;
		u->march[1]      = fr->k * fr->density_max;
		u->march[2]      = 1.0f / size_m;
		u->march[3]      = LUT_TAU_MAX;
		u->level[0]      = (float)a->level_n[L];
		u->level[1]      = (float)a->level_nb[L];
		u->level[2]      = (float)pl->u;
		u->level[3]      = BRICK * a->voxel * (float)(a->grid / a->level_n[L]);
		for (int t = 0; t < 3; ++t) {
			u->atlas[t]       = 1.0f / (float)pl->density_size[t];
			u->flame_atlas[t] = 1.0f / (float)pl->flames_size[t];
			u->temp_atlas[t]  = 1.0f / (float)pl->coarse_size[t];
			u->index_scale[t] = 1.0f / (float)pl->index_size[t];
		}
		u->index_scale[3] = (float)pl->w;
		u->thin[0]        = 0.4f;
		u->thin[3]        = a->density_top > 0.0f ? fr->density_max / a->density_top : 1.0f;
		u->tables[0]      = 1.0f / (float)a->tables_h;
		u->tables[1]      = (float)(TABLE_ROWS * f);
		u->tables[2]      = 1.0f / (float)a->lut_h;
		u->tables[3]      = (float)(LUT_COS * f);
		if (L == 0) {
			u->temp_level[0] = (float)a->level_n[1];
			u->temp_level[1] = (float)a->level_nb[1];
			u->temp_level[2] = (float)pl->temp_u;
			u->temp_level[3] = 1.0f;
		}
		u->layer[0] = d->scale;
		/* the fog, at each ray's point nearest the explosion's centre */
		for (int t = 0; t < 3; ++t) {
			u->world_camera[t]  = cam->pos[t];
			u->world_forward[t] = w_fwd[t], u->world_right[t] = w_right[t], u->world_up[t] = w_up[t];
			u->world_centre[t]  = centre[t];
		}
		AeronSceneInternal_FogGPU(s, &u->fog);
		for (int t = 0; t < 3; ++t) {
			u->light_origin[t] = gr->light_origin[t];
			u->light_x[t]      = gr->light_x[t];
			u->light_y[t]      = gr->light_y[t];
			u->light_z[t]      = gr->light_z[t];
		}
		++fx->draw_count;
	}
	if (fx->draw_count == 0)
		return 1;
	if (!fx_composite_pipeline(s, fx))
		return 1;
	order_draws(fx);
	return 1;
}

/* A 1 x 1 layer that nothing reads, for the views without explosions: the
 * shaders that can read the layer always have one bound. */
static AeronTexture* s_layer_placeholder;

static void layer_placeholder_release(void) {
	if (s_layer_placeholder)
		Aeron_DestroyTexture(s_layer_placeholder);
	s_layer_placeholder = NULL;
}

AeronTexture* AeronSceneVolumeFx_MarchedLayer(const AeronScene3D* s) {
	const AeronSceneVolumeFx* fx = s->volume_fx;
	return fx && fx->marched && fx->layer_rt ? Aeron_RenderTargetGetTexture(fx->layer_rt) : NULL;
}

AeronTexture* AeronSceneVolumeFx_Layer(const AeronScene3D* s) {
	const AeronSceneVolumeFx* fx = s->volume_fx;
	/* the latest layer: the particles' merged with the six-way sprites' or the volumes', or the six-way
	 * sprites' merged with the volumes' */
	if (AeronSceneParticlesFx_MergedLayer(s))
		return AeronSceneParticlesFx_Layer(s);
	if (AeronSceneSpritesFx_MergedLayer(s))
		return AeronSceneSpritesFx_Layer(s);
	if (fx && fx->marched && fx->layer_rt)
		return Aeron_RenderTargetGetTexture(fx->layer_rt);
	AeronTexture* sixway = AeronSceneSpritesFx_Layer(s);
	if (sixway)
		return sixway;
	AeronTexture* particles = AeronSceneParticlesFx_Layer(s);
	if (particles)
		return particles;
	if (!s_layer_placeholder) {
		Aeron_AddRenderShutdownHook(layer_placeholder_release);
		s_layer_placeholder = Aeron_CreateTexture(&(AeronTextureDesc) {
			.width      = 1,
			.height     = 1,
			.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			/* read as a storage texture only, as the layer is; SDL refuses a texture both sampled and read as a
			 * graphics storage texture */
			.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
			.debug_name = "explosion layer placeholder",
		});
	}
	return s_layer_placeholder;
}

void AeronSceneVolumeFx_LayerGPU(const AeronScene3D* s, float layer[4], float camera[4]) {
	const AeronSceneVolumeFx* fx = s->volume_fx;
	memset(layer, 0, 4 * sizeof layer[0]);
	memset(camera, 0, 4 * sizeof camera[0]);
	for (int t = 0; t < 3; ++t)
		camera[t] = s->camera.pos[t];
	if (!fx || !fx->marched || !fx->layer_rt || AeronSceneSpritesFx_MergedLayer(s) ||
		AeronSceneParticlesFx_MergedLayer(s)) {
		/* the six-way sprites' or the particles' layer, at the render's resolution */
		if (AeronSceneSpritesFx_Layer(s) || AeronSceneParticlesFx_Layer(s)) {
			layer[0] = 1.0f;
			layer[1] = (float)s->camera.viewport.x;
			layer[2] = (float)s->camera.viewport.y;
			layer[3] = 1.0f;
		}
		return;
	}
	layer[0] = (float)fx->block;
	layer[1] = (float)s->camera.viewport.x;
	layer[2] = (float)s->camera.viewport.y;
	layer[3] = 1.0f;
}

void AeronSceneVolumeFx_BindLayer(const AeronScene3D* s, AeronRenderPass* pass, AeronShaderStage stage, uint32_t slot) {
	AeronTexture* layer = AeronSceneVolumeFx_Layer(s);
	if (layer)
		Aeron_BindStorageTexture(pass, stage, slot, layer);
}

int AeronSceneVolumeFx_Drawn(const AeronScene3D* s) {
	return s->volume_fx && s->volume_fx->draw_count > 0 && s->volume_fx->composite_pipe;
}

/* Draw `dr`'s march settings for an image of `coarse` march pixels per pixel (1: the march's), with one nearest scene
 * depth per pixel in a `dw` x `dh` depth image: a pixel's centre in the march's pixels is (x + 0.5) * coarse. The
 * cut, and which textures its level is in (occlusion.z: 1 its asset's, 0 the streaming pool's). */
static VolumeMarchUniforms march_settings(const VfxDraw* dr, int coarse, int dw, int dh) {
	VolumeMarchUniforms u = dr->u;
	u.occlusion[0]        = 0.0f;
	u.occlusion[1]        = OCCLUSION_CUT;
	u.occlusion[2]        = dr->place.index == dr->asset->index ? 1.0f : 0.0f;
	u.viewport[0] *= (float)coarse;
	u.viewport[1] *= (float)coarse;
	u.viewport[2]   = 1.0f;
	u.depth_rect[0] = u.depth_rect[1] = 0.0f;
	u.depth_rect[2] = (float)dw, u.depth_rect[3] = (float)dh;
	return u;
}

/* Rectangle `r` of march pixels in an image of `coarse` march pixels per pixel, `w` x `h`. */
static AeronRectI coarse_rect(AeronRectI r, int coarse, int w, int h) {
	int x0 = r.x / coarse, y0 = r.y / coarse;
	int x1 = (r.x + r.width + coarse - 1) / coarse, y1 = (r.y + r.height + coarse - 1) / coarse;
	x1 = x1 > w ? w : x1, y1 = y1 > h ? h : y1;
	return (AeronRectI) { x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0 };
}

/* The fragment march of a coarse draw again at the march's resolution, on the pixels `edges` marks (alpha 0): where the
 * scene's depth changes within a coarse pixel. */
static void march_edges(AeronScene3D* s, AeronSceneVolumeFx* fx, AeronRenderPass* pass, const VfxDraw* dr, AeronTexture* depth,
						AeronTexture* edges) {
	const AeronVolumeEffectAsset* a  = dr->asset;
	const VfxPlace*               pl = &dr->place;
	Aeron_BindGraphicsPipeline(pass, fx->march_pipe);
	/* the level's textures: the BC5 atlas (its own, or level 1's for the temperature at level 0), the flames, the
	 * indexes, and level 0's density (bound at every level; only read at level 0) */
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, pl->coarse, fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 1, pl->flames, fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 2, pl->index, fx->point);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 3, pl->flame_index, fx->point);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 4, fx->light_atlas, fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 5, a->tables, fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 6, a->lut, fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 7, pl->density, fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 8, depth, fx->point);
	AeronSceneFogVolume_Bind(s, pass, AERON_SHADER_STAGE_FRAGMENT);
	Aeron_BindStorageTexture(pass, AERON_SHADER_STAGE_FRAGMENT, 1, edges);
	VolumeMarchUniforms u = march_settings(dr, 1, fx->march_w, fx->march_h);
	u.occlusion[0]        = 1.0f;
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &u, sizeof u);
	/* the asset's colour treatment */
	AeronColourTreatmentGPU tu;
	AeronColourTreatment_GPU(&a->treatment, fx->brightness, &tu);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 1, &tu, sizeof tu);
	Aeron_SetScissor(pass, &dr->rect);
	AeronSceneFullscreen_Draw(pass, NULL);
}

/* The rectangle around draws `first` to `end` - 1, in the march's pixels, or in a coarse image's (`coarse` above 1,
 * grown by `grow` of its pixels, within `cw` x `ch`). */
static AeronRectI draws_rect(const AeronSceneVolumeFx* fx, int first, int end, int coarse, int grow, int cw, int ch) {
	int lo[2] = { fx->march_w, fx->march_h }, hi[2] = { 0, 0 };
	for (int i = first; i < end; ++i) {
		const AeronRectI* r = &fx->draws[i].rect;
		lo[0] = r->x < lo[0] ? r->x : lo[0];
		lo[1] = r->y < lo[1] ? r->y : lo[1];
		hi[0] = r->x + r->width > hi[0] ? r->x + r->width : hi[0];
		hi[1] = r->y + r->height > hi[1] ? r->y + r->height : hi[1];
	}
	if (coarse > 1) {
		lo[0] = lo[0] / coarse - grow, lo[1] = lo[1] / coarse - grow;
		hi[0] = (hi[0] + coarse - 1) / coarse + grow, hi[1] = (hi[1] + coarse - 1) / coarse + grow;
		lo[0] = lo[0] < 0 ? 0 : lo[0], lo[1] = lo[1] < 0 ? 0 : lo[1];
		hi[0] = hi[0] > cw ? cw : hi[0], hi[1] = hi[1] > ch ? ch : hi[1];
	}
	return (AeronRectI) { lo[0], lo[1], hi[0] > lo[0] ? hi[0] - lo[0] : 0, hi[1] > lo[1] ? hi[1] - lo[1] : 0 };
}

/* The compute march's (scene_volume_march.comp) settings and tiles for the frame, in one upload: every draw's
 * settings, the first `coarse_n` for the coarse image (`coarse` march pixels per pixel, `cw` x `ch`); then per 8 x 8
 * tile the draws whose rectangles touch it, one bit per draw: the coarse image's tiles first, then the march's from
 * *march_base. Only the rows of tiles the dispatches read are filled and uploaded: the coarse image's over
 * `coarse_area`, the march's over `area`. */
static int march_upload(AeronSceneVolumeFx* fx, AeronCommandBuffer* cmd, int coarse_n, int coarse, int cw, int ch, AeronRectI coarse_area,
						AeronRectI area, int* march_base) {
	const int ctx = (cw + 7) / 8, cty = (ch + 7) / 8, tx = (fx->march_w + 7) / 8, ty = (fx->march_h + 7) / 8;
	const int base = coarse_n > 0 ? ctx * cty : 0;
	if (base + tx * ty > fx->mask_tiles)
		return 0;
	/* the rows: [first, end) of each grid, in tiles from the start of the masks */
	const int coarse_first = coarse_n > 0 ? (coarse_area.y / 8) * ctx : 0;
	const int coarse_end   = coarse_n > 0 ? ((coarse_area.y + coarse_area.height + 7) / 8 < cty ? (coarse_area.y + coarse_area.height + 7) / 8 : cty) * ctx : 0;
	const int march_first  = base + (area.y / 8) * tx;
	const int march_end    = base + ((area.y + area.height + 7) / 8 < ty ? (area.y + area.height + 7) / 8 : ty) * tx;
	if (coarse_end > coarse_first)
		memset(fx->masks + (size_t)coarse_first * 2u, 0, (size_t)(coarse_end - coarse_first) * 2u * sizeof *fx->masks);
	if (march_end > march_first)
		memset(fx->masks + (size_t)march_first * 2u, 0, (size_t)(march_end - march_first) * 2u * sizeof *fx->masks);
	for (int i = 0; i < fx->draw_count; ++i) {
		const int  in_coarse = i < coarse_n;
		AeronRectI r         = in_coarse ? coarse_rect(fx->draws[i].rect, coarse, cw, ch) : fx->draws[i].rect;
		const int  first     = in_coarse ? 0 : base, across = in_coarse ? ctx : tx, down = in_coarse ? cty : ty;
		fx->comp_params[i] = in_coarse ? march_settings(&fx->draws[i], coarse, cw, ch) : march_settings(&fx->draws[i], 1, fx->march_w, fx->march_h);
		if (r.width <= 0 || r.height <= 0)
			continue;
		const uint32_t bit = 1u << (i & 31);
		for (int y = r.y / 8; y <= (r.y + r.height - 1) / 8 && y < down; ++y) {
			uint32_t* row = fx->masks + ((size_t)first + (size_t)y * (size_t)across) * 2u + (size_t)(i >> 5);
			for (int x = r.x / 8; x <= (r.x + r.width - 1) / 8 && x < across; ++x)
				row[(size_t)x * 2u] |= bit;
		}
	}
	*march_base = base;
	AeronBufferUploadDesc uploads[3] = {
		{ fx->march_params, 0, fx->comp_params, (uint32_t)(sizeof fx->comp_params[0] * (size_t)fx->draw_count) },
	};
	uint32_t n = 1;
	if (coarse_end > coarse_first)
		uploads[n++] = (AeronBufferUploadDesc) { fx->march_masks, (uint32_t)((size_t)coarse_first * 2u * sizeof *fx->masks),
												 fx->masks + (size_t)coarse_first * 2u,
												 (uint32_t)((size_t)(coarse_end - coarse_first) * 2u * sizeof *fx->masks) };
	if (march_end > march_first)
		uploads[n++] = (AeronBufferUploadDesc) { fx->march_masks, (uint32_t)((size_t)march_first * 2u * sizeof *fx->masks),
												 fx->masks + (size_t)march_first * 2u,
												 (uint32_t)((size_t)(march_end - march_first) * 2u * sizeof *fx->masks) };
	/* the work counted so far, for the automatic quality (quality_update), once per frame (a frame can have several
	 * views): read in this copy pass, before this frame's march adds to it */
	const int read = g_quality != AERON_VOLUME_EFFECT_QUALITY_HIGH && fx->downloaded_serial != fx->frame_serial;
	if (read)
		fx->downloaded_serial = fx->frame_serial;
	return Aeron_UploadBufferBatchAndDownloadCmd(cmd, uploads, n, read ? fx->work_buf : NULL, read ? fx->work_rb : NULL);
}

/* The compute march (scene_volume_march.comp) of draws `first` to `end` - 1 into `image` and `layer` (`w` x `h`, the
 * draws' depth image `depth`), over `area` of it: each pixel marches the draws of its 8 x 8 tile (the masks from
 * `mask_base`) nearest first, starting from the image when `from_image`, else from nothing. One dispatch per run of
 * draws of the same asset (its textures, tables and colour treatment), each taking its draws' bits and starting from
 * the image the runs before left. */
static int march_dispatch(AeronScene3D* s, AeronSceneVolumeFx* fx, AeronCommandBuffer* cmd, int first, int end, AeronRenderTarget* image,
						  AeronRenderTarget* layer, AeronTexture* depth, int w, int h, int mask_base, AeronRectI area, int from_image) {
	AeronTexture* fog = AeronSceneFogVolume_Texture(s);
	if (!fog)
		return 0;
	const int x0 = area.x / 8, y0 = area.y / 8, x1 = (area.x + area.width + 7) / 8, y1 = (area.y + area.height + 7) / 8;
	if (x1 <= x0 || y1 <= y0)
		return 1;
	/* the streaming pool's textures (the same for every asset), from a draw whose level is in it; level 0's
	 * density from one at level 0 */
	const VfxPlace* pool = NULL;
	AeronTexture*   fine = NULL;
	for (int i = first; i < end; ++i) {
		const VfxDraw* d = &fx->draws[i];
		if (d->place.index != d->asset->index) {
			pool = &d->place;
			if (d->u.temp_level[3] > 0.5f)
				fine = d->place.density;
		}
	}
	for (int run = first; run < end;) {
		const AeronVolumeEffectAsset* a    = fx->draws[run].asset;
		int                           stop = run + 1;
		while (stop < end && fx->draws[stop].asset == a)
			++stop;
		/* the pool's textures, or the asset's when no draw reads the pool (bound, not read) */
		AeronTexture* pool_coarse = pool ? pool->coarse : a->coarse, *pool_flames = pool ? pool->flames : a->flames;
		AeronTexture* pool_index = pool ? pool->index : a->index, *pool_flame_index = pool ? pool->flame_index : a->flame_index;
		AeronComputeTextureBinding rw[2] = { { Aeron_RenderTargetGetTexture(image), 0, 0, 0 }, { Aeron_RenderTargetGetTexture(layer), 0, 0, 0 } };
		AeronComputeBufferBinding  work  = { fx->work_buf, 0 };
		AeronComputePass*          cp    = Aeron_BeginComputePass(&(AeronComputePassDesc) {
			   .command_buffer = cmd, .write_textures = rw, .write_texture_count = 2, .write_buffers = &work, .write_buffer_count = 1,
			   .debug_label = "Explosions" });
		if (!cp)
			return 0;
		Aeron_BindComputePipeline(cp, fx->march_comp_pipe);
		Aeron_BindComputeTextureSampler(cp, 0, fine ? fine : pool_coarse, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 1, pool_coarse, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 2, pool_flames, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 3, pool_index, fx->point);
		Aeron_BindComputeTextureSampler(cp, 4, pool_flame_index, fx->point);
		Aeron_BindComputeTextureSampler(cp, 5, a->coarse, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 6, a->flames, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 7, a->index, fx->point);
		Aeron_BindComputeTextureSampler(cp, 8, a->flame_index, fx->point);
		Aeron_BindComputeTextureSampler(cp, 9, fx->light_atlas, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 10, a->tables, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 11, a->lut, fx->linear);
		Aeron_BindComputeStorageTexture(cp, 0, depth);
		Aeron_BindComputeStorageTexture(cp, 1, fog);
		Aeron_BindComputeStorageBuffer(cp, 0, fx->march_params);
		Aeron_BindComputeStorageBuffer(cp, 1, fx->march_masks);
		/* this run's bits */
		uint32_t bits[2] = { 0u, 0u };
		for (int k = run; k < stop; ++k)
			bits[k >> 5] |= 1u << (k & 31);
		const struct {
			uint32_t tiles[4], size[4];
			float    settings[4];
			uint32_t run[4];
		} du = { { (uint32_t)x0, (uint32_t)y0, (uint32_t)((w + 7) / 8), from_image || run > first ? 1u : 0u },
				 { (uint32_t)w, (uint32_t)h, (uint32_t)mask_base, 0u },
				 { OCCLUSION_CUT, 0.0f, 0.0f, 0.0f },
				 { bits[0], bits[1], (uint32_t)(fx->block * fx->block), fx->frame_serial } };
		Aeron_BindComputeUniformData(cp, 0, &du, sizeof du);
		AeronColourTreatmentGPU tu;
		AeronColourTreatment_GPU(&a->treatment, fx->brightness, &tu);
		Aeron_BindComputeUniformData(cp, 1, &tu, sizeof tu);
		Aeron_DispatchCompute(cp, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 1u);
		Aeron_EndComputePass(cp);
		run = stop;
	}
	return 1;
}

/* The march of the view's explosions, after the depth prepass and before the forward pass, the nearest first, in the
 * compute march: those close enough at a coarser resolution (COARSE_MAX), scaled up, then the others. */
int AeronSceneVolumeFx_March(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneVolumeFx* fx = s->volume_fx;
	if (!AeronSceneVolumeFx_Drawn(s))
		return 1;
	AeronTexture* depth = Aeron_DepthTargetGetTexture(s->depth_rt);
	if (!depth)
		return 1;
	AeronRenderTarget* layer = fx->layer_rt;
	const double       march_area = (double)fx->march_w * fx->march_h;
	/* the coarse march: the leading draws whose voxels stay COARSE_MIN_VOXEL_PX coarse pixels wide, at the resolution
	 * that saves the most march pixels */
	int    coarse = 1, coarse_n = 0;
	double best   = COARSE_MIN_SAVING * march_area;
	for (int f = 2; f <= COARSE_MAX; f *= 2) {
		double area = 0.0;
		int    n    = 0;
		for (; n < fx->draw_count && fx->draws[n].voxel_px >= (float)f * COARSE_MIN_VOXEL_PX; ++n)
			area += (double)fx->draws[n].rect.width * fx->draws[n].rect.height;
		const double saving = area * (1.0 - 1.0 / (double)(f * f));
		if (n > 0 && saving > best)
			best = saving, coarse = f, coarse_n = n;
	}
	const int cw = (fx->march_w + coarse - 1) / coarse, ch = (fx->march_h + coarse - 1) / coarse;
	/* the draws' rectangles together, which the composite's scissor covers */
	const AeronRectI  all = draws_rect(fx, 0, fx->draw_count, 1, 0, 0, 0);
	const AeronRectI* vp  = &s->camera.viewport;
	/* the coarse image's pixels its dispatch writes: every one the scaling up reads, around the close explosions */
	const AeronRectI around = coarse_n > 0 ? draws_rect(fx, 0, coarse_n, coarse, 1, cw, ch) : (AeronRectI) { 0, 0, 0, 0 };
	int              march_base;
	if (!march_upload(fx, cmd, coarse_n, coarse, cw, ch, around, all, &march_base))
		return 0;
	/* 0. the scene's nearest depth in each march pixel, which every explosion's rays stop at, over the draws'
	 * rectangles grown by COARSE_MAX march pixels, and in each coarse pixel, over the coarse draws' rectangles grown by
	 * one: one dispatch from a multiple of 8 march pixels, so each coarse pixel's march pixels are in one group */
	{
		int lo[2] = { all.x - COARSE_MAX, all.y - COARSE_MAX }, hi[2] = { all.x + all.width + COARSE_MAX, all.y + all.height + COARSE_MAX };
		if (coarse_n > 0) {
			lo[0] = around.x * coarse < lo[0] ? around.x * coarse : lo[0], lo[1] = around.y * coarse < lo[1] ? around.y * coarse : lo[1];
			hi[0] = (around.x + around.width) * coarse > hi[0] ? (around.x + around.width) * coarse : hi[0];
			hi[1] = (around.y + around.height) * coarse > hi[1] ? (around.y + around.height) * coarse : hi[1];
		}
		lo[0] = (lo[0] < 0 ? 0 : lo[0]) / 8 * 8, lo[1] = (lo[1] < 0 ? 0 : lo[1]) / 8 * 8;
		hi[0] = hi[0] > fx->march_w ? fx->march_w : hi[0], hi[1] = hi[1] > fx->march_h ? fx->march_h : hi[1];
		if (hi[0] > lo[0] && hi[1] > lo[1]) {
			const VolumeDepthUniforms du = { .area        = { lo[0], lo[1], fx->march_w, fx->march_h },
											 .block       = { fx->block, vp->x, vp->y, coarse_n > 0 ? coarse : 0 },
											 .depth_size  = { 1.0f / (float)s->render_w, 1.0f / (float)s->render_h, (float)s->render_w,
															  (float)s->render_h },
											 .coarse_size = { cw, ch, 0, 0 } };
			AeronComputeTextureBinding rw[2] = { { Aeron_RenderTargetGetTexture(fx->march_depth_rt), 0, 0, 0 },
												 { Aeron_RenderTargetGetTexture(fx->coarse_depth_rt), 0, 0, 0 } };
			AeronComputePass*          cp    = Aeron_BeginComputePass(&(AeronComputePassDesc) {
				   .command_buffer = cmd, .write_textures = rw, .write_texture_count = 2, .debug_label = "Explosions depth" });
			if (!cp)
				return 0;
			Aeron_BindComputePipeline(cp, fx->depth_pipe);
			Aeron_BindComputeTextureSampler(cp, 0, depth, fx->point);
			Aeron_BindComputeUniformData(cp, 0, &du, sizeof du);
			Aeron_DispatchCompute(cp, (uint32_t)((hi[0] - lo[0] + 7) / 8), (uint32_t)((hi[1] - lo[1] + 7) / 8), 1u);
			Aeron_EndComputePass(cp);
		}
	}
	AeronTexture* march_depth = Aeron_RenderTargetGetTexture(fx->march_depth_rt);
	if (coarse_n > 0) {
		const AeronRectI coarse_all = draws_rect(fx, 0, coarse_n, 1, 0, 0, 0);
		AeronRenderPass* pass       = NULL;
		/* 2. the coarse march, over every coarse pixel the scaling up reads */
		if (!march_dispatch(s, fx, cmd, 0, coarse_n, fx->coarse_rt, fx->coarse_layer_rt, Aeron_RenderTargetGetTexture(fx->coarse_depth_rt),
							cw, ch, 0, around, 0))
			return 0;
		/* 3. scaled up into the march's image and layer, the edges marked */
		const VolumeUpsampleUniforms uu = { .coarse     = { (float)coarse, (float)cw, (float)ch, 1.0f },
											.depth_rect = { 0.0f, 0.0f, (float)fx->march_w, (float)fx->march_h },
											.edge       = { EDGE_DEPTH_RATIO, 0.0f, 0.0f, 0.0f } };
		AeronRenderTarget* up_extra[2] = { layer, fx->edge_rt };
		pass = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
			.color_target = fx->march_rt, .extra_color_target_count = 2, .extra_color_targets = up_extra,
			.viewport = { 0, 0, fx->march_w, fx->march_h }, .clear_color = 1, .clear_color_rgba = { 0.0f, 0.0f, 0.0f, 0.0f },
			.command_buffer = cmd, .debug_label = "Explosions coarse upsample" });
		if (!pass)
			return 0;
		Aeron_BindGraphicsPipeline(pass, fx->upsample_pipe);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->coarse_rt), fx->point);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 1, Aeron_RenderTargetGetTexture(fx->coarse_layer_rt), fx->point);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 2, Aeron_RenderTargetGetTexture(fx->coarse_depth_rt), fx->point);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 3, march_depth, fx->point);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &uu, sizeof uu);
		Aeron_SetScissor(pass, &coarse_all);
		AeronSceneFullscreen_Draw(pass, NULL);
		Aeron_EndRenderPass(pass);
		/* 4. the coarse draws again at the march's resolution, on the marked edges only */
		pass = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
			.color_target = fx->march_rt, .extra_color_target_count = 1, .extra_color_targets = &layer,
			.viewport = { 0, 0, fx->march_w, fx->march_h }, .command_buffer = cmd, .debug_label = "Explosions coarse edges" });
		if (!pass)
			return 0;
		for (int i = 0; i < coarse_n; ++i)
			march_edges(s, fx, pass, &fx->draws[i], march_depth, Aeron_RenderTargetGetTexture(fx->edge_rt));
		Aeron_EndRenderPass(pass);
	}
	/* 5. the others, under the close ones */
	if (coarse_n < fx->draw_count &&
		!march_dispatch(s, fx, cmd, coarse_n, fx->draw_count, fx->march_rt, layer, march_depth, fx->march_w, fx->march_h, march_base, all,
						coarse_n > 0))
		return 0;
	/* the composite's scissor: the explosions' rectangles, in the viewport's pixels */
	int x0 = vp->x + all.x * fx->block, y0 = vp->y + all.y * fx->block;
	int x1 = vp->x + (all.x + all.width) * fx->block, y1 = vp->y + (all.y + all.height) * fx->block;
	x1 = x1 > vp->x + vp->width ? vp->x + vp->width : x1;
	y1 = y1 > vp->y + vp->height ? vp->y + vp->height : y1;
	fx->composite_rect = (AeronRectI) { x0, y0, x1 - x0, y1 - y0 };
	fx->marched        = x1 > x0 && y1 > y0;
	return 1;
}

/* Blends the march's image over the scene, in the forward pass after the
 * opaque meshes. */
void AeronSceneVolumeFx_Composite(AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass) {
	AeronSceneVolumeFx* fx = s->volume_fx;
	if (!fx || !fx->marched || !fx->composite_pipe)
		return;
	VolumeCompositeUniforms u;
	memset(&u, 0, sizeof u);
	/* the viewport's uv to the march target's (the march is rounded up to whole march pixels, in the targets'
	 * top-left), and the largest, the last marched pixel's centre, so the filtering never reads past it */
	u.uv_scale[0] = (float)s->camera.viewport.width / (float)(fx->alloc_w * fx->block);
	u.uv_scale[1] = (float)s->camera.viewport.height / (float)(fx->alloc_h * fx->block);
	u.uv_scale[2] = ((float)fx->march_w - 0.5f) / (float)fx->alloc_w;
	u.uv_scale[3] = ((float)fx->march_h - 0.5f) / (float)fx->alloc_h;
	Aeron_GpuDebugPush(cmd, "Explosions composite");
	Aeron_BindGraphicsPipeline(pass, fx->composite_pipe);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->march_rt), fx->linear);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &u, sizeof u);
	Aeron_SetScissor(pass, &fx->composite_rect);
	AeronSceneFullscreen_Draw(pass, NULL);
	Aeron_SetScissor(pass, &s->camera.viewport);
	Aeron_GpuDebugPop(cmd);
}
