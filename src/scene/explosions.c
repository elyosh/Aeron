/*
 * The explosions' image: the view's six-way sprites (sixway_effect.c) and
 * particles (particles.c), sorted together by their distance along the
 * view and drawn nearest first, each under what's drawn ("under",
 * premultiplied), as the six-way sprites alone used to be.
 *
 * For each view, after the depth prepass and the volume effects' march:
 *   - the six-way sprites' light grids are built and their values uploaded
 *     (AeronSceneSixwayFx_Fill);
 *   - a compute pass sorts the entries: the particles that may be alive of
 *     the ring of the sprites' pool (the first ring of the view when there
 *     are no sprites), then the sprites (scene_explosions_sort.comp). A
 *     bitonic sort, in blocks of SORT_BLOCK in shared memory, then, past one
 *     block, one pass per step over the whole buffer;
 *   - with six-way sprites, a compute pass lists the draw's instances in
 *     the sorted order: one for each particle, and one for each cell of a
 *     sprite (scene_explosions_cells.comp). The CPU knows each sprite's
 *     cells, so it knows how many there are;
 *   - one instanced draw of a quad per instance (scene_explosions.vert,
 *     scene_explosions_frag.hlsli), into the image and the explosion layer.
 *     The fragment shader has a version for each kind of draw
 *     (EXPLOSIONS_FRAG), so that a draw doesn't pay for the registers of
 *     what it doesn't hold;
 *   - the view's other rings are each sorted and drawn after, on their own;
 *   - when the view also draws volume effects, their layer is merged into
 *     the image's layer (scene_sixway_layer_merge.frag), so that what is
 *     drawn later reads both.
 * In the forward pass, after the opaque meshes and the volume effects, the
 * image is blended over the scene (scene_volume_composite.frag).
 */

#include "particles_internal.h"

#include "aeron/log.h"

#include <stdlib.h>
#include <string.h>

#define EXPLOSIONS_LOG "aeron.explosions"
/* The sort works on blocks of SORT_BLOCK entries in shared memory, SORT_THREADS threads each
 * (scene_explosions_sort.comp). */
#define SORT_BLOCK 2048u
#define SORT_THREADS 1024u

/* Cells in scene_explosions_cells.comp: x the entries */
typedef struct CellsCS {
	uint32_t counts[4];
} CellsCS;

/* Sort in scene_explosions_sort.comp */
typedef struct SortCS {
	/* xyz the camera, w now (from the ring's epoch) */
	float camera[4];
	float forward[4];
	/* xyz the ring's origin in the scene */
	float origin[4];
	/* x the first slot that may be alive, y the ring's capacity, z the particles that may be alive, w the six-way
	 * sprites */
	uint32_t counts[4];
	/* x what the dispatch does, y the bitonic stage, z the distance between the entries it orders */
	uint32_t work[4];
} SortCS;

/* The versions of the fragment shader: what a draw holds. */
enum { FRAG_PARTICLES, FRAG_SIXWAY, FRAG_SIXWAY_LOOP, FRAG_BOTH, FRAG_BOTH_LOOP, FRAG_VERSIONS };

static const char* const EXPLOSIONS_FRAG[FRAG_VERSIONS] = {
	"scene_explosions_particles.frag", "scene_explosions_sixway.frag", "scene_explosions_sixway_loop.frag",
	"scene_explosions_both.frag",      "scene_explosions_both_loop.frag",
};

typedef struct AeronSceneExplosionsFx {
	/* GPU objects, made at the first frame with explosions; `failed` turns the image off for good */
	int                    tried, failed;
	AeronShader *          vs, *fs[FRAG_VERSIONS], *quad_vs, *composite_fs, *merge_fs;
	AeronGraphicsPipeline *pipe[FRAG_VERSIONS], *composite_pipe, *merge_pipe;
	AeronComputePipeline * sort_pipe, *cells_pipe;
	AeronTextureFormat     composite_format;
	AeronSampleCount       composite_samples;
	AeronSampler *         linear, *point;
	/* bound for the light grids when the view has no six-way sprites */
	AeronTexture* no_grids;
	/* the image, the layer, and the layer merged with the volume effects' */
	AeronRenderTarget *color_rt, *layer_rt, *merged_rt;
	int                w, h;
	/* the sort's entries: a key and an id each; the draw's instances when it has six-way sprites: a cell and an
	 * id each */
	AeronBuffer *entries, *instances;
	uint32_t     entry_capacity, instance_capacity;
	/* this view: whether the image was drawn and its layer merged, and the composite's scissor */
	int        drawn, merged;
	AeronRectI rect;
} AeronSceneExplosionsFx;

/* the nearest first: each one goes under what is drawn (premultiplied colour and opacity) */
static const AeronBlendStateDesc UNDER = { .enabled   = 1,
										   .src_color = AERON_BLEND_ONE_MINUS_DST_ALPHA,
										   .dst_color = AERON_BLEND_ONE,
										   .color_op  = AERON_BLEND_OP_ADD,
										   .src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
										   .dst_alpha = AERON_BLEND_ONE,
										   .alpha_op  = AERON_BLEND_OP_ADD };

static AeronSceneExplosionsFx* fx_of(AeronScene3D* s) {
	if (!s->explosions_fx)
		s->explosions_fx = calloc(1, sizeof *s->explosions_fx);
	return s->explosions_fx;
}

static int fx_create(AeronSceneExplosionsFx* fx) {
	if (fx->tried)
		return !fx->failed;
	fx->tried = 1;
	/* samplers: the environment; uniforms: the ring's block and the clusters'; storage: the records, the
	 * frames, the looks, the cells, the sort's order, the six-way sprites, the point lights and the clusters:
	 * eight, the most SDL binds to a stage */
	fx->vs = AeronSceneInternal_CompileShader("scene_explosions.vert", AERON_SHADER_STAGE_VERTEX, 1, 2, 8);
	/* samplers: the pool's six arrays, the scene's depth, the colour treatments' two arrays and the light grids;
	 * uniforms: the view's block; storage: the looks, the flipbooks, the frames, the six-way sprites and their
	 * second moments; storage textures: the fog volume and the volume effects' layer */
	for (int v = 0; v < FRAG_VERSIONS; ++v)
		fx->fs[v] = AeronSceneInternal_CompileFogShader(EXPLOSIONS_FRAG[v], AERON_SHADER_STAGE_FRAGMENT, 10, 1, 5, 2);
	fx->quad_vs      = AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert", AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	fx->composite_fs = AeronSceneInternal_CompileShader("scene_volume_composite.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	/* storage: the image's layer and the volume effects' layer; uniforms: the volumes' block size */
	fx->merge_fs  = AeronSceneInternal_CompileFogShader("scene_sixway_layer_merge.frag", AERON_SHADER_STAGE_FRAGMENT,
														0, 1, 0, 2);
	fx->sort_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                           = "scene_explosions_sort.comp",
		.readonly_storage_buffer_count  = 2,
		.readwrite_storage_buffer_count = 1,
		.uniform_buffer_count           = 1,
		.thread_count_x                 = SORT_THREADS,
		.thread_count_y                 = 1,
		.thread_count_z                 = 1,
	});
	fx->cells_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                           = "scene_explosions_cells.comp",
		.readonly_storage_buffer_count  = 2,
		.readwrite_storage_buffer_count = 1,
		.uniform_buffer_count           = 1,
		.thread_count_x                 = SORT_THREADS,
		.thread_count_y                 = 1,
		.thread_count_z                 = 1,
	});
	fx->linear   = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
															 .mag_filter = AERON_FILTER_LINEAR,
															 .mip_filter = AERON_FILTER_LINEAR,
															 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
															 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
															 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
															 .max_lod    = 1000.0f });
	fx->point    = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_NEAREST,
															 .mag_filter = AERON_FILTER_NEAREST,
															 .mip_filter = AERON_FILTER_NEAREST,
															 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
															 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
															 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	fx->no_grids = Aeron_CreateTexture(&(AeronTextureDesc) { .width      = 1,
															  .height     = 1,
															  .depth      = 1,
															  .format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
															  .usage      = AERON_TEXTURE_USAGE_SAMPLED,
															  .debug_name = "explosions: no light grids" });
	int made = fx->vs != NULL;
	for (int v = 0; made && v < FRAG_VERSIONS; ++v) {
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
		fx->pipe[v] = fx->fs[v] ? Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
									  .vertex_shader      = fx->vs,
									  .fragment_shader    = fx->fs[v],
									  .primitive_type     = AERON_PRIMITIVE_TRIANGLES,
									  .cull_mode          = AERON_CULL_NONE,
									  .color_target_count = 2,
									  .color_targets      = targets,
									  .sample_count       = AERON_SAMPLE_COUNT_1,
								  })
								: NULL;
		made        = fx->pipe[v] != NULL;
	}
	if (fx->quad_vs && fx->merge_fs)
		fx->merge_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader   = fx->quad_vs,
			.fragment_shader = fx->merge_fs,
			.color_format    = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			.blend           = AeronSceneInternal_BlendOpaque(),
			.sample_count    = AERON_SAMPLE_COUNT_1,
		});
	fx->failed = !made || !fx->sort_pipe || !fx->cells_pipe || !fx->composite_fs || !fx->merge_pipe || !fx->linear || !fx->point ||
				 !fx->no_grids;
	if (fx->failed)
		Aeron_LogError(EXPLOSIONS_LOG, "the explosions' shaders can't be made; six-way sprites and particles are off");
	return !fx->failed;
}

/* Makes the image, the layer and the merged layer at the viewport's size. */
static int fx_targets(AeronSceneExplosionsFx* fx, int w, int h) {
	if (fx->color_rt && fx->layer_rt && fx->merged_rt && fx->w == w && fx->h == h)
		return 1;
	AeronRenderTarget* old[] = { fx->color_rt, fx->layer_rt, fx->merged_rt };
	for (size_t i = 0; i < sizeof old / sizeof old[0]; ++i)
		if (old[i])
			Aeron_DestroyRenderTarget(old[i]);
	fx->color_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, w, h, "explosions");
	/* read as a storage texture by what is drawn after the explosions, as the volume effects' layer */
	fx->layer_rt  = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		 .width      = w,
		 .height     = h,
		 .format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		 .usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
		 .debug_name = "explosion layer",
	 });
	fx->merged_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width      = w,
		.height     = h,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
		.debug_name = "explosion and volume layer",
	});
	fx->w = w, fx->h = h;
	return fx->color_rt && fx->layer_rt && fx->merged_rt;
}

/* Makes the sort's entries room for `count`, a power of two. */
static int fx_entries(AeronSceneExplosionsFx* fx, uint32_t count) {
	if (fx->entries && fx->entry_capacity >= count)
		return 1;
	if (fx->entries)
		Aeron_DestroyBuffer(fx->entries);
	fx->entries        = Aeron_CreateBuffer(&(AeronBufferDesc) {
		   .size  = count * 2u * (uint32_t)sizeof(uint32_t),
		   .usage = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ |
				  AERON_BUFFER_USAGE_COMPUTE_STORAGE_WRITE,
		   .memory_usage = AERON_MEMORY_USAGE_GPU_ONLY,
		   .debug_name   = "explosions' order" });
	fx->entry_capacity = fx->entries ? count : 0;
	return fx->entries != NULL;
}

/* Makes the draw's instances room for `count`, with some to spare. */
static int fx_instances(AeronSceneExplosionsFx* fx, uint32_t count) {
	if (fx->instances && fx->instance_capacity >= count)
		return 1;
	if (fx->instances)
		Aeron_DestroyBuffer(fx->instances);
	const uint32_t capacity = count + count / 4u + 256u;
	fx->instances           = Aeron_CreateBuffer(&(AeronBufferDesc) {
				  .size         = capacity * 2u * (uint32_t)sizeof(uint32_t),
				  .usage        = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_WRITE,
				  .memory_usage = AERON_MEMORY_USAGE_GPU_ONLY,
				  .debug_name   = "explosions' instances" });
	fx->instance_capacity   = fx->instances ? capacity : 0;
	return fx->instances != NULL;
}

/* The composite's pipeline, for the forward pass's format and samples. */
static int fx_composite_pipeline(const AeronScene3D* s, AeronSceneExplosionsFx* fx) {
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
	fx->composite_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader   = fx->quad_vs,
		.fragment_shader = fx->composite_fs,
		.color_format    = s->color_format,
		.depth_format    = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.blend           = blend,
		.sample_count    = s->sample_count,
	});
	fx->composite_format  = s->color_format;
	fx->composite_samples = s->sample_count;
	if (!fx->composite_pipe)
		Aeron_LogError(EXPLOSIONS_LOG, "the explosions' composite pipeline can't be made");
	return fx->composite_pipe != NULL;
}

void AeronSceneExplosionsFx_Release(AeronScene3D* s) {
	AeronSceneExplosionsFx* fx = s ? s->explosions_fx : NULL;
	if (!fx)
		return;
	for (int v = 0; v < FRAG_VERSIONS; ++v) {
		if (fx->pipe[v])
			Aeron_DestroyGraphicsPipeline(fx->pipe[v]);
		if (fx->fs[v])
			Aeron_DestroyShader(fx->fs[v]);
	}
	AeronGraphicsPipeline* pipes[] = { fx->composite_pipe, fx->merge_pipe };
	for (size_t i = 0; i < sizeof pipes / sizeof pipes[0]; ++i)
		if (pipes[i])
			Aeron_DestroyGraphicsPipeline(pipes[i]);
	AeronShader* shaders[] = { fx->vs, fx->quad_vs, fx->composite_fs, fx->merge_fs };
	for (size_t i = 0; i < sizeof shaders / sizeof shaders[0]; ++i)
		if (shaders[i])
			Aeron_DestroyShader(shaders[i]);
	if (fx->sort_pipe)
		Aeron_DestroyComputePipeline(fx->sort_pipe);
	if (fx->cells_pipe)
		Aeron_DestroyComputePipeline(fx->cells_pipe);
	if (fx->linear)
		Aeron_DestroySampler(fx->linear);
	if (fx->point)
		Aeron_DestroySampler(fx->point);
	if (fx->no_grids)
		Aeron_DestroyTexture(fx->no_grids);
	AeronRenderTarget* rts[] = { fx->color_rt, fx->layer_rt, fx->merged_rt };
	for (size_t i = 0; i < sizeof rts / sizeof rts[0]; ++i)
		if (rts[i])
			Aeron_DestroyRenderTarget(rts[i]);
	if (fx->entries)
		Aeron_DestroyBuffer(fx->entries);
	if (fx->instances)
		Aeron_DestroyBuffer(fx->instances);
	free(fx);
	s->explosions_fx = NULL;
}

void AeronSceneExplosionsFx_BeginView(AeronScene3D* s) {
	if (s->explosions_fx)
		s->explosions_fx->drawn = 0, s->explosions_fx->merged = 0;
}

/* ---- each view ---- */

/* What one draw of the image covers: a ring's particles, the six-way sprites, or both, from one pool. */
typedef struct ExplosionsGroup {
	const AeronParticlePool* pool;
	const PartDraw*          ring;
	int                      sprites;
} ExplosionsGroup;

/* One dispatch of a sort, with block `block`, over `groups` blocks of the entries; `records` and `sprites` the
 * ring's records and the sprites' values. */
static int sort_dispatch(AeronSceneExplosionsFx* fx, AeronCommandBuffer* cmd, AeronBuffer* records,
						 AeronBuffer* sprites, const SortCS* block, uint32_t groups) {
	AeronComputeBufferBinding entries = { fx->entries, 0 };
	AeronComputePass*         pass    = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd, .write_buffers = &entries, .write_buffer_count = 1, .debug_label = "Explosion sort" });
	if (!pass)
		return 0;
	Aeron_BindComputePipeline(pass, fx->sort_pipe);
	Aeron_BindComputeStorageBuffer(pass, 0, records);
	Aeron_BindComputeStorageBuffer(pass, 1, sprites);
	Aeron_BindComputeUniformData(pass, 0, block, sizeof *block);
	Aeron_DispatchCompute(pass, groups, 1, 1);
	Aeron_EndComputePass(pass);
	return 1;
}

/* Sorts group `group`'s entries by their distance along this view, nearest first: blocks in shared memory, then,
 * past one block, the bitonic stages over the whole buffer. Each step is its own compute pass, since the next one
 * reads what it wrote. */
static int group_sort(AeronScene3D* s, AeronSceneExplosionsFx* fx, AeronCommandBuffer* cmd,
					  const ExplosionsGroup* group, const AeronSceneSixwayList* list) {
	const uint32_t particles = group->ring ? group->ring->count : 0u, sprites = (uint32_t)group->sprites;
	uint32_t       entries   = SORT_BLOCK;
	while (entries < particles + sprites)
		entries <<= 1;
	if (!fx_entries(fx, entries))
		return 0;
	/* without a ring or without sprites, the other one's buffer holds the empty slot: the shader doesn't read
	 * it */
	AeronBuffer* records       = group->ring ? group->ring->desc.ring->buffer : list->vertex;
	AeronBuffer* sprite_values = sprites > 0 ? list->vertex : group->ring->desc.ring->buffer;
	const uint32_t groups      = entries / SORT_BLOCK;
	float          eye[9];
	AeronSceneInternal_QuatToMat3(s->camera.ori, eye);
	SortCS block;
	memset(&block, 0, sizeof block);
	for (int t = 0; t < 3; ++t) {
		block.camera[t]  = s->camera.pos[t];
		block.forward[t] = eye[6 + t];
		block.origin[t]  = group->ring ? group->ring->desc.origin[t] : 0.0f;
	}
	block.camera[3] = group->ring ? group->ring->now : 0.0f;
	block.counts[0] = group->ring ? group->ring->first : 0u;
	block.counts[1] = group->ring ? group->ring->desc.ring->capacity : 1u;
	block.counts[2] = particles, block.counts[3] = sprites;
	if (!sort_dispatch(fx, cmd, records, sprite_values, &block, groups))
		return 0;
	for (uint32_t stage = 2u * SORT_BLOCK; stage <= entries; stage <<= 1) {
		for (uint32_t distance = stage >> 1; distance >= SORT_BLOCK; distance >>= 1) {
			block.work[0] = 2u, block.work[1] = stage, block.work[2] = distance;
			if (!sort_dispatch(fx, cmd, records, sprite_values, &block, groups))
				return 0;
		}
		block.work[0] = 1u, block.work[1] = stage, block.work[2] = 0u;
		if (!sort_dispatch(fx, cmd, records, sprite_values, &block, groups))
			return 0;
	}
	if (sprites == 0)
		return 1;
	/* the instances in the sorted order: one for each particle, one for each cell of a sprite */
	if (!fx_instances(fx, particles + list->instances))
		return 0;
	AeronComputeBufferBinding instances = { fx->instances, 0 };
	AeronComputePass*         pass      = Aeron_BeginComputePass(&(AeronComputePassDesc) {
					 .command_buffer     = cmd,
					 .write_buffers      = &instances,
					 .write_buffer_count = 1,
					 .debug_label        = "Explosion cells" });
	if (!pass)
		return 0;
	const CellsCS cells = { { particles + sprites, 0u, 0u, 0u } };
	Aeron_BindComputePipeline(pass, fx->cells_pipe);
	Aeron_BindComputeStorageBuffer(pass, 0, fx->entries);
	Aeron_BindComputeStorageBuffer(pass, 1, list->vertex);
	Aeron_BindComputeUniformData(pass, 0, &cells, sizeof cells);
	Aeron_DispatchCompute(pass, 1, 1, 1);
	Aeron_EndComputePass(pass);
	return 1;
}

/* Draws group `group`, sorted, into the image and the layer: `clear` for the view's first draw. */
static int group_draw(AeronScene3D* s, AeronSceneExplosionsFx* fx, AeronCommandBuffer* cmd,
					  const ExplosionsGroup* group, const AeronSceneSixwayList* list, int clear) {
	const AeronSceneCamera*  cam   = &s->camera;
	const AeronParticlePool* pool  = group->pool;
	const PartDraw*          ring  = group->ring;
	AeronTexture*            depth = Aeron_DepthTargetGetTexture(s->depth_rt);
	/* the lighting settings, the volume effects' */
	float                          to_sun[3], sun_color[3], brightness;
	AeronSceneVolumeEffectLighting lighting;
	AeronSceneVolumeFx_Settings(s, to_sun, sun_color, &lighting, &brightness);
	const int environment = s->pbr_environment_set && s->pbr_environment.diffuse && s->pbr_environment.sampler;
	AeronTexture* const environment_cube    = environment ? s->pbr_environment.diffuse : AeronSceneInternal_WhiteCubeTexture();
	AeronSampler* const environment_sampler = environment ? s->pbr_environment.sampler : fx->linear;
	/* the point lights, from the clusters built for this view */
	const int points = lighting.point_lights > 0.0f && s->cluster_ready && s->cluster_active && s->point_light_buffer &&
					   s->cluster_data_buffer && s->cluster_uniform.point_light_count > 0;
	AeronSceneClusterUniformGPU no_cluster;
	memset(&no_cluster, 0, sizeof no_cluster);

	/* The particles' light, in the asset's units, as for the six-way sprites: the sun's colour is relative to the
	 * light the flipbook was fitted under; a point light's illuminance and the environment's are over the fitted
	 * illuminance; the environment lights a response over a third of the sphere, weighted: 2 pi / 3. Each look's
	 * smoke lighting multiplies them in the shader. */
	PartVS vertex_block;
	AeronSceneParticlesInternal_VertexBlock(s, ring, &vertex_block);
	const float to_asset_units = 1.0f / lighting.fitted_illuminance;
	const float ambient_per_side =
		2.0943951f * lighting.ambient * (environment ? s->pbr_environment.diffuse_strength : 0.0f);
	for (int c = 0; c < 3; ++c) {
		vertex_block.to_sun[c]  = to_sun[c];
		vertex_block.sun[c]     = sun_color[c];
		vertex_block.ambient[c] = ambient_per_side * to_asset_units;
	}
	vertex_block.ambient[3] = points ? lighting.point_lights * to_asset_units : 0.0f;
	memcpy(vertex_block.environment_basis, s->lighting_uniform.environment_basis, sizeof vertex_block.environment_basis);

	PartFS fragment_block;
	memset(&fragment_block, 0, sizeof fragment_block);
	float eye[9];
	AeronSceneInternal_QuatToMat3(cam->ori, eye);
	for (int t = 0; t < 3; ++t) {
		fragment_block.camera[t]  = cam->pos[t];
		fragment_block.forward[t] = eye[6 + t];
	}
	fragment_block.camera[3]   = cam->near_z;
	fragment_block.pages[0]    = 1.0f / (float)pool->page_size;
	fragment_block.pages[1]    = 1.0f / (float)pool->flow_size;
	fragment_block.pages[2]    = brightness;
	fragment_block.viewport[0] = (float)cam->viewport.x;
	fragment_block.viewport[1] = (float)cam->viewport.y;
	AeronSceneInternal_FogGPU(s, &fragment_block.fog);

	AeronRenderTarget* layer = fx->layer_rt;
	AeronRenderPass*   pass  = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
		   .color_target             = fx->color_rt,
		   .extra_color_target_count = 1,
		   .extra_color_targets      = &layer,
		   .viewport                 = { 0, 0, fx->w, fx->h },
		   .clear_color              = clear,
		   .clear_color_rgba         = { 0.0f, 0.0f, 0.0f, 0.0f },
		   .command_buffer           = cmd,
		   .debug_label              = "Explosions",
	   });
	if (!pass)
		return 0;
	const int sprites = group->sprites > 0, loop = sprites && list->blending;
	const int version = !sprites ? FRAG_PARTICLES
					  : !ring    ? (loop ? FRAG_SIXWAY_LOOP : FRAG_SIXWAY)
								 : (loop ? FRAG_BOTH_LOOP : FRAG_BOTH);
	Aeron_BindGraphicsPipeline(pass, fx->pipe[version]);
	/* the vertex shader */
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_VERTEX, 0, environment_cube, environment_sampler);
	AeronSceneParticlesInternal_BindRing(pass, ring ? ring->desc.ring : NULL, pool, 0);
	/* the instances, or without six-way sprites the sorted entries themselves */
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 4, group->sprites > 0 ? fx->instances : fx->entries);
	/* without sprites or point lights, the shader reads none of these; SDL wants every slot bound */
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 5, group->sprites > 0 ? list->vertex : pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 6, points ? s->point_light_buffer : pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 7, points ? s->cluster_data_buffer : pool->frames);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &vertex_block, sizeof vertex_block);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 1, points ? &s->cluster_uniform : &no_cluster,
						  sizeof no_cluster);
	/* the fragment shader */
	static const int maps[6] = { POOL_RESPONSES_A, POOL_RESPONSES_B, POOL_FIRE, POOL_COLOUR, POOL_DEPTH, POOL_FLOW };
	for (int m = 0; m < 6; ++m)
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, (uint32_t)m, pool->maps[maps[m]], fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 6, depth, fx->point);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 7, pool->grade, fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 8, pool->saturation, fx->linear);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 9, group->sprites > 0 ? list->grids : fx->no_grids,
							 group->sprites > 0 ? list->grid_sampler : fx->linear);
	AeronSceneFogVolume_Bind(s, pass, AERON_SHADER_STAGE_FRAGMENT);
	/* the volume effects' layer, when the view draws them, so their smoke can hide what's behind it */
	AeronSceneVolumeFx_BindLayer(s, pass, AERON_SHADER_STAGE_FRAGMENT, 1);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 0, ring ? ring->desc.ring->looks_buffer : pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 1, pool->flipbooks);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 2, pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 3, group->sprites > 0 ? list->fragment : pool->frames);
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 4, group->sprites > 0 ? list->blend : pool->frames);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fragment_block, sizeof fragment_block);
	const uint32_t instances = (ring ? ring->count : 0u) + (sprites ? list->instances : 0u);
	Aeron_DrawInstanced(pass, 6u, instances, 0);
	Aeron_EndRenderPass(pass);
	return 1;
}

int AeronSceneExplosionsFx_Draw(AeronScene3D* s, AeronCommandBuffer* cmd) {
	if (!AeronSceneSixwayFx_Wanted(s) && !AeronSceneParticlesFx_Wanted(s))
		return 1;
	AeronSceneExplosionsFx* fx = fx_of(s);
	if (!fx || !fx_create(fx))
		return 1;
	const AeronSceneCamera* cam = &s->camera;
	if (!Aeron_DepthTargetGetTexture(s->depth_rt) || !fx_targets(fx, cam->viewport.width, cam->viewport.height) ||
		!fx_composite_pipeline(s, fx))
		return 1;
	AeronSceneSixwayList list;
	if (!AeronSceneSixwayFx_Fill(s, cmd, &list))
		return 0;
	/* the groups: the sprites with the first ring of their pool, or without sprites the first ring; then the
	 * other rings, each on its own */
	ExplosionsGroup              groups[1 + AERON_SCENE_MAX_PARTICLE_RINGS];
	int                          group_count = 0;
	const AeronSceneParticlesFx* particles   = s->particles_fx;
	const int                    rings       = AeronSceneParticlesFx_Wanted(s) ? particles->count : 0;
	if (list.count > 0)
		groups[group_count++] = (ExplosionsGroup) { list.pool, NULL, list.count };
	for (int i = 0; i < rings; ++i) {
		const PartDraw* ring = &particles->list[i];
		if (!AeronSceneParticlesInternal_InView(s, ring))
			continue;
		if (group_count == 1 && !groups[0].ring && groups[0].pool == ring->desc.ring->pool)
			groups[0].ring = ring;
		else
			groups[group_count++] = (ExplosionsGroup) { ring->desc.ring->pool, ring, 0 };
	}
	int particles_drawn = 0;
	for (int g = 0; g < group_count; ++g) {
		if (!group_sort(s, fx, cmd, &groups[g], &list) || !group_draw(s, fx, cmd, &groups[g], &list, g == 0))
			return 0;
		particles_drawn |= groups[g].ring != NULL;
	}
	if (group_count == 0)
		return 1;
	/* When the view drew volume effects, merge their layer with the image's layer, so that what is drawn later
	 * reads both. */
	AeronTexture* volumes = AeronSceneVolumeFx_MarchedLayer(s);
	if (volumes) {
		AeronRenderPass* merge = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
			.color_target   = fx->merged_rt,
			.viewport       = { 0, 0, fx->w, fx->h },
			.command_buffer = cmd,
			.debug_label    = "Explosion and volume layers",
		});
		if (!merge)
			return 0;
		float block[4], camera[4];
		AeronSceneVolumeFx_LayerGPU(s, block, camera);
		const float u[4] = { block[0] > 0.0f ? block[0] : 1.0f, 0.0f, 0.0f, 0.0f };
		Aeron_BindGraphicsPipeline(merge, fx->merge_pipe);
		Aeron_BindStorageTexture(merge, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->layer_rt));
		Aeron_BindStorageTexture(merge, AERON_SHADER_STAGE_FRAGMENT, 1, volumes);
		Aeron_BindUniformData(merge, AERON_SHADER_STAGE_FRAGMENT, 0, u, sizeof u);
		AeronSceneFullscreen_Draw(merge, NULL);
		Aeron_EndRenderPass(merge);
		fx->merged = 1;
	}
	/* the composite's scissor: around the sprites, or the whole view where particles may be */
	fx->rect  = particles_drawn || list.count == 0 ? cam->viewport : list.rect;
	fx->drawn = 1;
	return 1;
}

void AeronSceneExplosionsFx_Composite(AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass) {
	AeronSceneExplosionsFx* fx = s->explosions_fx;
	if (!fx || !fx->drawn || !fx->composite_pipe)
		return;
	/* the image is the viewport's size: uv as it is, and no clamp below the far edges */
	const float uv_scale[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	Aeron_GpuDebugPush(cmd, "Explosions composite");
	Aeron_BindGraphicsPipeline(pass, fx->composite_pipe);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->color_rt), fx->point);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, uv_scale, sizeof uv_scale);
	Aeron_SetScissor(pass, &fx->rect);
	AeronSceneFullscreen_Draw(pass, NULL);
	Aeron_SetScissor(pass, &s->camera.viewport);
	Aeron_GpuDebugPop(cmd);
}

AeronTexture* AeronSceneExplosionsFx_Layer(const AeronScene3D* s) {
	const AeronSceneExplosionsFx* fx = s->explosions_fx;
	if (!fx || !fx->drawn)
		return NULL;
	AeronRenderTarget* rt = fx->merged ? fx->merged_rt : fx->layer_rt;
	return rt ? Aeron_RenderTargetGetTexture(rt) : NULL;
}

int AeronSceneExplosionsFx_MergedLayer(const AeronScene3D* s) {
	return s->explosions_fx && s->explosions_fx->drawn && s->explosions_fx->merged;
}
