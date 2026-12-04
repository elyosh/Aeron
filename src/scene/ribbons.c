/*
 * Ribbons (aeron/scene/ribbons.h).
 *
 * AeronScene_AddRibbon copies a ribbon's points into the frame's list of
 * vertices: two triangles between each pair of neighbouring points, six
 * vertices, each with its point, that point's neighbours and its side, so
 * that the vertex shader puts it across the line from each view's camera
 * (scene_ribbon.vert). Each vertex also carries its frame's crop in the
 * pool's flat array, the crop's place in the picture, and the picture's
 * size, so ribbons of any picture of a pool are drawn together.
 *
 * The list is uploaded once a frame, before the render passes. Each view
 * draws its ribbons in one draw per run of ribbons of the same pool that it
 * draws: after the transparent meshes, before the overlay billboards. In the
 * depth prepass, they stamp the camera's motion into the velocity buffer
 * where they're at least half opaque (scene_ribbon_vel).
 */

#include "flipbook_pool_internal.h"
#include "internal.h"

#include "aeron/log.h"
#include "aeron/scene/ribbons.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RIBBONS_LOG "aeron.ribbons"

/* RibbonVertex in scene_ribbon.hlsli */
typedef struct RibbonVertex {
	float pos[3], before[3], after[3];
	/* x the side (-1 or 1), y half the width, z where the point is along the picture */
	float edge[3];
	float color[4];
	/* the frame's crop and box, as the pool has them (FlipbookFrameGPU), and its picture's size */
	float crop[4], box[4];
	float size[2];
} RibbonVertex;

/* RibbonVS in scene_ribbon.vert.hlsl */
typedef struct RibbonVS {
	float            view_proj[16];
	float            camera[4];
	AeronSceneFogGPU fog;
} RibbonVS;

/* RibbonFS in scene_ribbon.frag.hlsl */
typedef struct RibbonFS {
	float            pages[4];
	AeronSceneFogGPU fog;
} RibbonFS;

/* RibbonVelVS in scene_ribbon_vel.vert.hlsl */
typedef struct RibbonVelVS {
	float view_proj[16], unjittered_view_proj[16], prev_view_proj[16];
	float params[4], camera[4];
} RibbonVelVS;

typedef char RibbonVSFits[sizeof(RibbonVS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];
typedef char RibbonFSFits[sizeof(RibbonFS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];
typedef char RibbonVelVSFits[sizeof(RibbonVelVS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];

/* A ribbon of the frame: its vertices in the list, its pool and its views. */
typedef struct RibbonDraw {
	const AeronFlipbookPool* pool;
	uint32_t                 first, count;
	uint32_t                 view_mask;
} RibbonDraw;

typedef struct AeronSceneRibbonsFx {
	RibbonVertex* vertices;
	uint32_t      vertex_count, vertex_capacity;
	RibbonDraw*   draws;
	int           draw_count, draw_capacity;
	/* the vertices uploaded for this frame's draws */
	uint32_t uploaded;
	/* GPU objects, made at the first frame with ribbons; `failed` turns the ribbons off for good */
	int                    tried, failed;
	AeronShader *          vs, *fs, *vel_vs, *vel_fs;
	AeronGraphicsPipeline *pipe, *vel_pipe, *temporal_vel_pipe;
	AeronSampler*          sampler;
	AeronBuffer*           vb;
	uint32_t               vb_bytes;
} AeronSceneRibbonsFx;

static AeronSceneRibbonsFx* fx_of(AeronScene3D* s) {
	if (!s->ribbons_fx)
		s->ribbons_fx = calloc(1, sizeof *s->ribbons_fx);
	return s->ribbons_fx;
}

void AeronSceneRibbonsFx_Begin(AeronScene3D* s) {
	if (s->ribbons_fx) {
		s->ribbons_fx->vertex_count = 0;
		s->ribbons_fx->draw_count   = 0;
		s->ribbons_fx->uploaded     = 0;
	}
}

static int grow(void** data, uint32_t* capacity, uint32_t needed, size_t size) {
	if (needed <= *capacity)
		return 1;
	uint32_t n = *capacity ? *capacity : 1024u;
	while (n < needed)
		n *= 2u;
	void* grown = realloc(*data, (size_t)n * size);
	if (!grown)
		return 0;
	*data     = grown;
	*capacity = n;
	return 1;
}

int AeronScene_AddRibbon(AeronScene3D* s, const AeronSceneRibbonDesc* d) {
	AeronSceneRibbonsFx* fx = s ? fx_of(s) : NULL;
	if (!fx || fx->failed || !d || !d->points || d->point_count < 2 || d->point_count > AERON_SCENE_RIBBON_MAX_POINTS ||
		!AeronFlipbookPool_IsFlat(d->pool, d->flipbook) || d->picture < 0 ||
		d->picture >= AeronFlipbookPool_FrameCount(d->pool, d->flipbook))
		return 0;
	for (int i = 0; i < d->point_count; ++i) {
		const AeronSceneRibbonPoint* p = &d->points[i];
		for (int t = 0; t < 3; ++t)
			if (!isfinite(p->pos[t]))
				return 0;
		for (int c = 0; c < 4; ++c)
			if (!isfinite(p->color[c]))
				return 0;
		if (!isfinite(p->half_width) || !isfinite(p->v))
			return 0;
	}
	const uint32_t count = 6u * (uint32_t)(d->point_count - 1);
	uint32_t       draw_capacity = (uint32_t)fx->draw_capacity;
	if (!grow((void**)&fx->vertices, &fx->vertex_capacity, fx->vertex_count + count, sizeof *fx->vertices) ||
		!grow((void**)&fx->draws, &draw_capacity, (uint32_t)fx->draw_count + 1u, sizeof *fx->draws))
		return 0;
	fx->draw_capacity = (int)draw_capacity;
	const FlipbookFrameGPU* frame = &d->pool->frame_crops[d->pool->books[d->flipbook].first_frame + d->picture];
	/* a ribbon's colour is shown as the scene's unlit images are */
	const float image_radiance = AeronScene_EmissiveScale() * s->image_radiance;
	/* the two triangles between points k and k + 1: their vertices' points and sides */
	static const int  at[6]   = { 0, 0, 1, 0, 1, 1 };
	static const float side[6] = { -1.0f, 1.0f, 1.0f, -1.0f, 1.0f, -1.0f };
	RibbonVertex*      out     = &fx->vertices[fx->vertex_count];
	for (int k = 0; k + 1 < d->point_count; ++k)
		for (int v = 0; v < 6; ++v) {
			const int                    i = k + at[v];
			const AeronSceneRibbonPoint* p = &d->points[i];
			RibbonVertex*                o = out++;
			memcpy(o->pos, p->pos, sizeof o->pos);
			memcpy(o->before, d->points[i > 0 ? i - 1 : i].pos, sizeof o->before);
			memcpy(o->after, d->points[i + 1 < d->point_count ? i + 1 : i].pos, sizeof o->after);
			o->edge[0] = side[v];
			o->edge[1] = fmaxf(p->half_width, 0.0f);
			o->edge[2] = p->v;
			for (int c = 0; c < 3; ++c)
				o->color[c] = fmaxf(p->color[c], 0.0f) * image_radiance;
			o->color[3] = fminf(fmaxf(p->color[3], 0.0f), 1.0f);
			memcpy(o->crop, frame->crop, sizeof o->crop);
			memcpy(o->box, frame->box, sizeof o->box);
			o->size[0] = frame->time[1];
			o->size[1] = frame->time[2];
		}
	RibbonDraw* draw = &fx->draws[fx->draw_count++];
	draw->pool       = d->pool;
	draw->first      = fx->vertex_count;
	draw->count      = count;
	draw->view_mask  = d->view_mask;
	fx->vertex_count += count;
	return 1;
}

static AeronGraphicsPipeline* ribbon_pipeline(AeronScene3D* s, AeronShader* vs, AeronShader* fs, int velocity_targets) {
	const struct {
		AeronVertexFormat format;
		size_t            offset;
	} fields[] = {
		{ AERON_VERTEX_FORMAT_FLOAT3, offsetof(RibbonVertex, pos) },
		{ AERON_VERTEX_FORMAT_FLOAT3, offsetof(RibbonVertex, before) },
		{ AERON_VERTEX_FORMAT_FLOAT3, offsetof(RibbonVertex, after) },
		{ AERON_VERTEX_FORMAT_FLOAT3, offsetof(RibbonVertex, edge) },
		{ AERON_VERTEX_FORMAT_FLOAT4, offsetof(RibbonVertex, color) },
		{ AERON_VERTEX_FORMAT_FLOAT4, offsetof(RibbonVertex, crop) },
		{ AERON_VERTEX_FORMAT_FLOAT4, offsetof(RibbonVertex, box) },
		{ AERON_VERTEX_FORMAT_FLOAT2, offsetof(RibbonVertex, size) },
	};

	enum { FIELDS = sizeof fields / sizeof fields[0] };

	AeronVertexAttributeDesc attrs[FIELDS];
	for (uint32_t i = 0; i < FIELDS; ++i)
		attrs[i] = (AeronVertexAttributeDesc) {
			.location = i, .buffer_slot = 0, .format = fields[i].format, .offset = (uint32_t)fields[i].offset
		};
	AeronVertexBufferLayoutDesc vbd = { .slot = 0, .stride = (uint32_t)sizeof(RibbonVertex) };
	AeronColorTargetStateDesc   cts[3];
	memset(cts, 0, sizeof cts);
	uint32_t targets = 1;
	if (velocity_targets) {
		/* as the billboards' velocity: the normal G-buffer masked off, the velocity, and with the temporal
		 * pass, its depth target masked off */
		cts[0].format                        = AERON_TEXTURE_FORMAT_R16G16_SNORM;
		cts[0].blend.color_write_mask_enable = 1;
		cts[0].blend.color_write_mask        = 0x0;
		cts[1].format                        = AERON_TEXTURE_FORMAT_R16G16_FLOAT;
		if (velocity_targets == 3) {
			cts[2].format                        = AERON_TEXTURE_FORMAT_R32_FLOAT;
			cts[2].blend.color_write_mask_enable = 1;
			cts[2].blend.color_write_mask        = 0x0;
		}
		targets = (uint32_t)velocity_targets;
	} else {
		/* premultiplied over */
		cts[0].format = s->color_format;
		cts[0].blend  = (AeronBlendStateDesc) { .enabled   = 1,
												.src_color = AERON_BLEND_ONE,
												.dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
												.color_op  = AERON_BLEND_OP_ADD,
												.src_alpha = AERON_BLEND_ONE,
												.dst_alpha = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
												.alpha_op  = AERON_BLEND_OP_ADD };
	}
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader       = vs,
		.fragment_shader     = fs,
		.primitive_type      = AERON_PRIMITIVE_TRIANGLES,
		.cull_mode           = AERON_CULL_NONE,
		.vertex_buffers      = &vbd,
		.vertex_buffer_count = 1,
		.attributes          = attrs,
		.attribute_count     = FIELDS,
		.depth_format        = AERON_TEXTURE_FORMAT_D32_FLOAT,
		/* reverse-Z: tested against the scene's depth, never written */
		.depth              = { .depth_test = 1, .depth_write = 0, .compare = AERON_COMPARE_GREATER_EQUAL },
		.color_target_count = targets,
		.color_targets      = cts,
		.sample_count       = velocity_targets ? AERON_SAMPLE_COUNT_1 : s->sample_count,
	});
}

static int fx_create(AeronScene3D* s, AeronSceneRibbonsFx* fx) {
	if (fx->tried)
		return !fx->failed;
	fx->tried = 1;
	/* the vertex shader reads the fog volume; the fragment shader samples the flat array, then reads the
	 * effects' opacity targets */
	fx->vs     = AeronSceneInternal_CompileFogShader("scene_ribbon.vert", AERON_SHADER_STAGE_VERTEX, 0, 1, 0, 1);
	fx->fs     = AeronSceneInternal_CompileFogShader("scene_ribbon.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0,
													 AERON_SCENE_EFFECTS_OPACITY_SLOTS);
	fx->vel_vs = AeronSceneInternal_CompileShader("scene_ribbon_vel.vert", AERON_SHADER_STAGE_VERTEX, 0, 1, 0);
	fx->vel_fs = AeronSceneInternal_CompileShader("scene_ribbon_vel.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	fx->sampler = Aeron_CreateSampler(&(AeronSamplerDesc) {
		.min_filter = AERON_FILTER_LINEAR,
		.mag_filter = AERON_FILTER_LINEAR,
		.mip_filter = AERON_FILTER_LINEAR,
		.address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
		.address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
		.address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
		.max_lod    = 1000.0f,
	});
	if (fx->vs && fx->fs && fx->sampler)
		fx->pipe = ribbon_pipeline(s, fx->vs, fx->fs, 0);
	if (fx->vel_vs && fx->vel_fs) {
		fx->vel_pipe          = ribbon_pipeline(s, fx->vel_vs, fx->vel_fs, 2);
		fx->temporal_vel_pipe = ribbon_pipeline(s, fx->vel_vs, fx->vel_fs, 3);
	}
	if (!fx->pipe) {
		Aeron_LogError(RIBBONS_LOG, "the ribbons' shaders or pipelines can't be made; ribbons aren't drawn");
		fx->failed = 1;
		return 0;
	}
	if (!fx->vel_pipe || !fx->temporal_vel_pipe)
		Aeron_LogWarn(RIBBONS_LOG, "the ribbons' velocity pipelines can't be made; they don't move the motion blur");
	return 1;
}

int AeronScene_PrepareRibbons(AeronScene3D* s) {
	AeronSceneRibbonsFx* fx = s ? fx_of(s) : NULL;
	return fx && fx_create(s, fx);
}

int AeronSceneRibbonsFx_PrepareFrame(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneRibbonsFx* fx = s ? s->ribbons_fx : NULL;
	if (!fx || fx->vertex_count == 0)
		return 1;
	if (!fx_create(s, fx))
		return 0;
	const uint32_t need = fx->vertex_count * (uint32_t)sizeof(RibbonVertex);
	if (!fx->vb || fx->vb_bytes < need) {
		if (fx->vb)
			Aeron_DestroyBuffer(fx->vb);
		uint32_t bytes = fx->vb_bytes ? fx->vb_bytes : 64u * 1024u;
		while (bytes < need)
			bytes *= 2u;
		fx->vb       = Aeron_CreateBuffer(&(AeronBufferDesc) { .size         = bytes,
															   .usage        = AERON_BUFFER_USAGE_VERTEX,
															   .memory_usage = AERON_MEMORY_USAGE_DYNAMIC,
															   .debug_name   = "scene.ribbons.vertices" });
		fx->vb_bytes = fx->vb ? bytes : 0;
	}
	if (!fx->vb || !Aeron_UploadBufferDataCmd(cmd, fx->vb, 0, fx->vertices, need))
		return 0;
	fx->uploaded = fx->vertex_count;
	return 1;
}

static int in_view(const AeronScene3D* s, const RibbonDraw* d) {
	return d->view_mask == 0 || ((d->view_mask >> s->current_view) & 1u);
}

/* Draws the view's ribbons with pipeline `pipe`, one draw for each run of ribbons of the same pool. `fs_block` and
 * `fs_size` are the fragment shader's block, whose first four floats are the pool's `pages`. */
static void draw_runs(AeronScene3D* s, AeronSceneRibbonsFx* fx, AeronRenderPass* pass, void* fs_block,
					  size_t fs_size) {
	Aeron_BindVertexBuffer(pass, 0, fx->vb, 0);
	const AeronFlipbookPool* bound = NULL;
	uint32_t                 first = 0, count = 0;
	for (int i = 0; i <= fx->draw_count; ++i) {
		const RibbonDraw* d   = i < fx->draw_count ? &fx->draws[i] : NULL;
		const int         use = d && in_view(s, d) && d->pool && d->pool->flat;
		if (use && d->pool == bound && count && d->first == first + count) {
			count += d->count;
			continue;
		}
		if (count)
			Aeron_Draw(pass, count, first);
		count = 0;
		if (!use)
			continue;
		if (d->pool != bound) {
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, d->pool->flat, fx->sampler);
			float* pages = (float*)fs_block;
			pages[0]     = 1.0f / (float)d->pool->flat_size;
			Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, fs_block, (uint32_t)fs_size);
			bound = d->pool;
		}
		first = d->first;
		count = d->count;
	}
}

void AeronSceneRibbonsFx_Draw(AeronScene3D* s, AeronRenderPass* pass) {
	AeronSceneRibbonsFx* fx = s ? s->ribbons_fx : NULL;
	if (!fx || !pass || !fx->pipe || !fx->vb || fx->uploaded == 0 || fx->uploaded != fx->vertex_count)
		return;
	Aeron_BindGraphicsPipeline(pass, fx->pipe);
	RibbonVS vu;
	memset(&vu, 0, sizeof vu);
	memcpy(vu.view_proj, s->jittered_view_proj, sizeof vu.view_proj);
	memcpy(vu.camera, s->camera.pos, sizeof s->camera.pos);
	AeronSceneInternal_FogGPU(s, &vu.fog);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &vu, sizeof vu);
	AeronSceneFogVolume_Bind(s, pass, AERON_SHADER_STAGE_VERTEX);
	AeronSceneEffects_BindOpacity(s, pass, AERON_SHADER_STAGE_FRAGMENT, 0);
	RibbonFS fu;
	memset(&fu, 0, sizeof fu);
	AeronSceneEffects_OpacityGPU(s, &fu.fog);
	draw_runs(s, fx, pass, &fu, sizeof fu);
}

void AeronSceneRibbonsFx_DrawVelocity(AeronScene3D* s, AeronRenderPass* pass) {
	AeronSceneRibbonsFx* fx = s ? s->ribbons_fx : NULL;
	AeronGraphicsPipeline* pipe = fx ? (s->temporal_active ? fx->temporal_vel_pipe : fx->vel_pipe) : NULL;
	if (!pipe || !pass || !fx->vb || fx->uploaded == 0 || fx->uploaded != fx->vertex_count)
		return;
	Aeron_BindGraphicsPipeline(pass, pipe);
	RibbonVelVS vu;
	memset(&vu, 0, sizeof vu);
	memcpy(vu.view_proj, s->jittered_view_proj, sizeof vu.view_proj);
	memcpy(vu.unjittered_view_proj, s->unjittered_view_proj, sizeof vu.unjittered_view_proj);
	memcpy(vu.prev_view_proj, s->mb_prev_view_proj, sizeof vu.prev_view_proj);
	vu.params[0] = s->temporal_active || s->post.mb_camera_blur ? 1.0f : 0.0f;
	memcpy(vu.camera, s->camera.pos, sizeof s->camera.pos);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &vu, sizeof vu);
	float pages[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	draw_runs(s, fx, pass, pages, sizeof pages);
}

void AeronSceneRibbonsFx_Release(AeronScene3D* s) {
	AeronSceneRibbonsFx* fx = s ? s->ribbons_fx : NULL;
	if (!fx)
		return;
	AeronGraphicsPipeline* pipes[] = { fx->pipe, fx->vel_pipe, fx->temporal_vel_pipe };
	for (size_t i = 0; i < sizeof pipes / sizeof pipes[0]; ++i)
		if (pipes[i])
			Aeron_DestroyGraphicsPipeline(pipes[i]);
	AeronShader* shaders[] = { fx->vs, fx->fs, fx->vel_vs, fx->vel_fs };
	for (size_t i = 0; i < sizeof shaders / sizeof shaders[0]; ++i)
		if (shaders[i])
			Aeron_DestroyShader(shaders[i]);
	if (fx->sampler)
		Aeron_DestroySampler(fx->sampler);
	if (fx->vb)
		Aeron_DestroyBuffer(fx->vb);
	free(fx->vertices);
	free(fx->draws);
	free(fx);
	s->ribbons_fx = NULL;
}
