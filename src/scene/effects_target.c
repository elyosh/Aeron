/* The effects' shared colour target and opacity targets.
 *
 * The sprites and the particles draw their colour into one colour target for each scene, at the view's size, each
 * over what is there: the sprites farthest first, then the particles farthest first. Whichever draws first in the
 * view clears it. One composite then blends it over the scene in the forward pass, after the volume effects': over
 * the whole view when particles were drawn, and otherwise over the rectangle around the sprites. With the colour
 * already multiplied by the opacity, "over" is associative, so this gives what blending each kind over the scene
 * in turn would.
 *
 * Each kind of effect (the volume effects, the sprites and the particles) draws an opacity target beside its colour:
 * for each pixel, where its effects along the view ray start and end, and how opaque they are
 * (scene_effects_opacity.hlsli). A shader drawn after a kind reads its target to fade behind its effects: the sprites
 * read the volume effects', the particles the volume effects' and the sprites', and the shaders drawn after every
 * effect, such as lasers, billboards, transparent and emissive meshes and the lens flares, read all three. They
 * combine them as the targets' blends would: the nearest start, the farthest end, and the opacities combined.
 *
 * Each kind has a slot. A slot holds its kind's target once the kind has finished drawing in this view, and a
 * placeholder before that, or when the kind drew nothing. The fog's block says which slots hold a target. So a kind
 * never reads the target it draws into. */

#include "internal.h"

#include "aeron/log.h"

#include <stdlib.h>
#include <string.h>

enum { SLOT_VOLUMES, SLOT_SPRITES, SLOT_PARTICLES, SLOT_COUNT };

#define EFFECTS_LOG "aeron.effects"

/* A scene's shared colour target and its composite, and what the effects share. */
typedef struct AeronSceneEffectsTarget {
	AeronRenderTarget* color_rt;
	int                w, h;
	/* the samplers and full-screen shaders, made once (shared_objects) */
	AeronSceneEffectsShared shared;
	int                     tried, failed;
	/* the composite: scene_volume_composite.frag, for the forward pass's format and samples */
	AeronGraphicsPipeline* composite_pipe;
	AeronTextureFormat     composite_format;
	AeronSampleCount       composite_samples;
	/* this view: whether a kind drew into the colour target, and the rectangle it covers, in the forward pass's
	 * pixels */
	int        drawn;
	AeronRectI rect;
} AeronSceneEffectsTarget;

/* A 1 x 1 opacity target that nothing reads, for the slots without one: the shaders that can read the slots always
 * have each one bound. */
static AeronTexture* s_placeholder;

static void placeholder_release(void) {
	if (s_placeholder)
		Aeron_DestroyTexture(s_placeholder);
	s_placeholder = NULL;
}

static AeronTexture* placeholder(void) {
	if (!s_placeholder) {
		Aeron_AddRenderShutdownHook(placeholder_release);
		s_placeholder = Aeron_CreateTexture(&(AeronTextureDesc) {
			.width      = 1,
			.height     = 1,
			.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			/* read as a storage texture only, as the opacity targets are; SDL refuses a texture both sampled and
			 * read as a graphics storage texture */
			.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
			.debug_name = "effects' opacity placeholder",
		});
	}
	return s_placeholder;
}

/* The target that slot `slot` holds in this view, or NULL when it holds the placeholder. */
static AeronTexture* slot_target(const AeronScene3D* s, int slot) {
	switch (slot) {
	case SLOT_VOLUMES:
		return AeronSceneVolumeFx_Opacity(s);
	case SLOT_SPRITES:
		return AeronSceneSpritesFx_Opacity(s);
	default:
		return AeronSceneParticlesFx_Opacity(s);
	}
}

void AeronSceneEffects_OpacityGPU(const AeronScene3D* s, AeronSceneFogGPU* out) {
	memset(out->effects_opacity, 0, sizeof out->effects_opacity);
	memset(out->effects_opacity_camera, 0, sizeof out->effects_opacity_camera);
	memset(out->effects_opacity_slots, 0, sizeof out->effects_opacity_slots);
	for (int t = 0; t < 3; ++t)
		out->effects_opacity_camera[t] = s->camera.pos[t];
	int any = 0;
	for (int slot = 0; slot < SLOT_COUNT; ++slot) {
		const int held                 = slot_target(s, slot) != NULL;
		out->effects_opacity_slots[slot] = held ? 1.0f : 0.0f;
		any |= held;
	}
	if (!any)
		return;
	/* the volume effects' target is at the march's resolution, the others at the render's */
	out->effects_opacity[0] = (float)AeronSceneVolumeFx_MarchBlock(s);
	out->effects_opacity[1] = (float)s->camera.viewport.x;
	out->effects_opacity[2] = (float)s->camera.viewport.y;
	out->effects_opacity[3] = 1.0f;
}

void AeronSceneEffects_BindOpacity(const AeronScene3D* s, AeronRenderPass* pass, AeronShaderStage stage,
								   uint32_t first_slot) {
	for (int slot = 0; slot < SLOT_COUNT; ++slot) {
		AeronTexture* target = slot_target(s, slot);
		if (!target)
			target = placeholder();
		if (target)
			Aeron_BindStorageTexture(pass, stage, first_slot + (uint32_t)slot, target);
	}
}

void AeronSceneEffects_BindOpacityCompute(const AeronScene3D* s, AeronComputePass* pass, uint32_t first_slot) {
	for (int slot = 0; slot < SLOT_COUNT; ++slot) {
		AeronTexture* target = slot_target(s, slot);
		if (!target)
			target = placeholder();
		if (target)
			Aeron_BindComputeStorageTexture(pass, first_slot + (uint32_t)slot, target);
	}
}

/* ---- the shared colour target ---- */

static AeronSceneEffectsTarget* target_of(AeronScene3D* s) {
	if (!s->effects_target)
		s->effects_target = (AeronSceneEffectsTarget*)calloc(1, sizeof(AeronSceneEffectsTarget));
	return s->effects_target;
}

void AeronSceneEffects_Prepare(AeronScene3D* s) {
	if (s->effects_target)
		s->effects_target->drawn = 0;
}

AeronRenderTarget* AeronSceneEffects_ColorTarget(AeronScene3D* s, int* clear) {
	AeronSceneEffectsTarget* et = target_of(s);
	const int                w  = s->camera.viewport.width, h = s->camera.viewport.height;
	if (!et || w <= 0 || h <= 0)
		return NULL;
	if (!et->color_rt || et->w != w || et->h != h) {
		if (et->color_rt)
			Aeron_DestroyRenderTarget(et->color_rt);
		et->color_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, w, h, "effects");
		et->w = w, et->h = h;
		et->drawn = 0;
	}
	if (clear)
		*clear = !et->drawn;
	return et->color_rt;
}

void AeronSceneEffects_ColorDrawn(AeronScene3D* s, const AeronRectI* rect) {
	AeronSceneEffectsTarget* et = s->effects_target;
	if (!et)
		return;
	const AeronRectI r = rect ? *rect : s->camera.viewport;
	if (!et->drawn) {
		et->rect  = r;
		et->drawn = 1;
		return;
	}
	const int x0 = r.x < et->rect.x ? r.x : et->rect.x, y0 = r.y < et->rect.y ? r.y : et->rect.y;
	const int x1 = r.x + r.width > et->rect.x + et->rect.width ? r.x + r.width : et->rect.x + et->rect.width;
	const int y1 = r.y + r.height > et->rect.y + et->rect.height ? r.y + r.height : et->rect.y + et->rect.height;
	et->rect = (AeronRectI) { x0, y0, x1 - x0, y1 - y0 };
}

/* The samplers and full-screen shaders that the effects share, made the first time one asks. */
static int shared_objects(AeronSceneEffectsTarget* et) {
	if (et->tried)
		return !et->failed;
	et->tried                  = 1;
	AeronSceneEffectsShared* o = &et->shared;
	o->quad_vs      = AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert", AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	o->composite_fs = AeronSceneInternal_CompileShader("scene_volume_composite.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	o->linear       = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
																.mag_filter = AERON_FILTER_LINEAR,
																.mip_filter = AERON_FILTER_LINEAR,
																.address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																.address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																.address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
																.max_lod    = 1000.0f });
	o->point        = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_NEAREST,
																.mag_filter = AERON_FILTER_NEAREST,
																.mip_filter = AERON_FILTER_NEAREST,
																.address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																.address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																.address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	et->failed      = !o->quad_vs || !o->composite_fs || !o->linear || !o->point;
	if (et->failed)
		Aeron_LogError(EFFECTS_LOG, "the effects' shared samplers and shaders can't be made; the effects aren't drawn");
	return !et->failed;
}

const AeronSceneEffectsShared* AeronSceneEffects_Shared(AeronScene3D* s) {
	AeronSceneEffectsTarget* et = target_of(s);
	return et && shared_objects(et) ? &et->shared : NULL;
}

AeronBlendStateDesc AeronSceneEffects_BlendOver(void) {
	return (AeronBlendStateDesc) { .enabled   = 1,
								   .src_color = AERON_BLEND_ONE,
								   .dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
								   .color_op  = AERON_BLEND_OP_ADD,
								   .src_alpha = AERON_BLEND_ONE,
								   .dst_alpha = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
								   .alpha_op  = AERON_BLEND_OP_ADD };
}

AeronGraphicsPipeline* AeronSceneEffects_CreatePipeline(AeronShader* vs, AeronShader* fs) {
	if (!vs || !fs)
		return NULL;
	/* the colour "over"; the opacity target: the nearest start and the farthest end with MAX, the opacity "under" */
	const AeronColorTargetStateDesc targets[2] = {
		{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, AeronSceneEffects_BlendOver() },
		{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		  { .enabled   = 1,
			.src_color = AERON_BLEND_ONE,
			.dst_color = AERON_BLEND_ONE,
			.color_op  = AERON_BLEND_OP_MAX,
			.src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
			.dst_alpha = AERON_BLEND_ONE,
			.alpha_op  = AERON_BLEND_OP_ADD } },
	};
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader      = vs,
		.fragment_shader    = fs,
		.primitive_type     = AERON_PRIMITIVE_TRIANGLES,
		.cull_mode          = AERON_CULL_NONE,
		.color_target_count = 2,
		.color_targets      = targets,
		.sample_count       = AERON_SAMPLE_COUNT_1,
	});
}

AeronGraphicsPipeline* AeronSceneEffects_CreateVelocityPipeline(AeronShader* vs, AeronShader* fs,
																AeronPrimitiveType primitive, int targets) {
	if (!vs || !fs)
		return NULL;
	AeronColorTargetStateDesc cts[3]     = { 0 };
	cts[0].format                        = AERON_TEXTURE_FORMAT_R16G16_SNORM;
	cts[0].blend.color_write_mask_enable = 1;
	cts[0].blend.color_write_mask        = 0x0;
	cts[1].format                        = AERON_TEXTURE_FORMAT_R16G16_FLOAT;
	cts[2].format                        = AERON_TEXTURE_FORMAT_R32_FLOAT;
	cts[2].blend.color_write_mask_enable = 1;
	cts[2].blend.color_write_mask        = 0x0;
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader      = vs,
		.fragment_shader    = fs,
		.primitive_type     = primitive,
		.cull_mode          = AERON_CULL_NONE,
		.depth_format       = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.depth              = { .depth_test = 1, .depth_write = 0, .compare = AERON_COMPARE_GREATER_EQUAL },
		.color_target_count = (uint32_t)targets,
		.color_targets      = cts,
		.sample_count       = AERON_SAMPLE_COUNT_1,
	});
}

/* The composite's pipeline, for the forward pass's format and samples. */
static int composite_pipeline(const AeronScene3D* s, AeronSceneEffectsTarget* et) {
	if (!shared_objects(et))
		return 0;
	if (et->composite_pipe && et->composite_format == s->color_format && et->composite_samples == s->sample_count)
		return 1;
	if (et->composite_pipe)
		Aeron_DestroyGraphicsPipeline(et->composite_pipe);
	/* premultiplied "over"; the target's alpha is kept */
	const AeronBlendStateDesc blend = { .enabled   = 1,
										.src_color = AERON_BLEND_ONE,
										.dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
										.color_op  = AERON_BLEND_OP_ADD,
										.src_alpha = AERON_BLEND_ZERO,
										.dst_alpha = AERON_BLEND_ONE,
										.alpha_op  = AERON_BLEND_OP_ADD };
	et->composite_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader   = et->shared.quad_vs,
		.fragment_shader = et->shared.composite_fs,
		.color_format    = s->color_format,
		.depth_format    = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.blend           = blend,
		.sample_count    = s->sample_count,
	});
	et->composite_format  = s->color_format;
	et->composite_samples = s->sample_count;
	if (!et->composite_pipe)
		Aeron_LogError(EFFECTS_LOG, "the effects' composite pipeline can't be made");
	return et->composite_pipe != NULL;
}

int AeronSceneEffects_PrepareComposite(AeronScene3D* s) {
	AeronSceneEffectsTarget* et = target_of(s);
	return et && composite_pipeline(s, et);
}

void AeronSceneEffects_Composite(AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass) {
	AeronSceneEffectsTarget* et = s->effects_target;
	if (!et || !et->drawn || !et->color_rt || !composite_pipeline(s, et))
		return;
	/* the target is the viewport's size: uv as it is, and no clamp below the far edges */
	const float uv_scale[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	Aeron_GpuDebugPush(cmd, "Effects composite");
	Aeron_BindGraphicsPipeline(pass, et->composite_pipe);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(et->color_rt),
							 et->shared.point);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, uv_scale, sizeof uv_scale);
	Aeron_SetScissor(pass, &et->rect);
	AeronSceneFullscreen_Draw(pass, NULL);
	Aeron_SetScissor(pass, &s->camera.viewport);
	Aeron_GpuDebugPop(cmd);
}

void AeronSceneEffects_Release(AeronScene3D* s) {
	AeronSceneEffectsTarget* et = s ? s->effects_target : NULL;
	if (!et)
		return;
	if (et->color_rt)
		Aeron_DestroyRenderTarget(et->color_rt);
	if (et->composite_pipe)
		Aeron_DestroyGraphicsPipeline(et->composite_pipe);
	if (et->shared.quad_vs)
		Aeron_DestroyShader(et->shared.quad_vs);
	if (et->shared.composite_fs)
		Aeron_DestroyShader(et->shared.composite_fs);
	if (et->shared.linear)
		Aeron_DestroySampler(et->shared.linear);
	if (et->shared.point)
		Aeron_DestroySampler(et->shared.point);
	free(et);
	s->effects_target = NULL;
}
