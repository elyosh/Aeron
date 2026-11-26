/*
 * Volume effects (aeron/scene/volume_effect.h): explosions ray-marched from
 * a simulation's density, temperature and flames.
 *
 * The asset. Every frame of the pack stays on the GPU (no streaming yet):
 *   - three brick atlases (scene_volume_bricks.hlsli): the finest level's
 *     density (BC4), the coarser levels' density and temperature (BC5), and
 *     every level's flames (BC4). The pack's blocks are placed as they are:
 *     a brick is a slot of 12^3 texels, 3 x 3 blocks per slice. Slots fill
 *     layers of ATLAS_SLOTS x ATLAS_SLOTS, one layer after the other, so the
 *     upload is a few large copies;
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
 *   1. the march (scene_volume_march.frag), after the depth prepass, into a
 *      target at a fraction of the render size, one draw per explosion with
 *      its scissor, the farthest first; each explosion gets its asset's
 *      colour treatment and the fog's fade;
 *   2. the composite (scene_volume_composite.frag), in the forward pass
 *      after the opaque meshes: the march's image scaled up.
 *
 * Coordinates: the volume's axes are the simulation grid's (numpy) x, y, z,
 * in metres; its textures' u, v, w are the grid's z, y, x.
 */
#include "internal.h"

#include "aeron/config_file.h"
#include "aeron/log.h"
#include "aeron/scene/volume_effect.h"
#include "aeron/scene/volume_pack.h"

#include <zstd.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define VFX_LOG "aeron.volume"

/* The pack's bricks: 10^3 voxels stored as 12^3 texels. */
#define BRICK 10
#define SLOT 12
#define BLOCKS_PER_SLOT PACK_BLOCKS_PER_SLOT
#define MAX_LEVELS 8
/* Atlas layers: ATLAS_SLOTS x ATLAS_SLOTS slots (768 texels, so a row of
 * blocks is a multiple of 256 bytes), at most MAX_LAYERS of them (2040 texels
 * deep, under the 2048 that every backend allows). */
#define ATLAS_SLOTS 64
#define MAX_LAYERS 170
#define MAX_TEXTURE_SIZE 2048
#define GLOW_TALL 56
/* The tables per frame: 16 temperatures by 24 rows; the lighting table, 64
 * optical depths by 32 angles. */
#define TABLE_W 16
#define TABLE_ROWS 24
#define LUT_TAU 64
#define LUT_COS 32
#define LUT_TAU_MAX 96.0f
/* volume_fit's model: the fire tables are 16 temperatures by 8 flames. */
#define FIT_NT 16
#define FIT_NF 8
#define FIT_ND 8

/* Explosions per frame, and the light grids' atlas: the grids are stacked along its depth, and its width and
 * height are the largest grid's size (MAX_CELLS in scene_volume_light.comp.hlsl). */
#define MAX_EFFECTS 32
#define LIGHT_ATLAS_SIZE 64
#define LIGHT_ATLAS_MAX_DEPTH 1024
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

#define GRADE_POINTS 32
#define SAT_BANDS 12
#define SAT_POINTS 64

typedef struct VfxFrame {
	float k, density_max, glow_scale;
	/* The smoke's light per unit of albedo, at no optical depth, averaged
	 * over the directions, under the light the asset was fitted under: the
	 * sum of the lighting table's weights times its tints, over 4 pi. */
	float fitted_light[3];
	/* the box of the voxels with smoke, one voxel of margin, in texture
	 * coordinates (u, v, w) */
	float box_min[3], box_max[3];
	int   empty;
} VfxFrame;

struct AeronVolumeEffectAsset {
	int       frames, levels, grid, glow_size;
	float     voxel, origin[3], frame_seconds;
	float     density_top; /* the albedo table's density axis: the asset's densest voxel */
	int       level_n[MAX_LEVELS], level_nb[MAX_LEVELS], level_offset[MAX_LEVELS], index_w;
	int       regions_per_row, glow_per_row;
	VfxFrame* frame;
	/* textures, and their sizes in texels (u, v, w) */
	AeronTexture *fine, *coarse, *flames, *index, *flame_index, *glow, *tables, *lut;
	int           fine_size[3], coarse_size[3], flames_size[3], index_size[3], glow_size3[3];
	int           tables_h, lut_h;
	/* the colour treatment */
	int   has_treatment, grade_count, band_count, band_points;
	float grade_x[GRADE_POINTS], grade_y[GRADE_POINTS], sat_lum[SAT_BANDS], sat_x[SAT_POINTS], sat_k[SAT_POINTS];
	float weights[3], exposure;
};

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
	AeronSceneFogGPU fog;
} VolumeMarchUniforms;

/* An asset's colour treatment, for the march (scene_volume_treatment.hlsli). */
typedef struct VolumeTreatmentUniforms {
	float grade_x[GRADE_POINTS], grade_y[GRADE_POINTS], sat_lum[SAT_BANDS], sat_x[SAT_POINTS], sat_k[SAT_POINTS];
	float weights[4], counts[4];
} VolumeTreatmentUniforms;

typedef struct VolumeCompositeUniforms {
	float uv_scale[4];
} VolumeCompositeUniforms;

/* One explosion of the view being rendered. */
typedef struct VfxDraw {
	const AeronVolumeEffectAsset* asset;
	VolumeMarchUniforms           u;
	AeronRectI                    rect; /* in march pixels */
	float                         distance;
} VfxDraw;

/* An explosion's light grid for the frame (AeronSceneVolumeFx_PrepareFrame),
 * shared by the views: its job, and for the march, the sun's direction in
 * the volume's axes and the grid's place in the light atlas
 * (VolumeMarchUniforms' fields of the same names). */
typedef struct VfxGrid {
	int                           ok;
	const AeronVolumeEffectAsset* asset;
	VolumeLightJob                job;
	float                         to_light[3], light_origin[3], light_x[3], light_y[3], light_z[3];
} VfxGrid;

typedef struct AeronSceneVolumeFx {
	AeronSceneVolumeEffectDesc list[MAX_EFFECTS];
	int                        count;
	float                      to_sun[3], sun_color[3], resolution;
	AeronSceneVolumeEffectLighting lighting;
	/* GPU objects, made at the first frame with effects; `failed` turns the
	 * effects off for good after a failure */
	int                    tried, failed;
	AeronComputePipeline * light_pipe, *density_pipe, *shadow_pipe;
	AeronShader *          vs, *march_fs, *composite_fs;
	AeronGraphicsPipeline* march_pipe;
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
	int           shadow_depth, shadow_full_logged;
	int                    light_depth;
	AeronBuffer*           jobs;
	AeronBuffer*           point_lights;
	AeronRenderTarget*     march_rt;
	/* the explosion layer, beside march_rt (scene_volume_layer.hlsli) */
	AeronRenderTarget* layer_rt;
	int                    march_w, march_h, block;
	/* the view being rendered */
	VfxDraw                       draws[MAX_EFFECTS];
	int                           draw_count;
	/* the frame's light grids, by explosion (fx->list), and whether they're made */
	VfxGrid grids[MAX_EFFECTS];
	int     frame_ready;
	/* the draws' point lights, POINT_LIGHTS_PER_EFFECT per draw */
	VolumePointLight              lights[MAX_EFFECTS * POINT_LIGHTS_PER_EFFECT];
	int                           light_count;
	AeronRectI                    composite_rect;
	int                           marched;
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

static uint16_t half_from_float(float f) {
	union {
		float    f;
		uint32_t u;
	} v = { f };
	const uint32_t sign = (v.u >> 16) & 0x8000u;
	int32_t        e    = (int32_t)((v.u >> 23) & 0xffu) - 127 + 15;
	uint32_t       m    = v.u & 0x7fffffu;
	if (((v.u >> 23) & 0xffu) == 0xffu)
		return (uint16_t)(sign | 0x7c00u | (m ? 0x200u : 0));
	if (e >= 31)
		return (uint16_t)(sign | 0x7c00u);
	if (e <= 0) {
		if (e < -10)
			return (uint16_t)sign;
		m |= 0x800000u;
		const uint32_t shift = (uint32_t)(14 - e);
		uint32_t       h     = m >> shift;
		if ((m >> (shift - 1)) & 1u)
			++h;
		return (uint16_t)(sign | h);
	}
	uint32_t h = sign | ((uint32_t)e << 10) | (m >> 13);
	if (m & 0x1000u)
		++h;
	return (uint16_t)h;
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

/* The colour treatment of NAME.yaml (volume_bake's colour_treatment, the
 * study's look_params.json): 0 when it isn't there or doesn't fit. */
static int read_treatment(AeronVolumeEffectAsset* a, const AeronConfigNode* t, const char* path) {
	if (!t)
		return 0;
	const AeronConfigNode* lg = node_at(t, "luminance_grade");
	const AeronConfigNode* sg = node_at(t, "saturation_grade");
	a->exposure               = (float)node_float(t, "exposure", 1.0);
	a->grade_count            = node_floats(node_at(lg, "log_in"), a->grade_x, GRADE_POINTS);
	const int out_count       = node_floats(node_at(lg, "log_out"), a->grade_y, GRADE_POINTS);
	a->band_count             = node_floats(node_at(sg, "log_lum_centres"), a->sat_lum, SAT_BANDS);
	const AeronConfigNode* xs = node_at(sg, "sat_centres");
	const AeronConfigNode* ks = node_at(sg, "factors");
	const int              wc = node_floats(node_at(sg, "luminance_weights"), a->weights, 3);
	if (a->grade_count < 2 || out_count != a->grade_count || a->band_count < 1 || wc != 3 || !xs || !ks ||
		(int)AeronConfigNode_SequenceCount(xs) != a->band_count || (int)AeronConfigNode_SequenceCount(ks) != a->band_count) {
		Aeron_LogWarn(VFX_LOG, "%s: the colour treatment is incomplete; the explosion is drawn without it", path);
		return 0;
	}
	a->band_points = 0;
	for (int b = 0; b < a->band_count; ++b) {
		float     x[16], k[16];
		const int nx = node_floats(AeronConfigNode_SequenceGet(xs, (size_t)b), x, 16);
		const int nk = node_floats(AeronConfigNode_SequenceGet(ks, (size_t)b), k, 16);
		if (nx < 1 || nx != nk || (b && nx != a->band_points) || a->band_count * nx > SAT_POINTS) {
			Aeron_LogWarn(VFX_LOG, "%s: the saturation grade doesn't fit; the explosion is drawn without the colour treatment",
						  path);
			return 0;
		}
		a->band_points = nx;
		memcpy(a->sat_x + b * nx, x, sizeof(float) * (size_t)nx);
		memcpy(a->sat_k + b * nx, k, sizeof(float) * (size_t)nx);
	}
	const AeronConfigNode* agx = node_at(t, "agx");
	const AeronConfigNode* ramp = node_at(agx, "highlight_ramp");
	if (ramp && AeronConfigNode_Bool(ramp, 0))
		Aeron_LogWarn(VFX_LOG, "%s: the colour treatment was fitted with AgX's highlight ramp on", path);
	return 1;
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

/* A level chunk's brick and flame counts, from its first 16 bytes, without
 * unpacking the rest. */
static int pack_level_counts(const PackView* p, const PackChunk* c, uint32_t* bricks, uint32_t* flames) {
	if (!c || c->offset > p->size || c->packed > p->size - c->offset || c->size < 16)
		return 0;
	ZSTD_DCtx* dctx = ZSTD_createDCtx();
	if (!dctx)
		return 0;
	uint32_t       head[4];
	ZSTD_inBuffer  in  = { p->data + c->offset, c->packed, 0 };
	ZSTD_outBuffer out = { head, sizeof head, 0 };
	while (out.pos < out.size) {
		const size_t r = ZSTD_decompressStream(dctx, &out, &in);
		if (ZSTD_isError(r) || (r == 0 && out.pos < out.size) || (in.pos == in.size && out.pos < out.size))
			break;
	}
	ZSTD_freeDCtx(dctx);
	if (out.pos < out.size)
		return 0;
	*bricks = head[0], *flames = head[1];
	return 1;
}

/* An atlas being filled, one layer at a time. */
typedef struct AtlasFill {
	AeronTexture* texture;
	int           block_bytes, rows; /* rows of slots per layer */
	uint32_t      next;               /* the next free slot */
	uint8_t*      layer;              /* the layer being filled */
	int           layer_index;        /* the layer it is, -1 for none */
	const char*   name;
} AtlasFill;

static size_t atlas_layer_bytes(const AtlasFill* f) {
	return (size_t)SLOT * (f->rows * 3) * (ATLAS_SLOTS * 3) * (size_t)f->block_bytes;
}

static int atlas_flush(AtlasFill* f) {
	if (f->layer_index < 0)
		return 1;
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
	f->layer_index = -1;
	return ok;
}

/* Places one brick's blocks in the next slot; its slot in *slot (u, v, w). */
static int atlas_place(AtlasFill* f, const uint8_t* blocks, uint8_t slot[3]) {
	const uint32_t per_layer = (uint32_t)(ATLAS_SLOTS * f->rows);
	const int      L = (int)(f->next / per_layer), sx = (int)(f->next % per_layer % ATLAS_SLOTS),
			  sy = (int)(f->next % per_layer / ATLAS_SLOTS);
	if (L != f->layer_index) {
		if (!atlas_flush(f))
			return 0;
		memset(f->layer, 0, atlas_layer_bytes(f));
		f->layer_index = L;
	}
	const int bpr = ATLAS_SLOTS * 3, bh = f->rows * 3; /* blocks per row, block rows per slice */
	for (int w = 0; w < SLOT; ++w)
		for (int r = 0; r < 3; ++r)
			memcpy(f->layer + (((size_t)w * bh + sy * 3 + r) * bpr + sx * 3) * f->block_bytes,
				   blocks + ((size_t)(w * 3 + r) * 3) * f->block_bytes, (size_t)3 * f->block_bytes);
	slot[0] = (uint8_t)sx, slot[1] = (uint8_t)sy, slot[2] = (uint8_t)L;
	++f->next;
	return 1;
}

/* An atlas for `slots` bricks: its size in texels, and the texture. */
static int atlas_create(AtlasFill* f, uint32_t slots, AeronTextureFormat format, int block_bytes, const char* name,
						AeronTexture** out, int size[3]) {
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
	*out     = Aeron_CreateTexture(&desc);
	f->layer = malloc(atlas_layer_bytes(f));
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

static float hg(float g, float c) {
	return (1.0f - g * g) / (4.0f * 3.14159265f * powf(1.0f + g * g - 2.0f * g * c, 1.5f));
}

/* Frame f's tables and lighting table, as half floats, into its rows. */
static void frame_tables(const FrameInfo* info, uint16_t* tables, uint16_t* lut) {
	static const float shadow[6]  = { 0.0625f, 0.125f, 0.25f, 0.5f, 1.0f, 2.0f };
	static const float phase_g[4] = { -0.3f, 0.0f, 0.3f, 0.6f };
	/* rows 0-7 the fire per metre, 8-15 per extinction (over flames), 16-23 the albedo (over density) */
	for (int iu = 0; iu < FIT_NT; ++iu)
		for (int iv = 0; iv < 8; ++iv)
			for (int c = 0; c < 4; ++c) {
				tables[((size_t)iv * TABLE_W + iu) * 4 + c] = half_from_float(c < 3 ? info->fire[(iu * FIT_NF + iv) * 3 + c] : 0.0f);
				tables[((size_t)(8 + iv) * TABLE_W + iu) * 4 + c] =
					half_from_float(c < 3 ? info->fire[(FIT_NT * FIT_NF + iu * FIT_NF + iv) * 3 + c] : 0.0f);
				tables[((size_t)(16 + iv) * TABLE_W + iu) * 4 + c] = half_from_float(c == 0 ? info->albedo[iu * FIT_ND + iv] : 0.0f);
			}
	for (int j = 0; j < LUT_COS; ++j)
		for (int i = 0; i < LUT_TAU; ++i) {
			const float cosv = -1.0f + 2.0f * j / (LUT_COS - 1);
			const float s    = (float)i / (LUT_TAU - 1);
			const float tau  = LUT_TAU_MAX * s * s;
			for (int c = 0; c < 3; ++c) {
				double v = 0.0;
				for (int q = 0; q < 4; ++q)
					for (int k = 0; k < 6; ++k)
						v += info->light_mix[q * 6 + k] * hg(phase_g[q], cosv) * exp(-shadow[k] * info->light_alphas[c] * tau);
				lut[((size_t)j * LUT_TAU + i) * 4 + c] = half_from_float((float)(v * info->light_tints[c]));
			}
			lut[((size_t)j * LUT_TAU + i) * 4 + 3] = 0;
		}
}

/* Frame f's region of the index: its first texel along u and along w. */
static void region_of(const AeronVolumeEffectAsset* a, int f, int* u, int* w) {
	*u = (f % a->regions_per_row) * a->index_w;
	*w = (f / a->regions_per_row) * a->level_nb[0];
}

static void glow_tile_of(const AeronVolumeEffectAsset* a, int f, int* tu, int* tw) {
	*tu = f % a->glow_per_row;
	*tw = f / a->glow_per_row;
}

/* Places every frame's bricks and glow, and fills the index and the tables. */
static int load_frames(AeronVolumeEffectAsset* a, const PackView* p, const char* path) {
	const PackHeader* h = p->head;
	uint32_t          fine_slots = 0, coarse_slots = 0, flame_slots = 0;
	for (int f = 0; f < a->frames; ++f)
		for (int L = 0; L < a->levels; ++L) {
			uint32_t b = 0, fl = 0;
			if (!pack_level_counts(p, pack_find(p, f, L), &b, &fl)) {
				Aeron_LogError(VFX_LOG, "%s: frame %d level %d is missing or broken", path, f, L);
				return 0;
			}
			*(L == 0 ? &fine_slots : &coarse_slots) += b;
			flame_slots += fl;
		}
	AtlasFill fine, coarse, flames;
	int       ok = atlas_create(&fine, fine_slots, AERON_TEXTURE_FORMAT_BC4_R_UNORM, 8, "explosion density", &a->fine, a->fine_size) &&
			 atlas_create(&coarse, coarse_slots, AERON_TEXTURE_FORMAT_BC5_RG_UNORM, 16, "explosion density and temperature", &a->coarse,
						  a->coarse_size) &&
			 atlas_create(&flames, flame_slots, AERON_TEXTURE_FORMAT_BC4_R_UNORM, 8, "explosion flames", &a->flames, a->flames_size);
	/* the index regions and glow tiles */
	a->regions_per_row = MAX_TEXTURE_SIZE / a->index_w;
	a->regions_per_row = a->regions_per_row > a->frames ? a->frames : a->regions_per_row;
	const int region_rows = (a->frames + a->regions_per_row - 1) / a->regions_per_row;
	a->index_size[0] = a->regions_per_row * a->index_w, a->index_size[1] = a->level_nb[0], a->index_size[2] = region_rows * a->level_nb[0];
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
		a->index       = plain_texture(a->index_size[0], a->index_size[1], a->index_size[2], AERON_TEXTURE_FORMAT_RGBA8_UNORM, "explosion index");
		a->flame_index = plain_texture(a->index_size[0], a->index_size[1], a->index_size[2], AERON_TEXTURE_FORMAT_RGBA8_UNORM,
									   "explosion flame index");
		a->glow   = plain_texture(a->glow_size3[0], a->glow_size3[1], a->glow_size3[2], AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM, "explosion glow");
		a->tables = plain_texture(TABLE_W, a->tables_h, 0, AERON_TEXTURE_FORMAT_RGBA16_FLOAT, "explosion tables");
		a->lut    = plain_texture(LUT_TAU, a->lut_h, 0, AERON_TEXTURE_FORMAT_RGBA16_FLOAT, "explosion lighting table");
		ok        = a->index && a->flame_index && a->glow && a->tables && a->lut;
	}
	const size_t region_bytes = (size_t)a->index_w * a->level_nb[0] * a->level_nb[0] * 4;
	uint8_t*     index        = ok ? malloc(region_bytes) : NULL;
	uint8_t*     flame_index  = ok ? malloc(region_bytes) : NULL;
	uint16_t*    tables       = ok ? malloc((size_t)TABLE_W * a->tables_h * 8) : NULL;
	uint16_t*    lut          = ok ? malloc((size_t)LUT_TAU * a->lut_h * 8) : NULL;
	uint8_t*     chunk        = NULL;
	size_t       cap          = 0;
	ok                        = ok && index && flame_index && tables && lut;
	const size_t glow_bytes   = (size_t)a->glow_size * a->glow_size * a->glow_size; /* BC7: one byte per texel */
	for (int f = 0; ok && f < a->frames; ++f) {
		/* the frame's own chunk: FrameInfo, then the glow */
		FrameInfo info;
		if (!pack_unpack(p, pack_find(p, f, 255), &chunk, &cap) || pack_find(p, f, 255)->size < sizeof info + glow_bytes) {
			Aeron_LogError(VFX_LOG, "%s: frame %d's chunk is missing or broken", path, f);
			ok = 0;
			break;
		}
		memcpy(&info, chunk, sizeof info);
		VfxFrame* fr    = &a->frame[f];
		fr->k           = info.k;
		fr->density_max = info.density_max;
		fr->glow_scale  = info.glow_scale;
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
		int tu, tw;
		glow_tile_of(a, f, &tu, &tw);
		ok = Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture  = a->glow,
																  .x        = tu * a->glow_size,
																  .width    = a->glow_size,
																  .height   = a->glow_size,
																  .z        = tw * a->glow_size,
																  .depth    = a->glow_size,
																  .raw_data = chunk + sizeof info,
																  .raw_size = (uint32_t)glow_bytes });
		frame_tables(&info, tables + (size_t)TABLE_W * TABLE_ROWS * 4 * f, lut + (size_t)LUT_TAU * LUT_COS * 4 * f);
		/* the levels */
		memset(index, 0, region_bytes);
		memset(flame_index, 0, region_bytes);
		const int nb0 = a->level_nb[0], iw = a->index_w;
		for (int L = 0; ok && L < a->levels; ++L) {
			const PackChunk* c = pack_find(p, f, L);
			if (!pack_unpack(p, c, &chunk, &cap) || c->size < 16) {
				Aeron_LogError(VFX_LOG, "%s: frame %d level %d is broken", path, f, L);
				ok = 0;
				break;
			}
			uint32_t head[4];
			memcpy(head, chunk, sizeof head);
			const uint32_t count = head[0], flame_count = head[1], nb = head[2];
			const size_t   bsize = L == 0 ? 8 : 16;
			const size_t   need  = 16 + (size_t)count * 8 + (size_t)count * BLOCKS_PER_SLOT * bsize +
							   (size_t)flame_count * BLOCKS_PER_SLOT * 8 + (size_t)nb * nb * nb;
			if ((int)nb != a->level_nb[L] || flame_count > count || need > c->size) {
				Aeron_LogError(VFX_LOG, "%s: frame %d level %d doesn't match its header", path, f, L);
				ok = 0;
				break;
			}
			const uint8_t* rec    = chunk + 16;
			const uint8_t* blocks = rec + (size_t)count * 8;
			const uint8_t* fblk   = blocks + (size_t)count * BLOCKS_PER_SLOT * bsize;
			const uint8_t* dist   = fblk + (size_t)flame_count * BLOCKS_PER_SLOT * 8;
			/* the empty bricks' distances (numpy order), then the occupied bricks */
			for (uint32_t x = 0; x < nb; ++x)
				for (uint32_t y = 0; y < nb; ++y)
					for (uint32_t z = 0; z < nb; ++z) {
						uint8_t* e = index + ((((size_t)x * nb0 + y) * iw) + a->level_offset[L] + z) * 4;
						e[3]       = dist[((size_t)x * nb + y) * nb + z];
					}
			uint32_t fi = 0;
			for (uint32_t i = 0; ok && i < count; ++i) {
				const uint8_t* r = rec + (size_t)i * 8;
				if (r[0] >= nb || r[1] >= nb || r[2] >= nb) {
					ok = 0;
					break;
				}
				const size_t at = ((((size_t)r[0] * nb0 + r[1]) * iw) + a->level_offset[L] + r[2]) * 4;
				uint8_t      slot[3];
				ok = atlas_place(L == 0 ? &fine : &coarse, blocks + (size_t)i * BLOCKS_PER_SLOT * bsize, slot);
				memcpy(index + at, slot, 3);
				index[at + 3] = 0;
				flame_index[at] = flame_index[at + 1] = flame_index[at + 2] = 255;
				flame_index[at + 3]                                         = r[3];
				if (ok && r[4] && fi < flame_count) {
					ok = atlas_place(&flames, fblk + (size_t)(fi++) * BLOCKS_PER_SLOT * 8, slot);
					memcpy(flame_index + at, slot, 3);
				}
			}
			if (!ok)
				Aeron_LogError(VFX_LOG, "%s: frame %d level %d: a brick couldn't be placed", path, f, L);
		}
		int ru, rw;
		region_of(a, f, &ru, &rw);
		ok = ok &&
			 Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = a->index, .x = ru, .width = iw, .height = nb0, .z = rw,
																  .depth = nb0, .raw_data = index, .raw_size = (uint32_t)region_bytes }) &&
			 Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = a->flame_index, .x = ru, .width = iw, .height = nb0, .z = rw,
																  .depth = nb0, .raw_data = flame_index, .raw_size = (uint32_t)region_bytes });
	}
	ok = ok && atlas_flush(&fine) && atlas_flush(&coarse) && atlas_flush(&flames);
	ok = ok &&
		 Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = a->tables, .width = TABLE_W, .height = a->tables_h, .raw_data = tables,
															  .raw_size = (uint32_t)((size_t)TABLE_W * a->tables_h * 8) }) &&
		 Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = a->lut, .width = LUT_TAU, .height = a->lut_h, .raw_data = lut,
															  .raw_size = (uint32_t)((size_t)LUT_TAU * a->lut_h * 8) });
	if (ok)
		Aeron_LogInfo(VFX_LOG, "%s: %d frames, %u + %u + %u bricks (density, coarser levels, flames)", path, a->frames, fine_slots, coarse_slots,
					  flame_slots);
	(void)h;
	free(fine.layer), free(coarse.layer), free(flames.layer);
	free(index), free(flame_index), free(tables), free(lut), free(chunk);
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
		a->has_treatment = read_treatment(a, node_at(r, "colour_treatment"), yaml_path);
		a->index_w       = 0;
		for (int L = 0; L < a->levels; ++L) {
			a->level_n[L]      = a->grid >> L;
			a->level_nb[L]     = (a->level_n[L] + BRICK - 1) / BRICK;
			a->level_offset[L] = a->index_w;
			a->index_w += a->level_nb[L];
		}
		ok = a->level_nb[0] <= 255 && a->index_w <= MAX_TEXTURE_SIZE && (int)AeronConfigNode_Int(node_at(r, "frames"), a->frames) == a->frames;
		if (!ok)
			Aeron_LogError(VFX_LOG, "%s and %s don't match", yaml_path, volume_path);
		a->frame = ok ? calloc((size_t)a->frames, sizeof *a->frame) : NULL;
		ok       = ok && a->frame && load_frames(a, &p, volume_path);
	}
	free(data);
	AeronConfigFile_Destroy(cfg);
	if (!ok) {
		AeronVolumeEffect_Release(a);
		return NULL;
	}
	return a;
}

void AeronVolumeEffect_Release(AeronVolumeEffectAsset* a) {
	if (!a)
		return;
	AeronTexture* t[] = { a->fine, a->coarse, a->flames, a->index, a->flame_index, a->glow, a->tables, a->lut };
	for (size_t i = 0; i < sizeof t / sizeof t[0]; ++i)
		if (t[i])
			Aeron_DestroyTexture(t[i]);
	free(a->frame);
	free(a);
}

int AeronVolumeEffect_FrameCount(const AeronVolumeEffectAsset* a) {
	return a ? a->frames : 0;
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

void AeronScene_SetVolumeEffectResolution(AeronScene3D* s, float scale) {
	AeronSceneVolumeFx* fx = s ? fx_of(s) : NULL;
	if (fx)
		fx->resolution = scale < 0.0f ? 0.0f : scale > 1.0f ? 1.0f : scale;
}

int AeronSceneVolumeFx_Wanted(const AeronScene3D* s) {
	const AeronSceneVolumeFx* fx = s->volume_fx;
	return fx && !fx->failed && fx->count > 0 && fx->resolution > 0.0f;
}

/* ---- GPU objects ---- */

static int fx_create(AeronSceneVolumeFx* fx) {
	if (fx->tried)
		return !fx->failed;
	fx->tried      = 1;
	fx->light_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                            = "scene_volume_light.comp",
		.sampler_count                   = 8,
		.readonly_storage_buffer_count   = 2,
		.readwrite_storage_texture_count = 1,
		.uniform_buffer_count            = 1,
		.thread_count_x                  = 8,
		.thread_count_y                  = 8,
		.thread_count_z                  = 1,
	});
	fx->shadow_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                            = "scene_volume_shadow.comp",
		.sampler_count                   = 1,
		.readonly_storage_buffer_count   = 2,
		.readwrite_storage_texture_count = 1,
		.uniform_buffer_count            = 1,
		.thread_count_x                  = 8,
		.thread_count_y                  = 8,
		.thread_count_z                  = 1,
	});
	fx->density_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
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
	fx->vs           = AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert", AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	fx->march_fs     = AeronSceneInternal_CompileFogShader("scene_volume_march.frag", AERON_SHADER_STAGE_FRAGMENT, 9, 2, 0, 1);
	fx->composite_fs = AeronSceneInternal_CompileShader("scene_volume_composite.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	fx->linear       = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
																 .mag_filter = AERON_FILTER_LINEAR,
																 .mip_filter = AERON_FILTER_NEAREST,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	fx->point        = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_NEAREST,
																 .mag_filter = AERON_FILTER_NEAREST,
																 .mip_filter = AERON_FILTER_NEAREST,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	fx->jobs         = Aeron_CreateBuffer(&(AeronBufferDesc) { .size       = sizeof(VolumeLightJob) * MAX_EFFECTS,
															   .usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
															   .debug_name = "explosion light jobs" });
	fx->point_lights = Aeron_CreateBuffer(&(AeronBufferDesc) { .size       = sizeof fx->lights,
															   .usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
															   .debug_name = "explosion point lights" });
	if (fx->march_fs) {
		const AeronBlendStateDesc over = { .enabled   = 1,
										   .src_color = AERON_BLEND_ONE,
										   .dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
										   .color_op  = AERON_BLEND_OP_ADD,
										   .src_alpha = AERON_BLEND_ONE,
										   .dst_alpha = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
										   .alpha_op  = AERON_BLEND_OP_ADD };
		/* the explosion layer: the nearest start and the farthest end with MAX, the opacity "over" */
		const AeronColorTargetStateDesc targets[2] = {
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, over },
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			  { .enabled   = 1,
				.src_color = AERON_BLEND_ONE,
				.dst_color = AERON_BLEND_ONE,
				.color_op  = AERON_BLEND_OP_MAX,
				.src_alpha = AERON_BLEND_ONE,
				.dst_alpha = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
				.alpha_op  = AERON_BLEND_OP_ADD } },
		};
		fx->march_pipe = fx->vs ? AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
									  .vertex_shader      = fx->vs,
									  .fragment_shader    = fx->march_fs,
									  .color_target_count = 2,
									  .color_targets      = targets,
									  .sample_count       = AERON_SAMPLE_COUNT_1 })
								: NULL;
	}
	fx->failed = !fx->light_pipe || !fx->density_pipe || !fx->shadow_pipe || !fx->vs || !fx->march_fs || !fx->composite_fs || !fx->linear || !fx->point || !fx->jobs || !fx->point_lights || !fx->march_pipe;
	if (fx->failed)
		Aeron_LogError(VFX_LOG, "the volume effects' shaders or buffers can't be made; they are off");
	return !fx->failed;
}

void AeronSceneVolumeFx_Release(AeronScene3D* s) {
	AeronSceneVolumeFx* fx = s->volume_fx;
	if (!fx)
		return;
	if (fx->light_pipe)
		Aeron_DestroyComputePipeline(fx->light_pipe);
	if (fx->density_pipe)
		Aeron_DestroyComputePipeline(fx->density_pipe);
	if (fx->shadow_pipe)
		Aeron_DestroyComputePipeline(fx->shadow_pipe);
	if (fx->march_pipe)
		Aeron_DestroyGraphicsPipeline(fx->march_pipe);
	if (fx->composite_pipe)
		Aeron_DestroyGraphicsPipeline(fx->composite_pipe);
	if (fx->vs)
		Aeron_DestroyShader(fx->vs);
	if (fx->march_fs)
		Aeron_DestroyShader(fx->march_fs);
	if (fx->composite_fs)
		Aeron_DestroyShader(fx->composite_fs);
	if (fx->linear)
		Aeron_DestroySampler(fx->linear);
	if (fx->point)
		Aeron_DestroySampler(fx->point);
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
	if (fx->point_lights)
		Aeron_DestroyBuffer(fx->point_lights);
	if (fx->march_rt)
		Aeron_DestroyRenderTarget(fx->march_rt);
	if (fx->layer_rt)
		Aeron_DestroyRenderTarget(fx->layer_rt);
	free(fx);
	s->volume_fx = NULL;
}

/* ---- per view ---- */

/* The march target at the view's size; 0 on failure. */
static int fx_target(AeronSceneVolumeFx* fx, const AeronRectI* viewport) {
	fx->block = (int)lroundf(1.0f / fx->resolution);
	fx->block = fx->block < 1 ? 1 : fx->block > 4 ? 4 : fx->block;
	const int w = (viewport->width + fx->block - 1) / fx->block, h = (viewport->height + fx->block - 1) / fx->block;
	if (fx->march_rt && fx->layer_rt && fx->march_w == w && fx->march_h == h)
		return 1;
	if (fx->march_rt)
		Aeron_DestroyRenderTarget(fx->march_rt);
	if (fx->layer_rt)
		Aeron_DestroyRenderTarget(fx->layer_rt);
	fx->march_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, w, h, "explosion march");
	/* read as a storage texture by what is drawn after the explosions, as the fog volume is */
	fx->layer_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width      = w,
		.height     = h,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
		.debug_name = "explosion layer",
	});
	fx->march_w = w, fx->march_h = h;
	return fx->march_rt != NULL && fx->layer_rt != NULL;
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

static int fx_light_atlas(AeronSceneVolumeFx* fx, int depth) {
	if (fx->light_atlas && fx->light_depth >= depth)
		return 1;
	int d = 128;
	while (d < depth)
		d *= 2;
	if (d > LIGHT_ATLAS_MAX_DEPTH)
		return 0;
	if (fx->light_atlas)
		Aeron_DestroyTexture(fx->light_atlas);
	if (fx->density_atlas)
		Aeron_DestroyTexture(fx->density_atlas);
	if (fx->tau_atlas)
		Aeron_DestroyTexture(fx->tau_atlas);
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
 * The lights are the scene's own, packed as its upload packs them (the
 * merged spot lights it adds for far views stand for these). With more than POINT_LIGHTS_PER_EFFECT,
 * the ones giving the most light at the centre are kept. They are sorted
 * by that light, the brightest first, so the shadow budget
 * (AeronSceneVolumeEffectLighting.shadowed_lights) goes to the first ones.
 * Returns how many. */
static int effect_lights(const AeronScene3D* s, AeronSceneVolumeFx* fx, const AeronSceneVolumeEffectDesc* d,
						 const AeronVolumeEffectAsset* a, const float rot[9], const float centre[3], float radius) {
	if (fx->lighting.point_lights <= 0.0f)
		return 0;
	VolumePointLight* out = &fx->lights[fx->light_count];
	float             score[POINT_LIGHTS_PER_EFFECT];
	int               count = 0;
	const float       n = (float)a->grid, scale = d->scale;
	for (int i = 0; i < s->light_count; ++i) {
		AeronScenePointLightGPU  packed;
		const AeronScenePointLightGPU* l    = &packed;
		const uint32_t                 kind = AeronSceneInternal_PackPointLight(&s->lights[i], &packed);
		if (!(l->position_range[3] < INFINITY) || !(l->position_range[3] > 0.0f))
			continue;
		const float to[3] = { l->position_range[0] - centre[0], l->position_range[1] - centre[1],
							  l->position_range[2] - centre[2] };
		const float dist  = sqrtf(dot3(to, to));
		const float range = 1.0f / sqrtf(l->position_range[3]);
		const float own[3] = { l->position_range[0] - d->position[0], l->position_range[1] - d->position[1],
							   l->position_range[2] - d->position[2] };
		const float peak  = fmaxf(fmaxf(l->color[0], l->color[1]), l->color[2]);
		/* where its light falls under the weak share of the fitted illuminance: farther, it's skipped */
		const float weak = fx->lighting.weak_light > 0.0f
							   ? sqrtf(peak * fx->lighting.point_lights / (fx->lighting.weak_light * fx->lighting.fitted_illuminance))
							   : INFINITY;
		if (dist > radius + fminf(range, weak) + l->half_axis[3] || sqrtf(dot3(own, own)) < OWN_LIGHT_FRACTION * radius)
			continue;
		/* how much light it gives at the centre, to keep the brightest */
		const float near = fmaxf(dist - l->half_axis[3], 0.5f * radius);
		const float e    = peak / (near * near);
		int         slot = count;
		if (count == POINT_LIGHTS_PER_EFFECT) {
			slot = 0;
			for (int k = 1; k < count; ++k)
				if (score[k] < score[slot])
					slot = k;
			if (score[slot] >= e)
				continue;
		} else {
			++count;
		}
		score[slot]        = e;
		VolumePointLight* g = &out[slot];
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
	/* the brightest first (insertion sort: at most POINT_LIGHTS_PER_EFFECT) */
	for (int i = 1; i < count; ++i)
		for (int k = i; k > 0 && score[k] > score[k - 1]; --k) {
			const float            sk = score[k];
			const VolumePointLight lk = out[k];
			score[k] = score[k - 1], out[k] = out[k - 1];
			score[k - 1] = sk, out[k - 1] = lk;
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

static int cmp_draw_far_first(const void* a, const void* b) {
	const float da = ((const VfxDraw*)a)->distance, db = ((const VfxDraw*)b)->distance;
	return da < db ? 1 : da > db ? -1 : 0;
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

int AeronSceneVolumeFx_PrepareFrame(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneVolumeFx* fx = s->volume_fx;
	if (fx) {
		fx->frame_ready = 0, fx->light_count = 0;
		for (int i = 0; i < MAX_EFFECTS; ++i)
			fx->grids[i].ok = 0;
	}
	if (!AeronSceneVolumeFx_Wanted(s))
		return 1;
	if (!fx_create(fx))
		return 1;
	/* The centre camera picks the grids' sizes, as it picks the levels of detail for all views. An explosion gets
	 * a grid when some view can see it. */
	const AeronSceneCamera* cam   = &s->camera;
	const float             tan_h = tanf(cam->h_half_rad);
	const int               views = s->view_count > 0 ? s->view_count : 1;
	float                   view_proj[AERON_MAX_VIEWS][16];
	for (int v = 0; v < views && v < AERON_MAX_VIEWS; ++v)
		AeronSceneInternal_ViewProjection(s, v, view_proj[v]);
	int light_z = 0, shadow_z = 0, grid_count = 0;
	for (int i = 0; i < fx->count; ++i) {
		const AeronSceneVolumeEffectDesc* d = &fx->list[i];
		const AeronVolumeEffectAsset*     a = d->asset;
		int                               f = (int)floorf(d->time);
		if (f < 0 || f >= a->frames || a->frame[f].empty)
			continue;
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
		int seen = 0;
		for (int v = 0; v < views && v < AERON_MAX_VIEWS && !seen; ++v)
			seen = box_visible(view_proj[v], cam->near_z, centre, (const float(*)[3])axes);
		if (!seen)
			continue;
		const float dv[3] = { centre[0] - cam->pos[0], centre[1] - cam->pos[1], centre[2] - cam->pos[2] };
		const float dist  = fmaxf(sqrtf(dot3(dv, dv)), 1e-3f);
		/* the light grid: 64^3 above 12% of the march's width, 32^3 below. 128^3 for close explosions cost
		 * 0.16 ms more for barely visible differences (docs/explosion_volume.md, "The light grid's size"). */
		float extent = 0.0f;
		for (int t = 0; t < 3; ++t)
			extent = fmaxf(extent, (fr->box_max[t] - fr->box_min[t]) * size_m);
		const float fraction = 0.5f * extent * d->scale / (dist * tan_h);
		const int   res      = fraction > 0.12f ? LIGHT_ATLAS_SIZE : 32;
		if (!fx_light_atlas(fx, light_z + res)) {
			Aeron_LogWarn(VFX_LOG, "the light grids' atlas is full; an explosion is skipped");
			continue;
		}
		VfxGrid* gr = &fx->grids[i];
		float*   to_light = gr->to_light;
		mat3_tmul(rot, fx->to_sun, to_light);
		normalize3(to_light);
		/* the light grid's axes in texture coordinates: z along the light's travel */
		float az[3] = { -to_light[2], -to_light[1], -to_light[0] }, ax_[3], ay[3];
		const float ref[3] = { fabsf(az[0]) < 0.9f ? 1.0f : 0.0f, fabsf(az[0]) < 0.9f ? 0.0f : 1.0f, 0.0f };
		cross3(ref, az, ax_);
		normalize3(ax_);
		cross3(az, ax_, ay);
		const float* gaxes[3] = { ax_, ay, az };
		float        half[3], box_centre[3];
		for (int t = 0; t < 3; ++t)
			box_centre[t] = 0.5f * (fr->box_min[t] + fr->box_max[t]);
		for (int g = 0; g < 3; ++g) {
			half[g] = 0.0f;
			for (int t = 0; t < 3; ++t)
				half[g] += fabsf(gaxes[g][t]) * 0.5f * (fr->box_max[t] - fr->box_min[t]);
			half[g] = fmaxf(half[g], 1e-4f);
		}
		const float cell_m = fmaxf(fmaxf(half[0], half[1]), half[2]) * 2.0f * size_m / (float)res;
		const int   LL     = (int)fminf(fmaxf(roundf(log2f(cell_m / a->voxel)), 0.0f), (float)(a->levels - 1));
		int         ru, rw, tu, tw;
		region_of(a, f, &ru, &rw);
		glow_tile_of(a, f, &tu, &tw);
		const int* ls = LL == 0 ? a->fine_size : a->coarse_size;
		VolumeLightJob* job = &gr->job;
		memset(job, 0, sizeof *job);
		for (int t = 0; t < 3; ++t) {
			job->density_min[t] = fr->box_min[t], job->density_max[t] = fr->box_max[t];
			job->centre[t]      = box_centre[t];
			job->half_size[t]   = half[t];
			job->axis_x[t] = ax_[t], job->axis_y[t] = ay[t], job->axis_z[t] = az[t];
			job->atlas_scale[t] = 1.0f / (float)ls[t];
		}
		job->params[0]       = fr->k * fr->density_max * 2.0f * half[2] * size_m / (float)(res - 1);
		job->params[3]       = fr->glow_scale;
		job->level[0]        = (float)a->level_n[LL];
		job->level[1]        = (float)a->level_nb[LL];
		job->level[2]        = (float)(a->level_offset[LL] + ru);
		job->level[3]        = LL == 0 ? 1.0f : 0.0f;
		job->atlas_offset[2] = (float)light_z;
		job->atlas_offset[3] = (float)res;
		job->region[0]       = (float)rw;
		job->region[1]       = (float)tu;
		job->region[2]       = (float)tw;
		if (LL == 0 && a->levels > 1) {
			job->temp_level[0] = (float)a->level_n[1];
			job->temp_level[1] = (float)a->level_nb[1];
			job->temp_level[2] = (float)(a->level_offset[1] - a->level_offset[0]);
			job->temp_level[3] = 1.0f;
		}
		for (int t = 0; t < 3; ++t)
			job->temp_atlas[t] = 1.0f / (float)a->coarse_size[t];
		job->tables[0] = 1.0f / (float)a->tables_h;
		job->tables[1] = (float)(TABLE_ROWS * f);
		job->tables[2] = a->density_top > 0.0f ? fr->density_max / a->density_top : 1.0f;
		/* The point lights and the ambient light, in the asset's units: a light giving the fitted illuminance
		 * lights the smoke as the fitted sun does without shadows, fr->fitted_light per unit of albedo. The
		 * environment's mean radiance L gives as much light as an illuminance of 4 pi L from one direction. */
		const AeronSceneVolumeEffectLighting* lt     = &fx->lighting;
		const float                           radius = d->scale * sqrtf(dot3(box_half_local, box_half_local));
		const int                             nl     = effect_lights(s, fx, d, a, rot, centre, radius);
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
			const float unit       = fr->fitted_light[c] * d->smoke_brightness / lt->fitted_illuminance;
			job->point_scale[c]    = unit * lt->point_lights;
			job->ambient_scale[c]  = ambient ? unit * 4.0f * 3.14159265f * lt->ambient * s->pbr_environment.diffuse_strength : 0.0f;
		}
		job->point_scale[3]   = fr->k * fr->density_max;
		job->ambient_scale[3] = 0.25f * cell_m * cell_m;

		/* the light grid's place in the atlas (the faces of the box on the outer cells' centres); along z in
		 * texels for now, as the atlas may still grow (divided by its depth below) */
		const float scale_atlas[3] = { 1.0f / LIGHT_ATLAS_SIZE, 1.0f / LIGHT_ATLAS_SIZE, 1.0f };
		const float offset[3]      = { 0.0f, 0.0f, (float)light_z };
		float*      rows[3]        = { gr->light_x, gr->light_y, gr->light_z };
		for (int g = 0; g < 3; ++g) {
			float dot_centre = 0.0f;
			for (int t = 0; t < 3; ++t) {
				rows[g][t] = gaxes[g][t] / (2.0f * half[g]) * (float)(res - 1) * scale_atlas[g];
				dot_centre += box_centre[t] * rows[g][t];
			}
			gr->light_origin[g] = scale_atlas[g] * (offset[g] + 0.5f * (float)res) - dot_centre;
		}
		light_z += res;
		gr->ok    = 1;
		gr->asset = a;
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
	/* The passes' jobs, grouped by asset and grid size, one dispatch per group: each dispatch is sized to its
	 * grids, as threads past a grid's size still cost their launch (32 explosions with 32^3 grids in dispatches
	 * sized for 64^3 spent 0.9 ms in the density and light passes). */
	VolumeLightJob                jobs[MAX_EFFECTS];
	const AeronVolumeEffectAsset* group[MAX_EFFECTS];
	int                           group_res[MAX_EFFECTS], group_first[MAX_EFFECTS + 1], groups = 0, job_count = 0;
	for (int i = 0; i < fx->count; ++i) {
		if (!fx->grids[i].ok)
			continue;
		const int res  = (int)fx->grids[i].job.atlas_offset[3];
		int       seen = 0;
		for (int g = 0; g < groups; ++g)
			seen |= group[g] == fx->grids[i].asset && group_res[g] == res;
		if (seen)
			continue;
		group[groups]       = fx->grids[i].asset;
		group_res[groups]   = res;
		group_first[groups] = job_count;
		for (int k = i; k < fx->count; ++k)
			if (fx->grids[k].ok && fx->grids[k].asset == group[groups] && (int)fx->grids[k].job.atlas_offset[3] == res)
				jobs[job_count++] = fx->grids[k].job;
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
	/* the density at the grids' cells, then the grids */
	AeronComputeTextureBinding density_write[2] = { { fx->density_atlas, 0, 0, 0 }, { fx->tau_atlas, 0, 0, 0 } };
	AeronComputePass*          dp               = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd, .write_textures = density_write, .write_texture_count = 2, .debug_label = "Explosion light grids' density" });
	if (!dp)
		return 0;
	Aeron_BindComputePipeline(dp, fx->density_pipe);
	for (int g = 0; g < groups; ++g) {
		const AeronVolumeEffectAsset* a     = group[g];
		const int                     count = group_first[g + 1] - group_first[g];
		VolumeDensityUniforms du = { .index_scale = { 1.0f / a->index_size[0], 1.0f / a->index_size[1], 1.0f / a->index_size[2], 0.0f },
									 .jobs        = { (float)group_first[g], (float)count, 0.0f, 0.0f } };
		Aeron_BindComputeTextureSampler(dp, 0, a->coarse, fx->linear);
		Aeron_BindComputeTextureSampler(dp, 1, a->fine, fx->linear);
		Aeron_BindComputeTextureSampler(dp, 2, a->index, fx->point);
		Aeron_BindComputeStorageBuffer(dp, 0, fx->jobs);
		Aeron_BindComputeUniformData(dp, 0, &du, sizeof du);
		Aeron_DispatchCompute(dp, (uint32_t)group_res[g], (uint32_t)group_res[g], (uint32_t)count);
	}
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
		const int                     count = group_first[g + 1] - group_first[g];
		VolumeLightUniforms lu = { .index_scale = { 1.0f / a->index_size[0], 1.0f / a->index_size[1], 1.0f / a->index_size[2], 0.0f },
								   .glow        = { (float)a->glow_size, 1.0f / a->glow_size3[0], 1.0f / a->glow_size3[2], (float)GLOW_TALL },
								   .jobs        = { (float)group_first[g], (float)count, (float)group_res[g], 0.0f },
								   .shadow_scale = { 1.0f / SHADOW_ATLAS_SIZE, 1.0f / SHADOW_ATLAS_SIZE, 1.0f / (float)fx->shadow_depth, 0.0f },
								   .density_scale = { 1.0f / LIGHT_ATLAS_SIZE, 1.0f / LIGHT_ATLAS_SIZE, 1.0f / (float)fx->light_depth, 0.0f } };
		Aeron_BindComputeTextureSampler(cp, 0, a->coarse, fx->linear);
		Aeron_BindComputeTextureSampler(cp, 1, a->index, fx->point);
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
	/* a march pixel's width per unit of view depth */
	const float march_px = 2.0f * tan_h * (float)fx->block / (float)cam->viewport.width;

	for (int i = 0; i < fx->count; ++i) {
		const AeronSceneVolumeEffectDesc* d = &fx->list[i];
		const AeronVolumeEffectAsset*     a = d->asset;
		int                               f = (int)floorf(d->time);
		if (f < 0 || f >= a->frames || a->frame[f].empty)
			continue;
		const VfxGrid* gr = &fx->grids[i];
		if (!gr->ok || fx->draw_count >= MAX_EFFECTS)
			continue;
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
		dr->asset         = a;
		dr->distance      = dist;
		/* the level: one step per march pixel's width at the explosion's centre, at least one voxel */
		const float pixel_m = dist * march_px / d->scale; /* in simulation metres */
		const float lod     = fminf(fmaxf(0.0f, log2f(pixel_m / a->voxel)), (float)(a->levels - 1));
		const int   L       = (int)fminf(fmaxf(roundf(lod), 0.0f), (float)(a->levels - 1));
		int         ru, rw;
		region_of(a, f, &ru, &rw);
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
			u->light_scale[t] = fx->sun_color[t] * d->smoke_brightness;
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
		u->level[2]      = (float)(a->level_offset[L] + ru);
		u->level[3]      = BRICK * a->voxel * (float)(a->grid / a->level_n[L]);
		const int* ms    = L == 0 ? a->fine_size : a->coarse_size;
		for (int t = 0; t < 3; ++t) {
			u->atlas[t]       = 1.0f / (float)ms[t];
			u->flame_atlas[t] = 1.0f / (float)a->flames_size[t];
			u->temp_atlas[t]  = 1.0f / (float)a->coarse_size[t];
			u->index_scale[t] = 1.0f / (float)a->index_size[t];
		}
		u->index_scale[3] = (float)rw;
		u->thin[0]        = 0.4f;
		u->thin[2]        = 1.0f;
		u->thin[3]        = a->density_top > 0.0f ? fr->density_max / a->density_top : 1.0f;
		u->tables[0]      = 1.0f / (float)a->tables_h;
		u->tables[1]      = (float)(TABLE_ROWS * f);
		u->tables[2]      = 1.0f / (float)a->lut_h;
		u->tables[3]      = (float)(LUT_COS * f);
		if (L == 0 && a->levels > 1) {
			u->temp_level[0] = (float)a->level_n[1];
			u->temp_level[1] = (float)a->level_nb[1];
			u->temp_level[2] = (float)(a->level_offset[1] - a->level_offset[0]);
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
	qsort(fx->draws, (size_t)fx->draw_count, sizeof fx->draws[0], cmp_draw_far_first);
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

AeronTexture* AeronSceneVolumeFx_Layer(const AeronScene3D* s) {
	const AeronSceneVolumeFx* fx = s->volume_fx;
	if (fx && fx->marched && fx->layer_rt)
		return Aeron_RenderTargetGetTexture(fx->layer_rt);
	if (!s_layer_placeholder) {
		Aeron_AddRenderShutdownHook(layer_placeholder_release);
		s_layer_placeholder = Aeron_CreateTexture(&(AeronTextureDesc) {
			.width      = 1,
			.height     = 1,
			.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			.usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ |
						  AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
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
	if (!fx || !fx->marched || !fx->layer_rt)
		return;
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

/* The march of the view's explosions, the farthest first, after the depth
 * prepass and before the forward pass. */
int AeronSceneVolumeFx_March(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneVolumeFx* fx = s->volume_fx;
	if (!AeronSceneVolumeFx_Drawn(s))
		return 1;
	AeronTexture* depth = Aeron_DepthTargetGetTexture(s->depth_rt);
	if (!depth)
		return 1;
	AeronRenderTarget* layer = fx->layer_rt;
	AeronRenderPass*   pass  = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
		.color_target              = fx->march_rt,
		.extra_color_target_count  = 1,
		.extra_color_targets       = &layer,
		.viewport         = { 0, 0, fx->march_w, fx->march_h },
		.clear_color      = 1,
		.clear_color_rgba = { 0.0f, 0.0f, 0.0f, 0.0f },
		.command_buffer   = cmd,
		.debug_label      = "Explosions",
	});
	if (!pass)
		return 0;
	Aeron_BindGraphicsPipeline(pass, fx->march_pipe);
	int lo[2] = { fx->march_w, fx->march_h }, hi[2] = { 0, 0 };
	for (int i = 0; i < fx->draw_count; ++i) {
		const VfxDraw*                dr = &fx->draws[i];
		const AeronVolumeEffectAsset* a  = dr->asset;
		const int                     L0 = dr->u.temp_level[3] > 0.5f;
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, a->coarse, fx->linear);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 1, a->flames, fx->linear);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 2, a->index, fx->point);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 3, a->flame_index, fx->point);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 4, fx->light_atlas, fx->linear);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 5, a->tables, fx->linear);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 6, a->lut, fx->linear);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 7, a->fine, fx->linear);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 8, depth, fx->point);
		AeronSceneFogVolume_Bind(s, pass, AERON_SHADER_STAGE_FRAGMENT);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &dr->u, sizeof dr->u);
		/* the asset's colour treatment */
		VolumeTreatmentUniforms tu;
		memset(&tu, 0, sizeof tu);
		tu.weights[3] = 1.0f;
		if (a->has_treatment) {
			memcpy(tu.grade_x, a->grade_x, sizeof tu.grade_x);
			memcpy(tu.grade_y, a->grade_y, sizeof tu.grade_y);
			memcpy(tu.sat_lum, a->sat_lum, sizeof tu.sat_lum);
			memcpy(tu.sat_x, a->sat_x, sizeof tu.sat_x);
			memcpy(tu.sat_k, a->sat_k, sizeof tu.sat_k);
			tu.weights[0] = a->weights[0], tu.weights[1] = a->weights[1], tu.weights[2] = a->weights[2];
			tu.weights[3] = a->exposure;
			tu.counts[0] = (float)a->grade_count, tu.counts[1] = (float)a->band_count, tu.counts[2] = (float)a->band_points;
			tu.counts[3] = 1.0f;
		}
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 1, &tu, sizeof tu);
		Aeron_SetScissor(pass, &dr->rect);
		AeronSceneFullscreen_Draw(pass, NULL);
		(void)L0;
		lo[0] = dr->rect.x < lo[0] ? dr->rect.x : lo[0];
		lo[1] = dr->rect.y < lo[1] ? dr->rect.y : lo[1];
		hi[0] = dr->rect.x + dr->rect.width > hi[0] ? dr->rect.x + dr->rect.width : hi[0];
		hi[1] = dr->rect.y + dr->rect.height > hi[1] ? dr->rect.y + dr->rect.height : hi[1];
	}
	Aeron_EndRenderPass(pass);
	/* the composite's scissor: the explosions' rectangles, in the viewport's pixels */
	const AeronRectI* vp = &s->camera.viewport;
	int               x0 = vp->x + lo[0] * fx->block, y0 = vp->y + lo[1] * fx->block;
	int               x1 = vp->x + hi[0] * fx->block, y1 = vp->y + hi[1] * fx->block;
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
	/* the viewport's uv to the march target's (it is rounded up to whole blocks) */
	u.uv_scale[0] = (float)s->camera.viewport.width / (float)(fx->march_w * fx->block);
	u.uv_scale[1] = (float)s->camera.viewport.height / (float)(fx->march_h * fx->block);
	Aeron_GpuDebugPush(cmd, "Explosions composite");
	Aeron_BindGraphicsPipeline(pass, fx->composite_pipe);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->march_rt), fx->linear);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &u, sizeof u);
	Aeron_SetScissor(pass, &fx->composite_rect);
	AeronSceneFullscreen_Draw(pass, NULL);
	Aeron_SetScissor(pass, &s->camera.viewport);
	Aeron_GpuDebugPop(cmd);
}
