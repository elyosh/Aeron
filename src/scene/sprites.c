/*
 * Effect sprites (aeron/scene/sprites.h): six-way sprites, explosions drawn
 * as lit pictures of a six-way flipbook (aeron/scene/sixway_flipbook.h), and
 * flat sprites, unlit pictures of a flat flipbook.
 *
 * For each view:
 *   - Prepare picks the view's sprites (at most MAX_SPRITES, the largest on
 *     screen) and the two frames that each one blends. A looping sprite
 *     wraps its time first (picture_at). Over the step where it wraps, it
 *     cross-fades its last frame into its first, without flow. With the
 *     loop's blend, it fades toward a second moment instead, which needs
 *     two more frames.
 *   - AeronSceneSpritesFx_Draw makes one light list for each group of
 *     sprites, then fills the light grid of each lit sprite from its group's
 *     list in a compute pass (scene_sixway_light.comp). A grid has 16 cells
 *     along each axis for a sprite that is large on screen, 8 for a smaller
 *     one, and 1 (at its centre) for a sprite a few pixels wide. All grids
 *     are packed into one texture.
 *   - It then draws the sprites after the depth prepass into an image and
 *     the explosion layer, both at the viewport's size
 *     (scene_sixway.vert/.frag). Each sprite is drawn as the cells of frame
 *     A's step (NAME_cells.bin) where either frame has something. A sprite
 *     whose frames aren't one step apart (in a loop's wrap or blend) is
 *     drawn as one rectangle around the cells of their steps. A sprite that
 *     fades toward a second moment uses its own shader,
 *     scene_sixway_loop.frag, so that the other sprites don't pay for it.
 *   - The nearest sprites whose pictures' texels each cover at least two
 *     render pixels across are drawn first, into an image and a layer at
 *     half the viewport's size. They show no more detail than their texels
 *     hold, so they cost a quarter of the pixels. Their layer is scaled up
 *     into the full-size one (scene_sixway_upsample.frag) before the other
 *     sprites go under them; their image stays at half size, and the
 *     composite blends it over the full-size image of the others
 *     (scene_sprites_composite.frag).
 *   - When the view also draws volume effects, the volumes' smoke in front
 *     of a sprite hides it, and the sprites' layer is merged with the
 *     volumes' layer (scene_sprites_layer_merge.frag), so that what is drawn
 *     later reads both.
 *   - Composite blends the image over the scene
 *     (scene_volume_composite.frag).
 * Sprites that have corners on the previous frame write their motion in the
 * prepass (scene_sixway_vel.vert/.frag).
 *
 * Flat sprites (AeronScene_AddFlatSprite) are in the same list, and drawn into
 * the same off-screen buffer. Each is drawn as one rectangle
 * with its own shaders (scene_flat_sprite.vert/.frag), from the pool's flat
 * array, between the six-way sprites in the order of the list. They get no
 * light grid. Their motion uses scene_flat_sprite_vel.frag.
 */

#include "flipbook_pool_internal.h"

#include "light_list.h"

#include "aeron/log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPRITES_LOG "aeron.sprites"
/* the sprites a view draws, and the frame's list of sprites for every view */
#define MAX_SPRITES AERON_SCENE_MAX_SPRITES
#define MAX_LISTED (AERON_SCENE_MAX_SPRITES * AERON_MAX_VIEWS)
/* A sprite's own explosion doesn't light its smoke, because the fire's glow already does, as for the volume
 * effects. Without AeronSceneSixwaySpriteDesc.own_light, a light closer to the sprite's centre than this
 * fraction of its half width counts as the explosion's own. */
#define OWN_LIGHT_FRACTION 1e-3f
/* A flat sprite fades, as a card does, where the scene is within this share of its width around its plane: what's in
 * front of the plane hides it, as it hides a billboard, with a short soft edge. */
#define FLAT_SLAB_SHARE 0.05f
/* The nearest sprites whose pictures' texels each cover at least COARSE_TEXEL_PX render pixels across are drawn at
 * half resolution, then scaled up before the others go under them. */
#define COARSE_TEXEL_PX 2.0f

/* ---- the GPU blocks (the shaders' cbuffers) ---- */

typedef struct SixwayVS {
	float view_proj[16];
	float corners[4][4];
	/* x the frame step's first rectangle in the cells, y a cell's share of the picture's width, z 1 to draw
	 * `bounds` instead of the cells */
	float cells[4];
	float axis_right[4], axis_up[4], axis_toward[4];
	float environment_basis[3][4];
	float ambient[4];
	/* the rectangle drawn instead of the cells, from 0 to 1 across the picture: x0, y0, x1, y1 */
	float bounds[4];
} SixwayVS;

typedef struct SixwaySpriteFS {
	float            frame_a[4], frame_a_box[4], frame_b[4], frame_b_box[4], flow[4], flow_box[4], timing[4], scales[4];
	float            axis_right[4], axis_up[4], axis_toward[4];
	float            sun[6][4];
	float            lights[4], camera[4], forward[4], viewport[4];
	float            treatment_weights[4], treatment_range[4], treatment_on[4];
	float            fire_a[4], fire_a_box[4], fire_b[4], fire_b_box[4];
	float            grid_centre[4], light_grid[4], grid_scale[4];
	/* the look (AeronSceneSixwaySpriteLook):
	 *   smoke_tint: rgb the smoke's tint, a the opacity;
	 *   fire_tint: rgb the fire's tint times its brightness;
	 *   fire_ramp: x the number of stops, y 1 / the brightest fire;
	 *   fire_ramp_stops: rgb each stop's colour, a its place */
	float smoke_tint[4], fire_tint[4], fire_ramp[4], fire_ramp_stops[AERON_SIXWAY_FIRE_RAMP_MAX][4];
	AeronSceneFogGPU fog;
} SixwaySpriteFS;

/* scene_sixway_loop.frag's second block: the second moment, frames C and D, their fire and C's flow; blend x
 * how far from C toward D, y how much of it shows */
typedef struct SixwayBlendFS {
	float frame_c[4], frame_c_box[4], frame_d[4], frame_d_box[4], fire_c[4], fire_c_box[4], fire_d[4],
		fire_d_box[4];
	float flow_c[4], flow_c_box[4], blend[4];
} SixwayBlendFS;

/* each block fits in one uniform push */
typedef char SixwaySpriteFSFits[sizeof(SixwaySpriteFS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];
typedef char SixwayBlendFSFits[sizeof(SixwayBlendFS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];

/* scene_sixway_light.comp's job: a sprite's light grid and its light list (light_list.h) */
typedef struct SixwayLightJob {
	float                 centre[4], right[4], up[4], toward[4];
	float                 counts[4];
	uint32_t              indices[AERON_SCENE_LIGHT_LIST_MAX];
	AeronSceneFarLightGPU far[AERON_SCENE_LIGHT_LIST_FAR_MAX];
	/* xyz: the grid's first texel in the texture; w: its number of cells along each axis */
	float                 slot[4];
} SixwayLightJob;

/* The light grids (scene_sixway_light.hlsli). A cell is GRID_TEXELS texels, so a grid of n cells along each
 * axis is n * GRID_TEXELS x n x n texels. The texture is made of BLOCKS_X x BLOCKS_Y x BLOCKS_Z blocks, each
 * the size of a grid of GRID cells. A block holds one grid of GRID cells, or 8 grids of GRID / 2 cells, or
 * GRID^3 grids of one cell. A sprite at least GRID_FULL_PX wide on screen gets a grid of GRID cells, one at
 * least GRID_HALF_PX wide gets GRID / 2 cells, and a smaller one gets one cell. */
#define GRID 16
#define GRID_TEXELS 5
#define BLOCKS_X 4
#define BLOCKS_Y 4
#define BLOCKS_Z 8
#define BLOCKS (BLOCKS_X * BLOCKS_Y * BLOCKS_Z)
#define GRID_FULL_PX 128
#define GRID_HALF_PX 16

typedef struct SixwayVelVS {
	float view_proj[16], unjittered_view_proj[16], prev_view_proj[16];
	float params[4];
	float corners[4][4], prev_corners[4][4];
} SixwayVelVS;


/* scene_flat_sprite.vert's block */
typedef struct FlatSpriteVS {
	float view_proj[16];
	float corners[4][4];
} FlatSpriteVS;

/* scene_flat_sprite.hlsli's block, for scene_flat_sprite.frag and scene_flat_sprite_vel.frag:
 *   crop: the picture's first texel and layer in the flat array, w its page's levels; box: zw its size;
 *   color: rgb the colour times the opacity and the scene's image radiance, a the opacity;
 *   pages: x 1 / the flat array's size, y half the soft edge's depth (FLAT_SLAB_SHARE) */
typedef struct FlatSpriteFS {
	float            crop[4], box[4], color[4], camera[4], forward[4], viewport[4], pages[4];
	AeronSceneFogGPU fog;
} FlatSpriteFS;

typedef char FlatSpriteFSFits[sizeof(FlatSpriteFS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];

/* scene_volume_composite.frag's block */
typedef struct SixwayCompositeUniforms {
	float uv_scale[4];
} SixwayCompositeUniforms;

/* A sprite of the frame, and for the view being rendered its frames and axes. */
typedef struct SpriteDraw {
	AeronSceneSixwaySpriteDesc desc;
	float                      prev_corners[4][3];
	int                        has_prev;
	/* this view: whether it's drawn, the moment it shows, and for a loop's blend, the moment one loop earlier
	 * and how much of it shows (0: none) */
	int       shown;
	SixMoment now, earlier;
	float     blend;
	/* its axes, centre and half width */
	float right[3], up[3], toward[3], centre[3], half_width;
	/* its light grid's first texel along z, or -1 without one */
	int grid;
	/* its rectangle on screen in the viewport's pixels, and its whole area and largest side in pixels,
	   including the parts off screen */
	int   rect[4];
	float area, width_px;
	/* its look, if it has one */
	AeronSceneSixwaySpriteLook look;
	int                        has_look;
	/* A flat sprite (AeronScene_AddFlatSprite): desc.asset is NULL, and desc holds its corners and views. Its
	 * pool, its picture in the pool's frames, and its colour as given. */
	int                      flat;
	const AeronFlipbookPool* flat_pool;
	int                      flat_frame;
	float                    flat_color[4];
} SpriteDraw;

typedef struct AeronSceneSpritesFx {
	SpriteDraw list[MAX_LISTED];
	int     count;
	/* GPU objects, made at the first frame with sprites; `failed` turns the sprites off for good */
	int                    tried, failed;
	AeronShader *          vs, *fs, *vel_vs, *vel_fs, *quad_vs, *composite_fs;
	AeronGraphicsPipeline *pipe, *vel_pipe, *temporal_vel_pipe, *composite_pipe;
	/* for the sprites that fade toward a second moment */
	AeronShader*           loop_fs;
	AeronGraphicsPipeline* loop_pipe;
	/* for the flat sprites */
	AeronShader *          flat_vs, *flat_fs, *flat_vel_fs;
	AeronGraphicsPipeline *flat_pipe, *flat_vel_pipe, *flat_temporal_vel_pipe;
	/* the light grids: their pass, the texture and the jobs */
	AeronComputePipeline* light_pipe;
	AeronTexture*         grids;
	AeronBuffer*          jobs;
	/* the jobs: those with grids of GRID cells first, then GRID / 2, then 1. job_sizes counts each kind. */
	SixwayLightJob        job_list[MAX_SPRITES];
	int                   job_count, job_sizes[3];
	/* the light list of each group of the view's sprites, kept by its first sprite */
	SixwayLightJob         group_list[MAX_SPRITES];
	int                    group_lit[MAX_SPRITES];
	/* for merging the sprites' layer with the volume effects' layer */
	AeronShader*           merge_fs;
	AeronGraphicsPipeline* merge_pipe;
	AeronRenderTarget*     merged_rt;
	int                    merged;
	AeronTextureFormat     composite_format;
	AeronSampleCount       composite_samples;
	AeronSampler *         linear, *point;
	AeronRenderTarget *    color_rt, *layer_rt;
	int                    w, h;
	/* the magnified sprites at half resolution (coarse_w x coarse_h), and their scale-up into color_rt and
	 * layer_rt (scene_sixway_upsample.frag) */
	AeronRenderTarget *    coarse_color_rt, *coarse_layer_rt;
	int                    coarse_w, coarse_h;
	AeronShader*           upsample_fs;
	AeronGraphicsPipeline* upsample_pipe;
	/* the composite of both images (scene_sprites_composite.frag), and the half-resolution sprites of the view */
	AeronShader*           two_composite_fs;
	AeronGraphicsPipeline* two_composite_pipe;
	int                    coarse_drawn;
	/* this view's blocks of each sprite, in the order drawn, the same in every pass; sprite_blend only for
	 * those that fade toward a second moment */
	SixwayVS       sprite_vs[MAX_SPRITES];
	SixwaySpriteFS sprite_fs[MAX_SPRITES];
	SixwayBlendFS  sprite_blend[MAX_SPRITES];
	/* a flat sprite's blocks, in its place in the order drawn */
	FlatSpriteVS flat_vs_blocks[MAX_SPRITES];
	FlatSpriteFS flat_fs_blocks[MAX_SPRITES];
	/* the view being rendered: sprites to draw, drawn into color_rt and layer_rt, and the composite's scissor */
	int        shown, drawn;
	AeronRectI rect;
} AeronSceneSpritesFx;

/* ---- the sprites' look ---- */

void AeronSceneSixwaySpriteLook_Default(AeronSceneSixwaySpriteLook* look) {
	if (!look)
		return;
	memset(look, 0, sizeof *look);
	for (int c = 0; c < 3; ++c)
		look->smoke_tint[c] = look->fire_tint[c] = 1.0f;
	look->fire_brightness = look->opacity = 1.0f;
}

/* ---- the frame's list ---- */

static AeronSceneSpritesFx* fx_of(AeronScene3D* s) {
	if (!s->sprites_fx)
		s->sprites_fx = calloc(1, sizeof *s->sprites_fx);
	return s->sprites_fx;
}

void AeronSceneSpritesFx_Begin(AeronScene3D* s) {
	if (s->sprites_fx)
		s->sprites_fx->count = 0;
}

int AeronScene_AddSixwaySprite(AeronScene3D* s, const AeronSceneSixwaySpriteDesc* desc) {
	AeronSceneSpritesFx* fx = s ? fx_of(s) : NULL;
	if (!fx || !desc || !desc->asset || !isfinite(desc->time) || isnan(desc->loop.from) ||
		isnan(desc->loop.to) || isnan(desc->loop.blend) || fx->count >= MAX_LISTED)
		return 0;
	for (int c = 0; c < 4; ++c)
		for (int t = 0; t < 3; ++t)
			if (!isfinite(desc->corners[c][t]))
				return 0;
	SpriteDraw* d = &fx->list[fx->count++];
	memset(d, 0, sizeof *d);
	d->desc = *desc;
	d->has_prev = desc->prev_corners != NULL;
	memcpy(d->prev_corners, desc->prev_corners ? desc->prev_corners : desc->corners, sizeof d->prev_corners);
	d->desc.prev_corners = NULL;
	d->desc.look         = NULL;
	if (desc->look) {
		d->look     = *desc->look;
		d->has_look = 1;
		if (d->look.fire_ramp_count > AERON_SIXWAY_FIRE_RAMP_MAX)
			d->look.fire_ramp_count = AERON_SIXWAY_FIRE_RAMP_MAX;
		/* to mirror the sprite, swap its left and right corners; its axes, and so its lighting, flip with
		 * them */
		if (d->look.mirror) {
			float (*c[2])[3] = { d->desc.corners, d->prev_corners };
			for (int k = 0; k < 2; ++k)
				for (int t = 0; t < 3; ++t) {
					float x    = c[k][0][t];
					c[k][0][t] = c[k][1][t], c[k][1][t] = x;
					x          = c[k][2][t];
					c[k][2][t] = c[k][3][t], c[k][3][t] = x;
				}
		}
	}
	return 1;
}

/* ---- GPU objects ---- */

/* the nearest first: each sprite goes under what is drawn (premultiplied colour and opacity) */
static const AeronBlendStateDesc UNDER = { .enabled   = 1,
										   .src_color = AERON_BLEND_ONE_MINUS_DST_ALPHA,
										   .dst_color = AERON_BLEND_ONE,
										   .color_op  = AERON_BLEND_OP_ADD,
										   .src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
										   .dst_alpha = AERON_BLEND_ONE,
										   .alpha_op  = AERON_BLEND_OP_ADD };

/* The prepass's velocity pipeline with fragment shader `fs`: `targets` 2 (normal, velocity) or 3 (and the temporal
 * depth), as the billboards'. */
static AeronGraphicsPipeline* velocity_pipeline(AeronSceneSpritesFx* fx, AeronShader* fs, int targets) {
	AeronColorTargetStateDesc cts[3]     = { 0 };
	cts[0].format                        = AERON_TEXTURE_FORMAT_R16G16_SNORM;
	cts[0].blend.color_write_mask_enable = 1;
	cts[0].blend.color_write_mask        = 0x0;
	cts[1].format                        = AERON_TEXTURE_FORMAT_R16G16_FLOAT;
	cts[2].format                        = AERON_TEXTURE_FORMAT_R32_FLOAT;
	cts[2].blend.color_write_mask_enable = 1;
	cts[2].blend.color_write_mask        = 0x0;
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader      = fx->vel_vs,
		.fragment_shader    = fs,
		.primitive_type     = AERON_PRIMITIVE_TRIANGLES,
		.cull_mode          = AERON_CULL_NONE,
		.depth_format       = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.depth              = { .depth_test = 1, .depth_write = 0, .compare = AERON_COMPARE_GREATER_EQUAL },
		.color_target_count = (uint32_t)targets,
		.color_targets      = cts,
		.sample_count       = AERON_SAMPLE_COUNT_1,
	});
}

static int fx_create(AeronSceneSpritesFx* fx) {
	if (fx->tried)
		return !fx->failed;
	fx->tried = 1;
	/* the environment; the sprite's block; the asset's cells */
	fx->vs    = AeronSceneInternal_CompileShader("scene_sixway.vert", AERON_SHADER_STAGE_VERTEX, 1, 1, 1);
	/* samplers: the five maps, the scene's depth, the colour treatment's two tables and the light grids;
	 * uniforms: the sprite's block; storage: the fog volume and the volume effects' layer */
	fx->fs =
		AeronSceneInternal_CompileFogShader("scene_sixway.frag", AERON_SHADER_STAGE_FRAGMENT, 9, 1, 0, 2);
	/* for the sprites that fade toward a second moment: one more uniform block, with that moment */
	fx->loop_fs = AeronSceneInternal_CompileFogShader("scene_sixway_loop.frag", AERON_SHADER_STAGE_FRAGMENT,
													  9, 2, 0, 2);
	/* storage: the sprites' layer and the volume effects' layer; uniforms: the volumes' block size */
	fx->merge_fs   = AeronSceneInternal_CompileFogShader("scene_sprites_layer_merge.frag",
														 AERON_SHADER_STAGE_FRAGMENT, 0, 1, 0, 2);
	/* samplers: the half-resolution image and layer; uniforms: their size */
	/* samplers: the half-resolution layer; uniforms: its size */
	fx->upsample_fs = AeronSceneInternal_CompileShader("scene_sixway_upsample.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	/* samplers: the full-resolution image and the half-resolution one */
	fx->two_composite_fs =
		AeronSceneInternal_CompileShader("scene_sprites_composite.frag", AERON_SHADER_STAGE_FRAGMENT, 2, 0, 0);
	fx->light_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                            = "scene_sixway_light.comp",
		.readonly_storage_buffer_count   = 2,
		.readwrite_storage_texture_count = 1,
		.uniform_buffer_count            = 1,
		.thread_count_x                  = 4,
		.thread_count_y                  = 4,
		.thread_count_z                  = 4,
	});
	fx->grids      = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width      = GRID * GRID_TEXELS * BLOCKS_X,
		.height     = GRID * BLOCKS_Y,
		.depth      = GRID * BLOCKS_Z,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
		.debug_name = "six-way light grids",
	});
	fx->jobs = Aeron_CreateBuffer(&(AeronBufferDesc) { .size       = sizeof fx->job_list,
													   .usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
													   .debug_name = "six-way light jobs" });
	fx->vel_vs       = AeronSceneInternal_CompileShader("scene_sixway_vel.vert", AERON_SHADER_STAGE_VERTEX, 0, 1, 0);
	fx->vel_fs       = AeronSceneInternal_CompileShader("scene_sixway_vel.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	/* the flat sprites: samplers: the flat array and the scene's depth; storage textures: the fog volume and the
	 * volume effects' layer */
	fx->flat_vs = AeronSceneInternal_CompileShader("scene_flat_sprite.vert", AERON_SHADER_STAGE_VERTEX, 0, 1, 0);
	fx->flat_fs =
		AeronSceneInternal_CompileFogShader("scene_flat_sprite.frag", AERON_SHADER_STAGE_FRAGMENT, 2, 1, 0, 2);
	fx->flat_vel_fs =
		AeronSceneInternal_CompileShader("scene_flat_sprite_vel.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	fx->quad_vs      = AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert", AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	fx->composite_fs = AeronSceneInternal_CompileShader("scene_volume_composite.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	fx->linear       = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
																 .mag_filter = AERON_FILTER_LINEAR,
																 .mip_filter = AERON_FILTER_LINEAR,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .max_lod    = 1000.0f });
	fx->point        = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_NEAREST,
																 .mag_filter = AERON_FILTER_NEAREST,
																 .mip_filter = AERON_FILTER_NEAREST,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	if (fx->vs && fx->fs && fx->loop_fs) {
		/* the image "under"; the layer: the nearest start and the farthest end with MAX, the opacity "under" */
		const AeronColorTargetStateDesc targets[2] = {
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, UNDER },
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			  { .enabled   = 1,
				.src_color = AERON_BLEND_ONE,
				.dst_color = AERON_BLEND_ONE,
				.color_op  = AERON_BLEND_OP_MAX,
				.src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
				.dst_alpha = AERON_BLEND_ONE,
				.alpha_op  = AERON_BLEND_OP_ADD } },
		};
		fx->pipe = Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader      = fx->vs,
			.fragment_shader    = fx->fs,
			.primitive_type     = AERON_PRIMITIVE_TRIANGLES,
			.cull_mode          = AERON_CULL_NONE,
			.color_target_count = 2,
			.color_targets      = targets,
			.sample_count       = AERON_SAMPLE_COUNT_1,
		});
		fx->loop_pipe = Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader      = fx->vs,
			.fragment_shader    = fx->loop_fs,
			.primitive_type     = AERON_PRIMITIVE_TRIANGLES,
			.cull_mode          = AERON_CULL_NONE,
			.color_target_count = 2,
			.color_targets      = targets,
			.sample_count       = AERON_SAMPLE_COUNT_1,
		});
		if (fx->flat_vs && fx->flat_fs)
			fx->flat_pipe = Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
				.vertex_shader      = fx->flat_vs,
				.fragment_shader    = fx->flat_fs,
				.primitive_type     = AERON_PRIMITIVE_TRIANGLES,
				.cull_mode          = AERON_CULL_NONE,
				.color_target_count = 2,
				.color_targets      = targets,
				.sample_count       = AERON_SAMPLE_COUNT_1,
			});
	}
	if (fx->vel_vs && fx->vel_fs) {
		fx->vel_pipe          = velocity_pipeline(fx, fx->vel_fs, 2);
		fx->temporal_vel_pipe = velocity_pipeline(fx, fx->vel_fs, 3);
	}
	if (fx->vel_vs && fx->flat_vel_fs) {
		fx->flat_vel_pipe          = velocity_pipeline(fx, fx->flat_vel_fs, 2);
		fx->flat_temporal_vel_pipe = velocity_pipeline(fx, fx->flat_vel_fs, 3);
	}
	if (fx->quad_vs && fx->upsample_fs) {
		/* the layer written as it is into the cleared layer, before any sprite; the image isn't written */
		const AeronColorTargetStateDesc up[2] = {
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, { .color_write_mask_enable = 1, .color_write_mask = 0x0 } },
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, AeronSceneInternal_BlendOpaque() },
		};
		fx->upsample_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader      = fx->quad_vs,
			.fragment_shader    = fx->upsample_fs,
			.color_target_count = 2,
			.color_targets      = up,
			.sample_count       = AERON_SAMPLE_COUNT_1,
		});
	}
	if (fx->quad_vs && fx->merge_fs)
		fx->merge_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader   = fx->quad_vs,
			.fragment_shader = fx->merge_fs,
			.color_format    = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			.blend           = AeronSceneInternal_BlendOpaque(),
			.sample_count    = AERON_SAMPLE_COUNT_1,
		});
	fx->failed = !fx->pipe || !fx->loop_pipe || !fx->flat_pipe || !fx->light_pipe || !fx->grids || !fx->jobs ||
				 !fx->quad_vs || !fx->composite_fs || !fx->linear || !fx->point || !fx->merge_pipe;
	if (fx->failed)
		Aeron_LogError(SPRITES_LOG, "the sprites' shaders can't be made; they are off");
	return !fx->failed;
}

/* Makes the image, the layer and the merged layer at the viewport's size. */
static int fx_targets(AeronSceneSpritesFx* fx, int w, int h) {
	if (fx->color_rt && fx->layer_rt && fx->merged_rt && fx->coarse_color_rt && fx->coarse_layer_rt && fx->w == w &&
		fx->h == h)
		return 1;
	AeronRenderTarget* old[] = { fx->color_rt, fx->layer_rt, fx->merged_rt, fx->coarse_color_rt, fx->coarse_layer_rt };
	for (size_t i = 0; i < sizeof old / sizeof old[0]; ++i)
		if (old[i])
			Aeron_DestroyRenderTarget(old[i]);
	fx->color_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, w, h, "six-way sprites");
	/* read as a storage texture by what is drawn after the explosions, as the volume effects' layer */
	fx->layer_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width      = w,
		.height     = h,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
		.debug_name = "six-way explosion layer",
	});
	fx->merged_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width      = w,
		.height     = h,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
		.debug_name = "six-way and volume explosion layer",
	});
	fx->coarse_w = (w + 1) / 2, fx->coarse_h = (h + 1) / 2;
	fx->coarse_color_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, fx->coarse_w,
														   fx->coarse_h, "six-way sprites, half resolution");
	fx->coarse_layer_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, fx->coarse_w,
														   fx->coarse_h, "six-way explosion layer, half resolution");
	fx->w = w, fx->h = h;
	return fx->color_rt && fx->layer_rt && fx->merged_rt && fx->coarse_color_rt && fx->coarse_layer_rt;
}

/* The composite's pipeline, for the forward pass's format and samples. */
static int fx_composite_pipeline(const AeronScene3D* s, AeronSceneSpritesFx* fx) {
	if (fx->composite_pipe && fx->composite_format == s->color_format && fx->composite_samples == s->sample_count)
		return 1;
	if (fx->composite_pipe)
		Aeron_DestroyGraphicsPipeline(fx->composite_pipe);
	if (fx->two_composite_pipe)
		Aeron_DestroyGraphicsPipeline(fx->two_composite_pipe);
	fx->two_composite_pipe = NULL;
	/* premultiplied "over"; the target's alpha is kept */
	const AeronBlendStateDesc blend = { .enabled   = 1,
										.src_color = AERON_BLEND_ONE,
										.dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
										.color_op  = AERON_BLEND_OP_ADD,
										.src_alpha = AERON_BLEND_ZERO,
										.dst_alpha = AERON_BLEND_ONE,
										.alpha_op  = AERON_BLEND_OP_ADD };
	fx->composite_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader   = fx->quad_vs,
		.fragment_shader = fx->composite_fs,
		.color_format    = s->color_format,
		.depth_format    = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.blend           = blend,
		.sample_count    = s->sample_count,
	});
	/* the same, for the image at half resolution over the full one */
	if (fx->two_composite_fs)
		fx->two_composite_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader   = fx->quad_vs,
			.fragment_shader = fx->two_composite_fs,
			.color_format    = s->color_format,
			.depth_format    = AERON_TEXTURE_FORMAT_D32_FLOAT,
			.blend           = blend,
			.sample_count    = s->sample_count,
		});
	fx->composite_format  = s->color_format;
	fx->composite_samples = s->sample_count;
	if (!fx->composite_pipe || !fx->two_composite_pipe)
		Aeron_LogError(SPRITES_LOG, "the sprites' composite pipelines can't be made");
	return fx->composite_pipe != NULL;
}

int AeronScene_AddFlatSprite(AeronScene3D* s, const AeronSceneFlatSpriteDesc* desc) {
	AeronSceneSpritesFx* fx = s ? fx_of(s) : NULL;
	if (!fx || !desc || !AeronFlipbookPool_IsFlat(desc->pool, desc->flipbook) || desc->picture < 0 ||
		desc->picture >= AeronFlipbookPool_FrameCount(desc->pool, desc->flipbook) || fx->count >= MAX_LISTED)
		return 0;
	for (int c = 0; c < 4; ++c)
		for (int t = 0; t < 3; ++t)
			if (!isfinite(desc->corners[c][t]) || (desc->prev_corners && !isfinite(desc->prev_corners[c][t])))
				return 0;
	for (int c = 0; c < 4; ++c)
		if (!isfinite(desc->color[c]))
			return 0;
	SpriteDraw* d = &fx->list[fx->count++];
	memset(d, 0, sizeof *d);
	d->flat      = 1;
	d->flat_pool = desc->pool;
	d->flat_frame = desc->pool->books[desc->flipbook].first_frame + desc->picture;
	memcpy(d->flat_color, desc->color, sizeof d->flat_color);
	memcpy(d->desc.corners, desc->corners, sizeof d->desc.corners);
	d->desc.view_mask = desc->view_mask;
	d->has_prev       = desc->prev_corners != NULL;
	memcpy(d->prev_corners, desc->prev_corners ? desc->prev_corners : desc->corners, sizeof d->prev_corners);
	/* to mirror the picture, swap its left and right corners */
	if (desc->mirror) {
		float (*c[2])[3] = { d->desc.corners, d->prev_corners };
		for (int k = 0; k < 2; ++k)
			for (int t = 0; t < 3; ++t) {
				float x    = c[k][0][t];
				c[k][0][t] = c[k][1][t], c[k][1][t] = x;
				x          = c[k][2][t];
				c[k][2][t] = c[k][3][t], c[k][3][t] = x;
			}
	}
	return 1;
}

int AeronScene_PrepareSprites(AeronScene3D* s) {
	AeronSceneSpritesFx* fx = s ? fx_of(s) : NULL;
	return fx && fx_create(fx) && fx_composite_pipeline(s, fx);
}

void AeronSceneSpritesFx_Release(AeronScene3D* s) {
	AeronSceneSpritesFx* fx = s ? s->sprites_fx : NULL;
	if (!fx)
		return;
	AeronGraphicsPipeline* pipes[] = { fx->pipe,           fx->loop_pipe,  fx->vel_pipe,      fx->temporal_vel_pipe,
									   fx->composite_pipe, fx->merge_pipe, fx->flat_pipe,     fx->flat_vel_pipe,
									   fx->flat_temporal_vel_pipe };
	for (size_t i = 0; i < sizeof pipes / sizeof pipes[0]; ++i)
		if (pipes[i])
			Aeron_DestroyGraphicsPipeline(pipes[i]);
	AeronShader* shaders[] = { fx->vs,      fx->fs,      fx->loop_fs,      fx->vel_vs,  fx->vel_fs,
							   fx->quad_vs, fx->composite_fs, fx->merge_fs, fx->flat_vs, fx->flat_fs,
							   fx->flat_vel_fs };
	for (size_t i = 0; i < sizeof shaders / sizeof shaders[0]; ++i)
		if (shaders[i])
			Aeron_DestroyShader(shaders[i]);
	if (fx->light_pipe)
		Aeron_DestroyComputePipeline(fx->light_pipe);
	if (fx->grids)
		Aeron_DestroyTexture(fx->grids);
	if (fx->jobs)
		Aeron_DestroyBuffer(fx->jobs);
	if (fx->linear)
		Aeron_DestroySampler(fx->linear);
	if (fx->point)
		Aeron_DestroySampler(fx->point);
	AeronRenderTarget* rts[] = { fx->color_rt, fx->layer_rt, fx->merged_rt, fx->coarse_color_rt, fx->coarse_layer_rt };
	for (size_t i = 0; i < sizeof rts / sizeof rts[0]; ++i)
		if (rts[i])
			Aeron_DestroyRenderTarget(rts[i]);
	if (fx->upsample_pipe)
		Aeron_DestroyGraphicsPipeline(fx->upsample_pipe);
	if (fx->upsample_fs)
		Aeron_DestroyShader(fx->upsample_fs);
	if (fx->two_composite_pipe)
		Aeron_DestroyGraphicsPipeline(fx->two_composite_pipe);
	if (fx->two_composite_fs)
		Aeron_DestroyShader(fx->two_composite_fs);
	free(fx);
	s->sprites_fx = NULL;
}

/* ---- each view ---- */

static float dot3(const float a[3], const float b[3]) {
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static float normalize3(float v[3]) {
	const float n = sqrtf(dot3(v, v));
	if (n > 0.0f)
		v[0] /= n, v[1] /= n, v[2] /= n;
	return n;
}

/* A sprite of the view and its area on screen, to keep the largest. */
typedef struct SpriteRank {
	float area;
	int   index;
} SpriteRank;

/* Whether moment `m` has no smoke. */
static int moment_empty(const AeronSixwayFlipbook* a, const SixMoment* m) {
	return a->frame[m->a].page < 0 && (m->s <= 0.0f || a->frame[m->b].page < 0);
}

static int rank_larger_first(const void* x, const void* y) {
	const SpriteRank *a = x, *b = y;
	if (a->area != b->area)
		return a->area > b->area ? -1 : 1;
	return a->index - b->index;
}

int AeronSceneSpritesFx_Prepare(AeronScene3D* s) {
	AeronSceneSpritesFx* fx = s->sprites_fx;
	if (!fx)
		return 1;
	fx->shown = 0, fx->drawn = 0, fx->merged = 0, fx->coarse_drawn = 0;
	if (fx->count == 0 || !fx_create(fx))
		return 1;
	const AeronSceneCamera* cam = &s->camera;
	const float*            m   = s->jittered_view_proj;
	SpriteRank                 rank[MAX_LISTED];
	int                     ranked = 0;
	for (int i = 0; i < fx->count; ++i) {
		SpriteDraw*                      d = &fx->list[i];
		const AeronSixwayFlipbook* a = d->desc.asset;
		d->shown                        = 0;
		if (d->desc.view_mask && !((d->desc.view_mask >> s->current_view) & 1u))
			continue;
		if (!d->flat) {
			d->blend = AeronSixwayInternal_Picture(a, d->desc.time, &d->desc.loop, &d->now, &d->earlier);
			if (moment_empty(a, &d->now) && (d->blend <= 0.0f || moment_empty(a, &d->earlier)))
				continue;
		}
		/* the axes, from the corners: top left, top right, bottom right, bottom left */
		const float(*c)[3] = d->desc.corners;
		for (int t = 0; t < 3; ++t) {
			d->right[t] = c[1][t] - c[0][t];
			d->up[t]    = c[0][t] - c[3][t];
		}
		d->half_width = 0.5f * normalize3(d->right);
		normalize3(d->up);
		d->toward[0] = d->right[1] * d->up[2] - d->right[2] * d->up[1];
		d->toward[1] = d->right[2] * d->up[0] - d->right[0] * d->up[2];
		d->toward[2] = d->right[0] * d->up[1] - d->right[1] * d->up[0];
		if (!(normalize3(d->toward) > 0.0f) || !(d->half_width > 0.0f))
			continue;
		for (int t = 0; t < 3; ++t)
			d->centre[t] = 0.25f * (c[0][t] + c[1][t] + c[2][t] + c[3][t]);
		const float to_cam[3] = { cam->pos[0] - d->centre[0], cam->pos[1] - d->centre[1],
								  cam->pos[2] - d->centre[2] };
		if (dot3(d->toward, to_cam) < 0.0f)
			d->toward[0] = -d->toward[0], d->toward[1] = -d->toward[1], d->toward[2] = -d->toward[2];
		/* its rectangle on screen; the whole viewport when a corner is near or behind the camera */
		int lo[2] = { cam->viewport.width, cam->viewport.height }, hi[2] = { 0, 0 }, whole = 0, seen = 1;
		float nlo[2] = { 1e30f, 1e30f }, nhi[2] = { -1e30f, -1e30f };
		for (int k = 0; k < 4 && !whole; ++k) {
			const float* p = c[k];
			const float  x = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
			const float  y = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
			const float  w = m[12] * p[0] + m[13] * p[1] + m[14] * p[2] + m[15];
			if (w <= cam->near_z * 0.5f) {
				whole = 1;
				break;
			}
			nlo[0] = fminf(nlo[0], x / w), nhi[0] = fmaxf(nhi[0], x / w);
			nlo[1] = fminf(nlo[1], y / w), nhi[1] = fmaxf(nhi[1], y / w);
		}
		if (whole) {
			lo[0] = lo[1] = 0, hi[0] = cam->viewport.width, hi[1] = cam->viewport.height;
		} else {
			seen = nhi[0] > -1.0f && nlo[0] < 1.0f && nhi[1] > -1.0f && nlo[1] < 1.0f;
			lo[0] = (int)floorf((nlo[0] * 0.5f + 0.5f) * (float)cam->viewport.width) - 1;
			hi[0] = (int)ceilf((nhi[0] * 0.5f + 0.5f) * (float)cam->viewport.width) + 1;
			lo[1] = (int)floorf((0.5f - nhi[1] * 0.5f) * (float)cam->viewport.height) - 1;
			hi[1] = (int)ceilf((0.5f - nlo[1] * 0.5f) * (float)cam->viewport.height) + 1;
		}
		if (!seen)
			continue;
		/* its whole size on screen, to keep the largest; one around the camera is the largest */
		d->area     = whole ? 1e30f : (float)(hi[0] - lo[0]) * (float)(hi[1] - lo[1]);
		d->width_px = whole ? 1e30f : (float)(hi[0] - lo[0] > hi[1] - lo[1] ? hi[0] - lo[0] : hi[1] - lo[1]);
		d->rect[0] = lo[0] < 0 ? 0 : lo[0], d->rect[1] = lo[1] < 0 ? 0 : lo[1];
		d->rect[2] = hi[0] > cam->viewport.width ? cam->viewport.width : hi[0];
		d->rect[3] = hi[1] > cam->viewport.height ? cam->viewport.height : hi[1];
		d->shown = 1;
		rank[ranked++] = (SpriteRank) { d->area, i };
	}
	/* past MAX_SPRITES, the view drops the smallest on screen */
	if (ranked > MAX_SPRITES) {
		qsort(rank, (size_t)ranked, sizeof rank[0], rank_larger_first);
		for (int k = MAX_SPRITES; k < ranked; ++k)
			fx->list[rank[k].index].shown = 0;
		ranked = MAX_SPRITES;
	}
	int x0 = cam->viewport.width, y0 = cam->viewport.height, x1 = 0, y1 = 0;
	for (int k = 0; k < ranked; ++k) {
		const SpriteDraw* d = &fx->list[rank[k].index];
		x0 = d->rect[0] < x0 ? d->rect[0] : x0, y0 = d->rect[1] < y0 ? d->rect[1] : y0;
		x1 = d->rect[2] > x1 ? d->rect[2] : x1, y1 = d->rect[3] > y1 ? d->rect[3] : y1;
	}
	if (ranked == 0 || x1 <= x0 || y1 <= y0)
		return 1;
	fx->shown = ranked;
	fx->rect  = (AeronRectI) { cam->viewport.x + x0, cam->viewport.y + y0, x1 - x0, y1 - y0 };
	return 1;
}

int AeronSceneSpritesFx_Wanted(const AeronScene3D* s) {
	return s->sprites_fx && !s->sprites_fx->failed && s->sprites_fx->shown > 0;
}

/* Frame `index`'s crops in the pool that holds the sprite's flipbook. */
static const FlipbookFrameGPU* pool_frame(const SpriteDraw* d, int index) {
	const AeronSixwayFlipbook* a = d->desc.asset;
	return &a->pool->frame_crops[a->pool->books[a->pool_index].first_frame + index];
}

/* The size of the pages and of the flow pages the sprite reads. */
static void page_sizes(const SpriteDraw* d, int* page_size, int* flow_size) {
	*page_size = d->desc.asset->pool->page_size, *flow_size = d->desc.asset->pool->flow_size;
}

/* The map `map` (MAP_*) the sprite reads: its pool's array. */
static AeronTexture* sprite_map(const SpriteDraw* d, int map) { return d->desc.asset->pool->maps[map]; }

/* Frame `index`'s fire crop for the shaders, as crop_gpu gives its crop (w 0 without fire). */
static void fire_gpu(const SpriteDraw* d, int index, float frame[4], float box[4]) {
	const FlipbookFrameGPU* f = pool_frame(d, index);
	memcpy(frame, f->fire, sizeof f->fire), memcpy(box, f->fire_box, sizeof f->fire_box);
}

/* Frame `index`'s crop for the shaders: its first texel and layer in the pool's pages (w 1 with smoke), and its
 * place in the picture and size. */
static void crop_gpu(const SpriteDraw* d, int index, float frame[4], float box[4]) {
	const FlipbookFrameGPU* f = pool_frame(d, index);
	memcpy(frame, f->crop, sizeof f->crop), memcpy(box, f->box, sizeof f->box);
}

/* A moment's flow for the shaders, as crop_gpu gives a crop: its frame A's flow page, w 1 when the moment moves
 * along it. */
static void flow_gpu(const SpriteDraw* d, const SixMoment* m, float flow[4], float box[4]) {
	memset(flow, 0, 4 * sizeof flow[0]);
	memset(box, 0, 4 * sizeof box[0]);
	if (!m->flow || d->desc.asset->frame[m->a].flow_page < 0 || !(m->s > 0.0f))
		return;
	const FlipbookFrameGPU* f = pool_frame(d, m->a);
	memcpy(flow, f->flow, sizeof f->flow), memcpy(box, f->flow_box, sizeof f->flow_box);
}

/* The box around the cells of frame steps `f` and `g` in `bounds`, from 0 to 1 across the picture (x0, y0,
 * x1, y1). Returns 1, or 0 when they have no cells. */
static float cell_bounds(const AeronSixwayFlipbook* a, const SixFrame* f, const SixFrame* g,
						 float bounds[4]) {
	const SixFrame* steps[2] = { f, g };
	int             lo[2] = { 255, 255 }, hi[2] = { 0, 0 };
	for (int k = 0; k < 2; ++k)
		if (steps[k]->cell_count > 0)
			for (int t = 0; t < 2; ++t) {
				lo[t] = steps[k]->cell_box[t] < lo[t] ? steps[k]->cell_box[t] : lo[t];
				hi[t] = steps[k]->cell_box[2 + t] > hi[t] ? steps[k]->cell_box[2 + t] : hi[t];
			}
	const float to_picture = (float)a->cell_size / (float)a->pixels;
	for (int t = 0; t < 2; ++t) {
		bounds[t]     = (float)lo[t] * to_picture;
		bounds[2 + t] = (float)hi[t] * to_picture;
	}
	return hi[0] > lo[0] && hi[1] > lo[1] ? 1.0f : 0.0f;
}

void AeronSceneSpritesFx_DrawVelocity(AeronScene3D* s, AeronRenderPass* pass) {
	AeronSceneSpritesFx* fx = s->sprites_fx;
	if (!AeronSceneSpritesFx_Wanted(s))
		return;
	AeronGraphicsPipeline* six_pipe  = s->temporal_active ? fx->temporal_vel_pipe : fx->vel_pipe;
	AeronGraphicsPipeline* flat_pipe = s->temporal_active ? fx->flat_temporal_vel_pipe : fx->flat_vel_pipe;
	AeronGraphicsPipeline* bound_pipe = NULL;
	SixwayVelVS u;
	memset(&u, 0, sizeof u);
	memcpy(u.view_proj, s->jittered_view_proj, sizeof u.view_proj);
	memcpy(u.unjittered_view_proj, s->unjittered_view_proj, sizeof u.unjittered_view_proj);
	memcpy(u.prev_view_proj, s->mb_prev_view_proj, sizeof u.prev_view_proj);
	u.params[0] = s->temporal_active || s->post.mb_camera_blur ? 1.0f : 0.0f;
	const AeronTexture* bound = NULL;
	for (int i = 0; i < fx->count; ++i) {
		const SpriteDraw*                d = &fx->list[i];
		const AeronSixwayFlipbook* a = d->desc.asset;
		if (!d->shown || !d->has_prev || (!d->flat && a->frame[d->now.a].page < 0))
			continue;
		AeronGraphicsPipeline* pipe = d->flat ? flat_pipe : six_pipe;
		if (!pipe)
			continue;
		if (pipe != bound_pipe) {
			Aeron_BindGraphicsPipeline(pass, pipe);
			bound_pipe = pipe;
			bound      = NULL;
		}
		AeronTexture* colour = d->flat ? d->flat_pool->flat : sprite_map(d, MAP_SHAPE);
		if (colour != bound) {
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, colour, fx->linear);
			bound = colour;
		}
		for (int c = 0; c < 4; ++c)
			for (int t = 0; t < 3; ++t)
				u.corners[c][t] = d->desc.corners[c][t], u.prev_corners[c][t] = d->prev_corners[c][t];
		if (d->flat) {
			/* the flat shaders' block: the picture, its opacity and the array's size */
			const FlipbookFrameGPU* f = &d->flat_pool->frame_crops[d->flat_frame];
			FlatSpriteFS            fu;
			memset(&fu, 0, sizeof fu);
			memcpy(fu.crop, f->crop, sizeof fu.crop);
			memcpy(fu.box, f->box, sizeof fu.box);
			fu.color[3] = d->flat_color[3];
			fu.pages[0] = 1.0f / (float)d->flat_pool->flat_size;
			Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &u, sizeof u);
			Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fu, sizeof fu);
			Aeron_Draw(pass, 6, 0);
			continue;
		}
		SixwaySpriteFS fu; /* the shaders' shared sprite block */
		memset(&fu, 0, sizeof fu);
		crop_gpu(d, d->now.a, fu.frame_a, fu.frame_a_box);
		int page_size, flow_size;
		page_sizes(d, &page_size, &flow_size);
		fu.timing[1] = (float)a->pixels;
		fu.timing[2] = 1.0f / (float)page_size;
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &u, sizeof u);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fu, sizeof fu);
		Aeron_Draw(pass, 6, 0);
	}
}

/* The light list of a sphere of the smoke (`centre`, `radius`) in `out`: up to AERON_SCENE_LIGHT_LIST_MAX
 * near lights (light_list.h), the brightest at its centre, as indices into the view's lights, and the far
 * ones combined, at its centre. It leaves out the light of the sprite's own explosion (see
 * OWN_LIGHT_FRACTION): the lights of effect `own_light`, or when that's 0, a light closer than `own` to the
 * centre. It also leaves out the lights that are weaker than the weak share of the fitted illuminance
 * everywhere in the sphere. Returns 0 when no light reaches it. */
static int smoke_lights(AeronScene3D* s, const AeronSceneVolumeEffectLighting* lt,
						const float view_rotation[9], const float centre[3], float radius, float own,
						uint32_t own_light, SixwayLightJob* out) {
	memset(out, 0, sizeof *out);
	if (!s->cluster_ready || s->point_light_count == 0)
		return 0;
	const float offset[3] = { centre[0] - s->camera.pos[0], centre[1] - s->camera.pos[1], centre[2] - s->camera.pos[2] };
	float       view_centre[3];
	for (int row = 0; row < 3; ++row)
		view_centre[row] = view_rotation[row * 3 + 0] * offset[0] + view_rotation[row * 3 + 1] * offset[1] +
						   view_rotation[row * 3 + 2] * offset[2];
	uint32_t far_count = 0;
	int      count     = AeronSceneLightList_BuildCapped(
		s->cluster_light_staging, s->point_light_staging, s->point_light_count, s->point_spot_start,
		s->point_tube_start, view_centre, centre, radius, own_light ? 0.0f : own,
		own_light ? s->point_light_effect : NULL, own_light, s->light_list_far_scratch, out->indices,
		out->far, &far_count);
	count = count > 0 ? count : 0;
	/* at the smoke's nearest point, from the light's nearest point */
	int kept = 0;
	for (int k = 0; k < count; ++k) {
		const AeronScenePointLightGPU* l    = &s->point_light_staging[out->indices[k]];
		const float                    dx   = l->position_range[0] - centre[0], dy = l->position_range[1] - centre[1];
		const float                    dz   = l->position_range[2] - centre[2];
		const float                    near = fmaxf(sqrtf(dx * dx + dy * dy + dz * dz) - radius - l->half_axis[3], fmaxf(fabsf(l->color[3]), 1e-3f));
		const float                    peak = fmaxf(fmaxf(l->color[0], l->color[1]), l->color[2]);
		if (lt->weak_light > 0.0f && peak * lt->point_lights / (near * near) < lt->weak_light * lt->fitted_illuminance)
			continue;
		out->indices[kept++] = out->indices[k];
	}
	out->counts[0] = (float)kept;
	out->counts[1] = (float)far_count;
	out->counts[2] = (float)s->point_spot_start;
	out->counts[3] = (float)s->point_tube_start;
	return kept > 0 || far_count > 0;
}

/* The cells along each axis of the three grid sizes. A grid size is an index into this table. */
static const int GRID_CELLS[3] = { GRID, GRID / 2, 1 };

/* How many blocks it takes to hold grid_counts[size] grids of each size. */
static int blocks_needed(const int grid_counts[3]) {
	return grid_counts[0] + (grid_counts[1] + 7) / 8 +
		   (grid_counts[2] + GRID * GRID * GRID - 1) / (GRID * GRID * GRID);
}

/* A sprite of the view that a light reaches, with its index in `order`, for sorting by width on screen. */
typedef struct SixLitSprite {
	float width_px;
	int   order_index;
} SixLitSprite;

static int lit_larger_first(const void* x, const void* y) {
	const SixLitSprite *a = x, *b = y;
	if (a->width_px != b->width_px)
		return a->width_px > b->width_px ? -1 : 1;
	return a->order_index - b->order_index;
}

/* The first texel and the cells of grid number `index` of size `size`, when the grids of that size are
 * packed into the blocks from block `first_block`. */
static void grid_first_texel(int first_block, int size, int index, float slot[4]) {
	const int per_side  = size == 0 ? 1 : size == 1 ? 2 : GRID;
	const int per_block = per_side * per_side * per_side;
	const int b = first_block + index / per_block, i = index % per_block, cells = GRID_CELLS[size];
	const int bx = b % BLOCKS_X, by = (b / BLOCKS_X) % BLOCKS_Y, bz = b / (BLOCKS_X * BLOCKS_Y);
	const int sx = i % per_side, sy = (i / per_side) % per_side, sz = i / (per_side * per_side);
	slot[0] = (float)(bx * GRID * GRID_TEXELS + sx * cells * GRID_TEXELS);
	slot[1] = (float)(by * GRID + sy * cells);
	slot[2] = (float)(bz * GRID + sz * cells);
	slot[3] = (float)cells;
}

/* The light grid jobs of the view's sprites, `order` (`shown` of them): one light list for each group of
 * sprites (AeronSceneSixwaySpriteDesc.group), over the smoke of all of them, and one grid for each lit
 * sprite, over its own smoke. The sprites of a group can't share a grid: a cell holds the light on the
 * sprite's six responses, which turn with its roll. A sprite's grid size depends on its width on screen
 * (GRID_FULL_PX, GRID_HALF_PX). When there aren't enough blocks, the smallest sprites get smaller grids. The
 * jobs are sorted by grid size, the largest grids first. */
static void light_jobs(AeronScene3D* s, AeronSceneSpritesFx* fx, const AeronSceneVolumeEffectLighting* lt,
					   const float view_rotation[9], const int* order, int shown) {
	/* leader[k]: the first sprite in `order` of sprite k's group, found with a hash table of the groups. A
	 * sprite without a group is its own leader. */
	enum { TABLE = 2 * MAX_SPRITES };

	static uint32_t table_group[TABLE];
	static int      table_leader[TABLE];
	int             leader[MAX_SPRITES];
	memset(table_group, 0, sizeof table_group);
	for (int k = 0; k < shown; ++k) {
		const uint32_t group = fx->list[order[k]].desc.group;
		leader[k]            = k;
		if (group == 0)
			continue;
		uint32_t h = (group * 0x9e3779b1u) & (TABLE - 1);
		while (table_group[h] != 0 && table_group[h] != group)
			h = (h + 1) & (TABLE - 1);
		if (table_group[h] == group)
			leader[k] = table_leader[h];
		else
			table_group[h] = group, table_leader[h] = k;
	}
	/* the box around the smoke of each group, stored at its leader */
	static float lo[MAX_SPRITES][3], hi[MAX_SPRITES][3];
	for (int k = 0; k < shown; ++k) {
		const SpriteDraw* d = &fx->list[order[k]];
		const float    r = d->half_width * 1.7320508f;
		const int      g = leader[k];
		for (int t = 0; t < 3; ++t) {
			if (g == k)
				lo[g][t] = d->centre[t] - r, hi[g][t] = d->centre[t] + r;
			else
				lo[g][t] = fminf(lo[g][t], d->centre[t] - r), hi[g][t] = fmaxf(hi[g][t], d->centre[t] + r);
		}
	}
	for (int k = 0; k < shown; ++k) {
		const SpriteDraw* d = &fx->list[order[k]];
		if (leader[k] != k)
			continue;
		/* the smoke reaches half the picture's width each way, along the view too; a group's, the box around
		 * its sprites' smoke */
		float centre[3] = { d->centre[0], d->centre[1], d->centre[2] };
		float radius = d->half_width * 1.7320508f, own = OWN_LIGHT_FRACTION * d->half_width;
		if (d->desc.group != 0) {
			const float half[3] = { 0.5f * (hi[k][0] - lo[k][0]), 0.5f * (hi[k][1] - lo[k][1]),
									0.5f * (hi[k][2] - lo[k][2]) };
			for (int t = 0; t < 3; ++t)
				centre[t] = 0.5f * (lo[k][t] + hi[k][t]);
			radius = sqrtf(dot3(half, half));
			own    = OWN_LIGHT_FRACTION * radius / 1.7320508f;
		}
		fx->group_lit[k] =
			smoke_lights(s, lt, view_rotation, centre, radius, own, d->desc.own_light, &fx->group_list[k]);
	}
	/* the grid size of each lit sprite, picked from the largest sprite on screen to the smallest, so that all
	 * the grids fit in the blocks */
	static SixLitSprite lit[MAX_SPRITES];
	static int          grid_size[MAX_SPRITES];
	int                 lit_count = 0;
	for (int k = shown - 1; k >= 0; --k) {
		fx->list[order[k]].grid = -1;
		if (fx->group_lit[leader[k]])
			lit[lit_count++] = (SixLitSprite) { fx->list[order[k]].width_px, k };
	}
	qsort(lit, (size_t)lit_count, sizeof lit[0], lit_larger_first);
	int grid_counts[3] = { 0, 0, 0 };
	for (int i = 0; i < lit_count; ++i) {
		const float w    = lit[i].width_px;
		int         size = w >= (float)GRID_FULL_PX ? 0 : w >= (float)GRID_HALF_PX ? 1 : 2;
		/* take a smaller grid if this one wouldn't leave room for one cell for each of the remaining sprites
		 */
		for (; size < 2; ++size) {
			int counts[3] = { grid_counts[0], grid_counts[1], grid_counts[2] + (lit_count - i - 1) };
			++counts[size];
			if (blocks_needed(counts) <= BLOCKS)
				break;
		}
		++grid_counts[size];
		grid_size[lit[i].order_index] = size;
	}
	/* The jobs, grouped by grid size, each group in the order the sprites were added (from the farthest).
	 * The grids of GRID cells take the first blocks, then come those of GRID / 2, then those of 1. */
	const int first_block[3] = { 0, grid_counts[0], grid_counts[0] + (grid_counts[1] + 7) / 8 };
	fx->job_count            = 0;
	for (int size = 0; size < 3; ++size) {
		int placed = 0;
		for (int k = shown - 1; k >= 0; --k) {
			SpriteDraw* d = &fx->list[order[k]];
			if (!fx->group_lit[leader[k]] || grid_size[k] != size)
				continue;
			SixwayLightJob* job = &fx->job_list[fx->job_count];
			*job                = fx->group_list[leader[k]];
			/* the grid over the sprite's smoke: half the picture's width each way along its axes */
			for (int t = 0; t < 3; ++t) {
				job->centre[t] = d->centre[t];
				job->right[t] = d->right[t], job->up[t] = d->up[t], job->toward[t] = d->toward[t];
			}
			job->centre[3] = d->half_width;
			grid_first_texel(first_block[size], size, placed++, job->slot);
			d->grid = fx->job_count++;
		}
		fx->job_sizes[size] = placed;
	}
}

/* Draws sprites order[first] to order[end - 1] in `pass`, with their blocks (sprite_vs[k], sprite_fs[k], and
 * sprite_blend[k] for a sprite that fades toward a second moment), against the scene's depth `depth`. */
static void draw_sprites(AeronScene3D* s, AeronSceneSpritesFx* fx, AeronRenderPass* pass, const int* order, int first, int end,
						 AeronTexture* depth, AeronTexture* environment_cube, AeronSampler* environment_sampler) {
	if (first >= end)
		return;
	const AeronSixwayFlipbook* bound = NULL;
	const AeronTexture*           bound_flat = NULL;
	AeronGraphicsPipeline*        bound_pipe = NULL;
	for (int k = first; k < end; ++k) {
		const SpriteDraw*                d  = &fx->list[order[k]];
		const AeronSixwayFlipbook* a = d->desc.asset;
		if (d->flat) {
			if (bound_pipe != fx->flat_pipe) {
				Aeron_BindGraphicsPipeline(pass, fx->flat_pipe);
				Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 1, depth, fx->point);
				AeronSceneFogVolume_Bind(s, pass, AERON_SHADER_STAGE_FRAGMENT);
				AeronSceneVolumeFx_BindLayer(s, pass, AERON_SHADER_STAGE_FRAGMENT, 1);
				bound_pipe = fx->flat_pipe;
				bound_flat = NULL;
			}
			if (d->flat_pool->flat != bound_flat) {
				Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, d->flat_pool->flat, fx->linear);
				bound_flat = d->flat_pool->flat;
			}
			Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &fx->flat_vs_blocks[k], sizeof fx->flat_vs_blocks[k]);
			Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fx->flat_fs_blocks[k],
								  sizeof fx->flat_fs_blocks[k]);
			Aeron_Draw(pass, 6, 0);
			continue;
		}
		const SixFrame*               fa   = &a->frame[d->now.a];
		const int                     rect = fx->sprite_vs[k].cells[2] > 0.5f;
		if (fa->cell_count == 0 && !rect)
			continue;
		/* only the sprites that fade toward a second moment use the shader that reads it */
		AeronGraphicsPipeline* pipe = d->blend > 0.0f ? fx->loop_pipe : fx->pipe;
		if (pipe != bound_pipe) {
			Aeron_BindGraphicsPipeline(pass, pipe);
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_VERTEX, 0, environment_cube,
									 environment_sampler);
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, MAP_COUNT, depth, fx->point);
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, MAP_COUNT + 3, fx->grids, fx->linear);
			AeronSceneFogVolume_Bind(s, pass, AERON_SHADER_STAGE_FRAGMENT);
			/* the volume effects' layer, when the view draws them, so the volumes' smoke can hide the sprites
			 */
			AeronSceneVolumeFx_BindLayer(s, pass, AERON_SHADER_STAGE_FRAGMENT, 1);
			bound_pipe = pipe;
			bound      = NULL;
		}
		if (a != bound) {
			for (int m = 0; m < MAP_COUNT; ++m)
				Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, (uint32_t)m, sprite_map(d, m), fx->linear);
			Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 0, a->cells);
			const int treat = a->treatment.on && a->treatment_tables.grade;
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, MAP_COUNT + 1,
									 treat ? a->treatment_tables.grade : AeronSceneInternal_WhiteTexture(), fx->linear);
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, MAP_COUNT + 2,
									 treat ? a->treatment_tables.saturation : AeronSceneInternal_WhiteTexture(), fx->linear);
			bound = a;
		}
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &fx->sprite_vs[k], sizeof fx->sprite_vs[k]);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fx->sprite_fs[k],
							  sizeof fx->sprite_fs[k]);
		if (pipe == fx->loop_pipe)
			Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 1, &fx->sprite_blend[k],
								  sizeof fx->sprite_blend[k]);
		Aeron_Draw(pass, rect ? 6 : fa->cell_count * 6, 0);
	}
}

int AeronSceneSpritesFx_Draw(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneSpritesFx* fx = s->sprites_fx;
	if (!AeronSceneSpritesFx_Wanted(s))
		return 1;
	const AeronSceneCamera* cam   = &s->camera;
	AeronTexture*           depth = Aeron_DepthTargetGetTexture(s->depth_rt);
	if (!depth || !fx_targets(fx, cam->viewport.width, cam->viewport.height) || !fx_composite_pipeline(s, fx))
		return 1;
	float                          to_sun[3], sun_color[3], brightness;
	AeronSceneVolumeEffectLighting lighting;
	AeronSceneVolumeFx_Settings(s, to_sun, sun_color, &lighting, &brightness);
	/* the camera's forward axis (view depth): the third row of the world -> eye rotation */
	float eye[9];
	AeronSceneInternal_QuatToMat3(cam->ori, eye);
	const float forward[3] = { eye[6], eye[7], eye[8] };
	const int   environment = s->pbr_environment_set && s->pbr_environment.diffuse && s->pbr_environment.sampler;
	const int   points      = lighting.point_lights > 0.0f;

	/* the order they're drawn in: the nearest first (the game adds them from the farthest) */
	int order[MAX_SPRITES], shown = 0;
	for (int i = fx->count - 1; i >= 0 && shown < MAX_SPRITES; --i) {
		fx->list[i].grid = -1;
		if (fx->list[i].shown)
			order[shown++] = i;
	}
	/* The light grids of the sprites that have point lights, from one light list for each group: their jobs,
	 * uploaded, then one compute pass, before the sprites' pass reads them. */
	fx->job_count = 0;
	if (points && s->point_light_buffer) {
		/* the flat sprites aren't lit */
		int lit_order[MAX_SPRITES], lit_shown = 0;
		for (int k = 0; k < shown; ++k)
			if (!fx->list[order[k]].flat)
				lit_order[lit_shown++] = order[k];
		light_jobs(s, fx, &lighting, eye, lit_order, lit_shown);
	}
	const int jobs = fx->job_count;
	if (jobs > 0) {
		if (!Aeron_UploadBufferDataCmd(cmd, fx->jobs, 0, fx->job_list, (uint32_t)(sizeof fx->job_list[0] * (size_t)jobs)))
			return 0;
		AeronComputeTextureBinding grid_write = { fx->grids, 0, 0, 0 };
		AeronComputePass*          cp         = Aeron_BeginComputePass(&(AeronComputePassDesc) {
			.command_buffer = cmd, .write_textures = &grid_write, .write_texture_count = 1, .debug_label = "Six-way light grids" });
		if (!cp)
			return 0;
		Aeron_BindComputePipeline(cp, fx->light_pipe);
		Aeron_BindComputeStorageBuffer(cp, 0, s->point_light_buffer);
		Aeron_BindComputeStorageBuffer(cp, 1, fx->jobs);
		/* one dispatch for each grid size, with a thread group for each 4 x 4 x 4 cells; along z, the grids
		 * follow each other */
		for (int size = 0, first = 0; size < 3; first += fx->job_sizes[size++]) {
			const int count = fx->job_sizes[size], cells = GRID_CELLS[size];
			if (count == 0)
				continue;
			const float    ju[4] = { (float)first, (float)count, (float)cells, 0.0f };
			const uint32_t side  = (uint32_t)(cells + 3) / 4;
			Aeron_BindComputeUniformData(cp, 0, ju, sizeof ju);
			Aeron_DispatchCompute(cp, side, side, (uint32_t)(count * cells + 3) / 4);
		}
		Aeron_EndComputePass(cp);
	}

	AeronTexture* const environment_cube = environment ? s->pbr_environment.diffuse : AeronSceneInternal_WhiteCubeTexture();
	AeronSampler* const environment_sampler = environment ? s->pbr_environment.sampler : fx->linear;

	/* The nearest sprites whose texels cover at least COARSE_TEXEL_PX render pixels are drawn at half resolution.
	 * Along a ship's edge, a half-resolution pixel reads the scene's depth at one of its four render pixels. */
	int coarse = 0;
	while (fx->upsample_pipe && fx->two_composite_pipe && coarse < shown) {
		const SpriteDraw* d = &fx->list[order[coarse]];
		if (d->flat || d->width_px < COARSE_TEXEL_PX * (float)d->desc.asset->pixels)
			break;
		++coarse;
	}
	fx->coarse_drawn = coarse;

	/* Each sprite's blocks, the same in every pass. */
	SixwayVS vu;
	memset(&vu, 0, sizeof vu);
	memcpy(vu.view_proj, s->jittered_view_proj, sizeof vu.view_proj);
	memcpy(vu.environment_basis, s->lighting_uniform.environment_basis, sizeof vu.environment_basis);
	SixwaySpriteFS fu;
	memset(&fu, 0, sizeof fu);
	for (int t = 0; t < 3; ++t) {
		fu.camera[t]  = cam->pos[t];
		fu.forward[t] = forward[t];
	}
	fu.camera[3]   = cam->near_z;
	fu.viewport[0] = (float)cam->viewport.x;
	fu.viewport[1] = (float)cam->viewport.y;
	fu.viewport[2] = fu.viewport[3] = 1.0f;
	AeronSceneInternal_FogGPU(s, &fu.fog);
	/* a flat sprite's colour is shown as the scene's unlit images are */
	const float image_radiance = AeronScene_EmissiveScale() * s->image_radiance;
	for (int k = 0; k < shown; ++k) {
		const SpriteDraw*                d     = &fx->list[order[k]];
		const AeronSixwayFlipbook* a = d->desc.asset;
		if (d->flat) {
			FlatSpriteVS* fv = &fx->flat_vs_blocks[k];
			FlatSpriteFS* ff = &fx->flat_fs_blocks[k];
			memcpy(fv->view_proj, s->jittered_view_proj, sizeof fv->view_proj);
			for (int c = 0; c < 4; ++c) {
				for (int t = 0; t < 3; ++t)
					fv->corners[c][t] = d->desc.corners[c][t];
				fv->corners[c][3] = 1.0f;
			}
			const FlipbookFrameGPU* f = &d->flat_pool->frame_crops[d->flat_frame];
			memcpy(ff->crop, f->crop, sizeof ff->crop);
			memcpy(ff->box, f->box, sizeof ff->box);
			for (int c = 0; c < 3; ++c)
				ff->color[c] = fmaxf(d->flat_color[c], 0.0f) * image_radiance;
			ff->color[3] = fminf(fmaxf(d->flat_color[3], 0.0f), 1.0f);
			memcpy(ff->camera, fu.camera, sizeof ff->camera);
			memcpy(ff->forward, fu.forward, sizeof ff->forward);
			memcpy(ff->viewport, fu.viewport, sizeof ff->viewport);
			ff->pages[0] = 1.0f / (float)d->flat_pool->flat_size;
			ff->pages[1] = d->half_width * FLAT_SLAB_SHARE;
			ff->pages[2] = ff->pages[3] = 0.0f;
			ff->fog = fu.fog;
			continue;
		}
		const int treat = a->treatment.on && a->treatment_tables.grade;
		for (int t = 0; t < 3; ++t)
			fu.treatment_weights[t] = a->treatment.weights[t];
		fu.treatment_weights[3] = AeronColourTreatment_Exposure(&a->treatment) * brightness;
		memcpy(fu.treatment_range, a->treatment_tables.range, sizeof fu.treatment_range);
		fu.treatment_on[0] = treat ? 1.0f : 0.0f;
		/* The light, in the asset's units: the responses are the smoke under the light it was fitted under, from
		 * one side. The sun's colour is relative to that light already; a point light's illuminance and the
		 * environment's are over the fitted illuminance. The environment's radiance from each side lights its
		 * response over a third of the sphere, weighted: 2 pi / 3. */
		const float lit  = d->desc.smoke_lighting / lighting.fitted_illuminance;
		const float side = 2.0943951f * lighting.ambient * (environment ? s->pbr_environment.diffuse_strength : 0.0f);
		for (int c = 0; c < 3; ++c)
			vu.ambient[c] = side * lit;
		for (int k = 0; k < 4; ++k)
			for (int t = 0; t < 3; ++t)
				vu.corners[k][t] = d->desc.corners[k][t];
		for (int t = 0; t < 3; ++t) {
			vu.axis_right[t] = fu.axis_right[t] = d->right[t];
			vu.axis_up[t] = fu.axis_up[t] = d->up[t];
			vu.axis_toward[t] = fu.axis_toward[t] = d->toward[t];
		}
		/* the sun on each response: the squares of its direction's components, on its side */
		const float sun_dir[3] = { dot3(to_sun, d->right), dot3(to_sun, d->up), dot3(to_sun, d->toward) };
		for (int ax = 0; ax < 3; ++ax)
			for (int c = 0; c < 3; ++c) {
				const float w             = sun_dir[ax] * sun_dir[ax] * sun_color[c] * d->desc.smoke_lighting;
				fu.sun[ax * 2 + 0][c] = sun_dir[ax] > 0.0f ? w : 0.0f;
				fu.sun[ax * 2 + 1][c] = sun_dir[ax] < 0.0f ? w : 0.0f;
			}
		fu.lights[0] = lighting.point_lights * lit;
		/* its light grid, filled before the pass: its cells along each axis, and its first texel */
		memset(fu.light_grid, 0, sizeof fu.light_grid);
		if (d->grid >= 0) {
			const float* slot = fx->job_list[d->grid].slot;
			for (int t = 0; t < 3; ++t)
				fu.grid_centre[t] = d->centre[t];
			fu.grid_centre[3] = 1.0f / d->half_width;
			fu.light_grid[0]  = slot[3];
			fu.light_grid[1]  = slot[0];
			fu.light_grid[2]  = slot[1];
			fu.light_grid[3]  = slot[2];
		}
		fu.grid_scale[0] = 1.0f / (float)(GRID * GRID_TEXELS * BLOCKS_X);
		fu.grid_scale[1] = 1.0f / (float)(GRID * BLOCKS_Y);
		fu.grid_scale[2] = 1.0f / (float)(GRID * BLOCKS_Z);
		/* its look */
		AeronSceneSixwaySpriteLook look;
		if (d->has_look)
			look = d->look;
		else
			AeronSceneSixwaySpriteLook_Default(&look);
		for (int c = 0; c < 3; ++c) {
			fu.smoke_tint[c] = fmaxf(look.smoke_tint[c], 0.0f);
			fu.fire_tint[c]  = fmaxf(look.fire_tint[c] * look.fire_brightness, 0.0f);
		}
		fu.smoke_tint[3] = fminf(fmaxf(look.opacity, 0.0f), 1.0f);
		memset(fu.fire_ramp, 0, sizeof fu.fire_ramp);
		if (look.fire_ramp_count > 0 && a->fire_peak > 0.0f) {
			fu.fire_ramp[0] = (float)look.fire_ramp_count;
			fu.fire_ramp[1] = 1.0f / a->fire_peak;
			for (int r = 0; r < look.fire_ramp_count; ++r) {
				for (int c = 0; c < 3; ++c)
					fu.fire_ramp_stops[r][c] = fmaxf(look.fire_ramp_color[r][c], 0.0f);
				fu.fire_ramp_stops[r][3] = look.fire_ramp_at[r];
			}
		}
		const SixMoment* now = &d->now;
		const SixFrame * fa = &a->frame[now->a], *fb = &a->frame[now->b];
		crop_gpu(d, now->a, fu.frame_a, fu.frame_a_box);
		crop_gpu(d, now->b, fu.frame_b, fu.frame_b_box);
		fire_gpu(d, now->a, fu.fire_a, fu.fire_a_box);
		fire_gpu(d, now->b, fu.fire_b, fu.fire_b_box);
		flow_gpu(d, now, fu.flow, fu.flow_box);
		int page_size, flow_size;
		page_sizes(d, &page_size, &flow_size);
		fu.timing[0] = now->s;
		fu.timing[1] = (float)a->pixels;
		fu.timing[2] = 1.0f / (float)page_size;
		fu.timing[3] = 1.0f / (float)flow_size;
		fu.scales[0] = a->flow_range * (float)a->pixels;
		fu.scales[1] = d->half_width;
		/* the cells of frame A's step to frame B, six vertices each; for frames that aren't one step apart,
		 * one rectangle around the cells of each one's step, which cover where its smoke moves */
		vu.cells[0] = (float)fa->cell_first;
		vu.cells[1] = (float)a->cell_size / (float)a->pixels;
		vu.cells[2] = 0.0f;
		if (d->blend > 0.0f) {
			const SixMoment* then = &d->earlier;
			const SixFrame*  fc   = &a->frame[then->a];
			SixwayBlendFS*   bu = &fx->sprite_blend[k];
			crop_gpu(d, then->a, bu->frame_c, bu->frame_c_box);
			crop_gpu(d, then->b, bu->frame_d, bu->frame_d_box);
			fire_gpu(d, then->a, bu->fire_c, bu->fire_c_box);
			fire_gpu(d, then->b, bu->fire_d, bu->fire_d_box);
			flow_gpu(d, then, bu->flow_c, bu->flow_c_box);
			bu->blend[0] = then->s;
			bu->blend[1] = d->blend;
			bu->blend[2] = bu->blend[3] = 0.0f;
			vu.cells[2]                 = cell_bounds(a, fa, fc, vu.bounds);
		} else if (!now->flow && now->a != now->b) {
			vu.cells[2] = cell_bounds(a, fa, fb, vu.bounds);
		}
		fx->sprite_vs[k] = vu;
		fx->sprite_fs[k] = fu;
		if (k < coarse) {
			fx->sprite_fs[k].viewport[2] = (float)fx->w / (float)fx->coarse_w;
			fx->sprite_fs[k].viewport[3] = (float)fx->h / (float)fx->coarse_h;
		}
	}

	/* the magnified nearest ones at half resolution */
	if (coarse > 0) {
		AeronRenderTarget* coarse_layer = fx->coarse_layer_rt;
		AeronRenderPass*   coarse_pass  = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
			   .color_target             = fx->coarse_color_rt,
			   .extra_color_target_count = 1,
			   .extra_color_targets      = &coarse_layer,
			   .viewport                 = { 0, 0, fx->coarse_w, fx->coarse_h },
			   .clear_color              = 1,
			   .clear_color_rgba         = { 0.0f, 0.0f, 0.0f, 0.0f },
			   .command_buffer           = cmd,
			   .debug_label              = "Six-way sprites, half resolution",
		   });
		if (!coarse_pass)
			return 0;
		draw_sprites(s, fx, coarse_pass, order, 0, coarse, depth, environment_cube, environment_sampler);
		Aeron_EndRenderPass(coarse_pass);
	}
	/* the others at full resolution, the nearest first, under those scaled up */
	AeronRenderTarget* layer = fx->layer_rt;
	AeronRenderPass*   pass  = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
		   .color_target             = fx->color_rt,
		   .extra_color_target_count = 1,
		   .extra_color_targets      = &layer,
		   .viewport                 = { 0, 0, fx->w, fx->h },
		   .clear_color              = 1,
		   .clear_color_rgba         = { 0.0f, 0.0f, 0.0f, 0.0f },
		   .command_buffer           = cmd,
		   .debug_label              = "Six-way sprites",
	   });
	if (!pass)
		return 0;
	if (coarse > 0) {
		int x0 = fx->w, y0 = fx->h, x1 = 0, y1 = 0;
		for (int k = 0; k < coarse; ++k) {
			const int* r = fx->list[order[k]].rect;
			x0 = r[0] < x0 ? r[0] : x0, y0 = r[1] < y0 ? r[1] : y0;
			x1 = r[2] > x1 ? r[2] : x1, y1 = r[3] > y1 ? r[3] : y1;
		}
		const float u[4] = { 0.0f, 0.0f, 1.0f / (float)fx->w, 1.0f / (float)fx->h };
		Aeron_BindGraphicsPipeline(pass, fx->upsample_pipe);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->coarse_layer_rt),
								 fx->linear);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, u, sizeof u);
		Aeron_SetScissor(pass, &(AeronRectI) { x0, y0, x1 - x0, y1 - y0 });
		AeronSceneFullscreen_Draw(pass, NULL);
		Aeron_SetScissor(pass, &(AeronRectI) { 0, 0, fx->w, fx->h });
	}
	draw_sprites(s, fx, pass, order, coarse, shown, depth, environment_cube, environment_sampler);
	Aeron_EndRenderPass(pass);
	/* When the view drew volume effects, merge their layer with the sprites' layer, so that what is drawn
	   later reads both. */
	AeronTexture* volumes = AeronSceneVolumeFx_MarchedLayer(s);
	if (volumes) {
		AeronRenderPass* merge = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
			.color_target   = fx->merged_rt,
			.viewport       = { 0, 0, fx->w, fx->h },
			.command_buffer = cmd,
			.debug_label    = "Six-way and volume explosion layers",
		});
		if (!merge)
			return 0;
		float block[4], camera[4];
		AeronSceneVolumeFx_LayerGPU(s, block, camera);
		const float u[4] = { block[0] > 0.0f ? block[0] : 1.0f, 0.0f, 0.0f, 0.0f };
		Aeron_BindGraphicsPipeline(merge, fx->merge_pipe);
		Aeron_BindStorageTexture(merge, AERON_SHADER_STAGE_FRAGMENT, 0,
								 Aeron_RenderTargetGetTexture(fx->layer_rt));
		Aeron_BindStorageTexture(merge, AERON_SHADER_STAGE_FRAGMENT, 1, volumes);
		Aeron_BindUniformData(merge, AERON_SHADER_STAGE_FRAGMENT, 0, u, sizeof u);
		AeronSceneFullscreen_Draw(merge, NULL);
		Aeron_EndRenderPass(merge);
		fx->merged = 1;
	}
	fx->drawn = 1;
	return 1;
}

void AeronSceneSpritesFx_Composite(AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass) {
	AeronSceneSpritesFx* fx = s->sprites_fx;
	if (!fx || !fx->drawn || !fx->composite_pipe)
		return;
	Aeron_GpuDebugPush(cmd, "Six-way sprites composite");
	if (fx->coarse_drawn && fx->two_composite_pipe) {
		/* the half-resolution image over the full one, both read at the same uv */
		Aeron_BindGraphicsPipeline(pass, fx->two_composite_pipe);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->color_rt),
								 fx->point);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 1, Aeron_RenderTargetGetTexture(fx->coarse_color_rt),
								 fx->linear);
	} else {
		/* the image is the viewport's size: uv as it is, and no clamp below the far edges */
		const SixwayCompositeUniforms u = { { 1.0f, 1.0f, 1.0f, 1.0f } };
		Aeron_BindGraphicsPipeline(pass, fx->composite_pipe);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->color_rt),
								 fx->point);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &u, sizeof u);
	}
	Aeron_SetScissor(pass, &fx->rect);
	AeronSceneFullscreen_Draw(pass, NULL);
	Aeron_SetScissor(pass, &s->camera.viewport);
	Aeron_GpuDebugPop(cmd);
}

AeronTexture* AeronSceneSpritesFx_Layer(const AeronScene3D* s) {
	const AeronSceneSpritesFx* fx = s->sprites_fx;
	if (!fx || !fx->drawn)
		return NULL;
	AeronRenderTarget* rt = fx->merged ? fx->merged_rt : fx->layer_rt;
	return rt ? Aeron_RenderTargetGetTexture(rt) : NULL;
}

int AeronSceneSpritesFx_MergedLayer(const AeronScene3D* s) {
	return s->sprites_fx && s->sprites_fx->drawn && s->sprites_fx->merged;
}
