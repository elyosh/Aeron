/*
 * aeron_scene post stack — SSAO chain + motion-blur resolve. The pass
 * topology that sequences these lives in AeronScene_Render
 * (scene3d.c).
 */

#include "internal.h"

#include "aeron/aeron.h"

#include <math.h>
#include <string.h>

/* Blur lengths, sample budgets and tile coverage use this reference height. */
#define AERON_SCENE_MB_REFERENCE_HEIGHT 2160
#define AERON_SCENE_MB_TILE_SIZE 32

/* ---- These structs match the cbuffers of the scene_ssao and scene_mb shaders. ---- */

/* scene_ssao.hlsli describes the fields. */
typedef struct SsaoUniforms {
	float tan_h_half;
	float tan_v_half;
	float near_z;
	float proj_y_offset;
	float radius_view;
	float bias_view;
	float intensity;
	float low_quality;
	float proj_x_offset;
	float min_screen_frac;
	float max_screen_frac;
	float sample_jitter;
	float view_rot[3][4];
	float visibility_params[4];
	float occupancy_rows[3][4];
	float occupancy_dims[4];
	float occupancy_boxes[8][4];
	float gtao_params[4];
} SsaoUniforms; /* 320 B */

typedef struct SsaoBlurUniforms {
	float direction_uv[2];
	float near_z;
	float ao_mode; /* scene_ssao_blur.hlsli describes the modes. */
	float view_texel_scale[2];
	float _pad1[2];
} SsaoBlurUniforms; /* 32 B */

typedef struct SsaoDepthMipsUniforms {
	uint32_t depth_size[2];
	float near_z;
	float tan_h_half;
	float radius_view;
	float min_screen_frac;
	float max_screen_frac;
	float _pad;
	uint32_t mip_width[4];
	uint32_t mip_height[4];
} SsaoDepthMipsUniforms; /* 64 B */

typedef struct SsaoHistoryUniforms {
	float reprojection[16];
	float history_valid;
	float use_motion;
	float max_frames;
	float short_frames;
	float jitter[4];
} SsaoHistoryUniforms; /* 96 B */

typedef struct SsaoDebugUniforms {
	float intensity;
	float power;
	float _pad[2];
} SsaoDebugUniforms;

typedef struct MbReconstructUniforms {
	float shutter_scale;
	float tap_count;
	float max_length_pixels;
	uint32_t low_quality;
	float output_size[2];
	float _pad1[2];
	uint32_t _pad2[2];
	uint32_t direct_velocity;
	uint32_t direct_gather;
} MbReconstructUniforms;

typedef struct MbVelocityVizUniforms {
	float gain;
	uint32_t direct_fsr_motion;
	uint32_t velocity_size[2];
} MbVelocityVizUniforms;

typedef struct MbTileMaxComputeUniforms {
	uint32_t output_size[2];
	uint32_t tile_size;
	uint32_t _pad;
} MbTileMaxComputeUniforms;

typedef struct MbFsrTileMaxUniforms {
	uint32_t render_size[2];
	uint32_t output_size[2];
	uint32_t tile_size;
	uint32_t _pad[3];
} MbFsrTileMaxUniforms;

typedef struct MbTileUniforms {
	float src_texel[2];
	float output_size[2];
	float step_dir[2];
	float _pad[2];
} MbTileUniforms;

/* ---- shared fullscreen pass ---- */

int AeronScenePost_FullscreenMesh(AeronCommandBuffer* cmd, AeronGraphicsPipeline* pipe,
								  AeronRenderTarget* dst, AeronTexture* const* textures,
								  AeronSampler* const* samplers, uint32_t num_binds, const void* uniform,
								  uint32_t uniform_size, const AeronSceneFullscreenMesh* mesh,
								  const float clear_rgba[4], const char* debug_label) {
	if (!cmd || !pipe || !dst) {
		return 0;
	}
	/* A mesh that covers the whole target writes every pixel, so the old
	 * contents can be dropped. Another mesh leaves pixels out, and the
	 * passes that read this target later must not find old data there. */
	const int whole = AeronSceneFullscreen_IsWhole(mesh);
	AeronRenderPass* rp = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
		.color_target = dst,
		.discard_color = whole,
		.clear_color = !whole && clear_rgba,
		.clear_color_rgba = { clear_rgba ? clear_rgba[0] : 0.0f, clear_rgba ? clear_rgba[1] : 0.0f,
							  clear_rgba ? clear_rgba[2] : 0.0f, clear_rgba ? clear_rgba[3] : 0.0f },
		.command_buffer = cmd,
		.debug_label = debug_label,
	});
	if (!rp) {
		return 0;
	}
	Aeron_BindGraphicsPipeline(rp, pipe);
	for (uint32_t i = 0; i < num_binds; ++i) {
		Aeron_BindTextureSampler(rp, AERON_SHADER_STAGE_FRAGMENT, i, textures[i], samplers[i]);
	}
	if (uniform_size) {
		Aeron_BindUniformData(rp, AERON_SHADER_STAGE_FRAGMENT, 0, uniform, uniform_size);
	}
	AeronSceneFullscreen_Draw(rp, mesh);
	Aeron_EndRenderPass(rp);
	return 1;
}

int AeronScenePost_Fullscreen(AeronCommandBuffer* cmd, AeronGraphicsPipeline* pipe, AeronRenderTarget* dst,
							  AeronTexture* const* textures, AeronSampler* const* samplers,
							  uint32_t num_binds, const void* uniform, uint32_t uniform_size,
							  const char* debug_label) {
	return AeronScenePost_FullscreenMesh(cmd, pipe, dst, textures, samplers, num_binds, uniform, uniform_size,
										 NULL, NULL, debug_label);
}

/* ---- fullscreen pipeline factory ---- */

typedef struct PostTarget {
	AeronTextureFormat format;
	uint8_t write_mask;
} PostTarget;

static AeronGraphicsPipeline* post_pipeline_samples(AeronShader* vs, AeronShader* ps,
													const PostTarget* targets, uint32_t num_targets,
													int has_depth, AeronSampleCount sample_count) {
	AeronColorTargetStateDesc cts[3] = { 0 };
	for (uint32_t i = 0; i < num_targets; ++i) {
		cts[i].format = targets[i].format;
		cts[i].blend.color_write_mask_enable = 1;
		cts[i].blend.color_write_mask = targets[i].write_mask;
	}
	return AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader = vs,
		.fragment_shader = ps,
		.depth_format = has_depth ? AERON_TEXTURE_FORMAT_D32_FLOAT : AERON_TEXTURE_FORMAT_UNKNOWN,
		.color_target_count = num_targets,
		.color_targets = cts,
		.sample_count = sample_count,
	});
}

static AeronGraphicsPipeline* post_pipeline(AeronShader* vs, AeronShader* ps, const PostTarget* targets,
											uint32_t num_targets, int has_depth) {
	return post_pipeline_samples(vs, ps, targets, num_targets, has_depth, AERON_SAMPLE_COUNT_1);
}

static int ensure_fullscreen_vs(struct AeronScene3D* s) {
	if (!s->fullscreen_vs) {
		s->fullscreen_vs = AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert",
															AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	}
	return s->fullscreen_vs != NULL;
}

/* 4x4 rotation-noise tile: 16 deterministic-LCG 2D vectors in [-1, 1]
 * (Gram-Schmidt helpers for the SSAO tangent-basis spin; also the MB
 * reconstruct's dither source). */
static void ensure_noise_tex(struct AeronScene3D* s) {
	if (s->ssao_noise_tex) {
		return;
	}
	s->ssao_noise_tex = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width = 4,
		.height = 4,
		.format = AERON_TEXTURE_FORMAT_R32G32_FLOAT,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.debug_name = "scene.ssao_noise",
	});
	if (!s->ssao_noise_tex) {
		Aeron_RequestFatalRendererError("SSAO noise texture creation");
		return;
	}
	float noise[16][2];
	uint32_t state = 0x9E3779B9u; /* golden-ratio seed */
	for (int i = 0; i < 16; i++) {
		state = state * 1103515245u + 12345u;
		uint32_t rx = (state >> 16) & 0x7FFFu;
		state = state * 1103515245u + 12345u;
		uint32_t ry = (state >> 16) & 0x7FFFu;
		noise[i][0] = (float)rx / 16383.5f - 1.0f;
		noise[i][1] = (float)ry / 16383.5f - 1.0f;
	}
	if (!Aeron_UploadTextureData(&(AeronTextureUploadDesc) {
			.texture = s->ssao_noise_tex,
			.width = 4,
			.height = 4,
			.raw_data = noise,
			.raw_size = sizeof noise,
		})) {
		Aeron_DestroyTexture(s->ssao_noise_tex);
		s->ssao_noise_tex = NULL;
		Aeron_RequestFatalRendererError("SSAO noise texture upload");
	}
}

static int ensure_post_samplers(struct AeronScene3D* s) {
	if (!s->post_point_sampler) {
		/* NEAREST + CLAMP for depth/velocity: depth values must not be
		 * filtered (averaging two depths produces a surface that doesn't
		 * exist). */
		s->post_point_sampler = Aeron_CreateSampler(&(AeronSamplerDesc) {
			.min_filter = AERON_FILTER_NEAREST,
			.mag_filter = AERON_FILTER_NEAREST,
			.mip_filter = AERON_FILTER_NEAREST,
			.address_u = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_v = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_w = AERON_ADDRESS_CLAMP_TO_EDGE,
		});
	}
	if (!s->post_linear_sampler) {
		s->post_linear_sampler = Aeron_CreateSampler(&(AeronSamplerDesc) {
			.min_filter = AERON_FILTER_LINEAR,
			.mag_filter = AERON_FILTER_LINEAR,
			.mip_filter = AERON_FILTER_LINEAR,
			.address_u = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_v = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_w = AERON_ADDRESS_CLAMP_TO_EDGE,
		});
	}
	return s->post_point_sampler && s->post_linear_sampler;
}

int AeronScenePost_EnsureSsao(struct AeronScene3D* s) {
	if (s->post_ssao_tried) {
		return s->ssao_pipeline && s->ssao_receiver_local_pipeline && s->ao_rt && s->ao_blur_rt &&
			   s->ssao_depth_mips_pipeline && s->ao_depth_mips && s->ssao_blur_history_pipeline &&
			   s->ssao_blur_lq_history_pipeline;
	}
	s->post_ssao_tried = 1;
	if (!ensure_fullscreen_vs(s) || !ensure_post_samplers(s)) {
		return 0;
	}

	s->ssao_ps = AeronSceneInternal_CompileShader("scene_ssao.frag", AERON_SHADER_STAGE_FRAGMENT, 6, 2, 0);
	s->ssao_receiver_local_ps = AeronSceneInternal_CompileShader("scene_ssao_receiver_local.frag",
																 AERON_SHADER_STAGE_FRAGMENT, 4, 2, 0);
	s->ssao_blur_ps =
		AeronSceneInternal_CompileShader("scene_ssao_blur.frag", AERON_SHADER_STAGE_FRAGMENT, 2, 1, 0);
	s->ssao_blur_lq_ps =
		AeronSceneInternal_CompileShader("scene_ssao_blur_lq.frag", AERON_SHADER_STAGE_FRAGMENT, 2, 1, 0);
	const PostTarget ao = { AERON_TEXTURE_FORMAT_RGBA16_FLOAT, 0xF };
	if (s->ssao_ps) {
		s->ssao_pipeline = post_pipeline(s->fullscreen_vs, s->ssao_ps, &ao, 1, 0);
	}
	if (s->ssao_receiver_local_ps) {
		const PostTarget shadow_only = { AERON_TEXTURE_FORMAT_RGBA16_FLOAT, 0x2 };
		s->ssao_receiver_local_pipeline =
			post_pipeline(s->fullscreen_vs, s->ssao_receiver_local_ps, &shadow_only, 1, 0);
	}
	if (s->ssao_blur_ps) {
		s->ssao_blur_pipeline = post_pipeline(s->fullscreen_vs, s->ssao_blur_ps, &ao, 1, 0);
	}
	if (s->ssao_blur_lq_ps) {
		s->ssao_blur_lq_pipeline = post_pipeline(s->fullscreen_vs, s->ssao_blur_lq_ps, &ao, 1, 0);
	}
	s->ssao_blur_history_ps = AeronSceneInternal_CompileShader("scene_ssao_blur_history.frag",
															   AERON_SHADER_STAGE_FRAGMENT, 5, 2, 0);
	s->ssao_blur_lq_history_ps = AeronSceneInternal_CompileShader("scene_ssao_blur_lq_history.frag",
																  AERON_SHADER_STAGE_FRAGMENT, 5, 2, 0);
	/* The pass writes the visibility, the history and the history's noise
	 * variance. */
	const PostTarget history_targets[3] = { ao, ao, { AERON_TEXTURE_FORMAT_R16_FLOAT, 0x1 } };
	if (s->ssao_blur_history_ps) {
		s->ssao_blur_history_pipeline =
			post_pipeline(s->fullscreen_vs, s->ssao_blur_history_ps, history_targets, 3, 0);
	}
	if (s->ssao_blur_lq_history_ps) {
		s->ssao_blur_lq_history_pipeline =
			post_pipeline(s->fullscreen_vs, s->ssao_blur_lq_history_ps, history_targets, 3, 0);
	}

	/* Half-resolution AO/directional-shadow visibility + ping-pong blur target. */
	s->ao_rt_w = (s->render_w + 1) / 2;
	s->ao_rt_h = (s->render_h + 1) / 2;
	s->ao_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, s->ao_rt_w, s->ao_rt_h,
												"scene.visibility");
	s->ao_blur_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, s->ao_rt_w,
													 s->ao_rt_h, "scene.visibility_blur");
	/* The first level is the size of the visibility targets. */
	s->ssao_depth_mips_pipeline = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name = "scene_ssao_depth_mips.comp",
		.sampler_count = 1,
		.readwrite_storage_texture_count = 4,
		.uniform_buffer_count = 1,
		.thread_count_x = 8,
		.thread_count_y = 8,
		.thread_count_z = 1,
	});
	s->ao_depth_mips = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width = s->ao_rt_w,
		.height = s->ao_rt_h,
		.mip_count = 4,
		.format = AERON_TEXTURE_FORMAT_R32_FLOAT,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
		.debug_name = "scene.ao_depth_mips",
	});

	if (!s->ssao_pipeline || !s->ssao_receiver_local_pipeline || !s->ao_rt || !s->ao_blur_rt ||
		!s->ssao_depth_mips_pipeline || !s->ao_depth_mips || !s->ssao_blur_history_pipeline ||
		!s->ssao_blur_lq_history_pipeline) {
		Aeron_LogError("aeron.scene", "SSAO initialization failed");
		return 0;
	}
	return 1;
}

#ifdef AERON_DEBUG_UI
static int ensure_ssao_debug_pipeline(struct AeronScene3D* s) {
	if (s->post_ssao_debug_tried) {
		return s->ssao_debug_pipeline != NULL;
	}
	s->post_ssao_debug_tried = 1;
	if (!ensure_fullscreen_vs(s) || !ensure_post_samplers(s)) {
		return 0;
	}
	s->ssao_debug_ps =
		AeronSceneInternal_CompileShader("scene_ssao_debug.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	if (s->ssao_debug_ps) {
		const PostTarget color = { s->color_format, 0xF };
		s->ssao_debug_pipeline = post_pipeline(s->fullscreen_vs, s->ssao_debug_ps, &color, 1, 0);
	}
	if (!s->ssao_debug_pipeline) {
		Aeron_LogError("aeron.scene", "SSAO debug visualization initialization failed");
	}
	return s->ssao_debug_pipeline != NULL;
}
#endif

int AeronScenePost_EnsureMb(struct AeronScene3D* s) {
	if (s->post_mb_tried) {
		const int temporal_ok =
			s->temporal_active_mode == AERON_TEMPORAL_OFF || s->mb_velocity_viz_output_pipeline;
		const int high_ok = s->post.mb_quality != 2 ||
							(s->mb_tilemax_compute_pipeline && s->mb_neighbormax_pipeline && s->mb_tile_rt &&
							 s->mb_neighbor_rt &&
							 (s->temporal_active_mode == AERON_TEMPORAL_OFF || s->mb_fsr_tilemax_pipeline));
		return s->mb_reconstruct_pipeline && s->velocity_rt && s->mb_rt && temporal_ok && high_ok;
	}
	s->post_mb_tried = 1;
	if (!ensure_fullscreen_vs(s) || !ensure_post_samplers(s)) {
		return 0;
	}

	s->mb_camera_fill_ps =
		AeronSceneInternal_CompileShader("scene_mb_camera_fill.frag", AERON_SHADER_STAGE_FRAGMENT, 0, 1, 0);
	s->mb_velocity_viz_ps =
		AeronSceneInternal_CompileShader("scene_mb_velocity_viz.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	if (s->temporal_active_mode != AERON_TEMPORAL_OFF) {
		s->mb_fsr_tilemax_pipeline = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
			.name = "scene_mb_fsr_tilemax.comp",
			.readonly_storage_texture_count = 1,
			.readwrite_storage_texture_count = 1,
			.uniform_buffer_count = 1,
			.thread_count_x = 8,
			.thread_count_y = 8,
			.thread_count_z = 1,
		});
	}
	s->mb_tilemax_compute_pipeline = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name = "scene_mb_tilemax.comp",
		.sampler_count = 1,
		.readwrite_storage_texture_count = 1,
		.uniform_buffer_count = 1,
		.thread_count_x = 8,
		.thread_count_y = 8,
		.thread_count_z = 1,
	});
	s->mb_reconstruct_ps =
		AeronSceneInternal_CompileShader("scene_mb_reconstruct.frag", AERON_SHADER_STAGE_FRAGMENT, 5, 1, 0);
	s->mb_neighbormax_ps =
		AeronSceneInternal_CompileShader("scene_mb_neighbormax.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);

	const PostTarget normal_masked = { AERON_TEXTURE_FORMAT_R16G16_SNORM, 0x0 };
	const PostTarget velocity_rw = { AERON_TEXTURE_FORMAT_R16G16_FLOAT, 0x3 };
	const PostTarget color_rw = { s->color_format, 0xF };
	const PostTarget tile_rw = { AERON_TEXTURE_FORMAT_RGBA16_FLOAT, 0xF };
	if (s->mb_camera_fill_ps) {
		const PostTarget fill2[2] = { normal_masked, velocity_rw };
		s->mb_camera_fill_pipeline = post_pipeline(s->fullscreen_vs, s->mb_camera_fill_ps, fill2, 2, 1);
	}
	if (s->mb_velocity_viz_ps) {
		s->mb_velocity_viz_pipeline =
			post_pipeline_samples(s->fullscreen_vs, s->mb_velocity_viz_ps, &color_rw, 1, 1, s->sample_count);
		s->mb_velocity_viz_output_pipeline =
			post_pipeline(s->fullscreen_vs, s->mb_velocity_viz_ps, &color_rw, 1, 0);
	}
	if (s->mb_reconstruct_ps) {
		s->mb_reconstruct_pipeline = post_pipeline(s->fullscreen_vs, s->mb_reconstruct_ps, &color_rw, 1, 0);
	}
	if (s->mb_neighbormax_ps) {
		s->mb_neighbormax_pipeline = post_pipeline(s->fullscreen_vs, s->mb_neighbormax_ps, &tile_rw, 1, 0);
	}

	ensure_noise_tex(s);
	if (!s->velocity_rt) {
		s->velocity_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_R16G16_FLOAT, s->render_w,
														  s->render_h, "scene.velocity");
	}
	s->mb_rt =
		AeronSceneInternal_CreateColorRt(s->color_format, s->output_w, s->output_h, "scene.motion_blur");
	/* Round up so NeighborMax always covers the scaled gather radius. */
	s->mb_tile_size = (s->output_h * AERON_SCENE_MB_TILE_SIZE + AERON_SCENE_MB_REFERENCE_HEIGHT - 1) /
					  AERON_SCENE_MB_REFERENCE_HEIGHT;
	s->mb_tile_w = (s->output_w + s->mb_tile_size - 1) / s->mb_tile_size;
	s->mb_tile_h = (s->output_h + s->mb_tile_size - 1) / s->mb_tile_size;
	s->mb_tile_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width = s->mb_tile_w,
		.height = s->mb_tile_h,
		.format = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage = AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
		.debug_name = "scene.mb_tile",
	});
	s->mb_neighbor_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, s->mb_tile_w,
														 s->mb_tile_h, "scene.mb_neighbor");

	const int temporal_ok =
		s->temporal_active_mode == AERON_TEMPORAL_OFF || s->mb_velocity_viz_output_pipeline;
	const int high_ok =
		s->post.mb_quality != 2 ||
		(s->mb_tilemax_compute_pipeline && s->mb_neighbormax_pipeline && s->mb_tile_rt && s->mb_neighbor_rt &&
		 (s->temporal_active_mode == AERON_TEMPORAL_OFF || s->mb_fsr_tilemax_pipeline));
	if (!s->mb_reconstruct_pipeline || !s->velocity_rt || !s->mb_rt || !temporal_ok || !high_ok) {
		Aeron_LogError("aeron.scene", "motion-blur initialization failed");
		return 0;
	}
	return 1;
}

void AeronScenePost_Release(struct AeronScene3D* s) {
	if (s->ssao_pipeline)
		Aeron_DestroyGraphicsPipeline(s->ssao_pipeline);
	if (s->ssao_receiver_local_pipeline)
		Aeron_DestroyGraphicsPipeline(s->ssao_receiver_local_pipeline);
	if (s->ssao_blur_pipeline)
		Aeron_DestroyGraphicsPipeline(s->ssao_blur_pipeline);
	if (s->ssao_blur_lq_pipeline)
		Aeron_DestroyGraphicsPipeline(s->ssao_blur_lq_pipeline);
	if (s->ssao_ps)
		Aeron_DestroyShader(s->ssao_ps);
	if (s->ssao_receiver_local_ps)
		Aeron_DestroyShader(s->ssao_receiver_local_ps);
	if (s->ssao_blur_ps)
		Aeron_DestroyShader(s->ssao_blur_ps);
	if (s->ssao_blur_lq_ps)
		Aeron_DestroyShader(s->ssao_blur_lq_ps);
	if (s->ao_rt)
		Aeron_DestroyRenderTarget(s->ao_rt);
	if (s->ao_blur_rt)
		Aeron_DestroyRenderTarget(s->ao_blur_rt);
	if (s->ssao_depth_mips_pipeline)
		Aeron_DestroyComputePipeline(s->ssao_depth_mips_pipeline);
	if (s->ao_depth_mips)
		Aeron_DestroyTexture(s->ao_depth_mips);
	if (s->ssao_blur_history_pipeline)
		Aeron_DestroyGraphicsPipeline(s->ssao_blur_history_pipeline);
	if (s->ssao_blur_lq_history_pipeline)
		Aeron_DestroyGraphicsPipeline(s->ssao_blur_lq_history_pipeline);
	if (s->ssao_blur_history_ps)
		Aeron_DestroyShader(s->ssao_blur_history_ps);
	if (s->ssao_blur_lq_history_ps)
		Aeron_DestroyShader(s->ssao_blur_lq_history_ps);
	for (int view = 0; view < AERON_MAX_VIEWS; view++) {
		for (int k = 0; k < 2; k++) {
			if (s->ao_history[view][k])
				Aeron_DestroyRenderTarget(s->ao_history[view][k]);
			if (s->ao_history_noise[view][k])
				Aeron_DestroyRenderTarget(s->ao_history_noise[view][k]);
		}
	}
	if (s->ssao_noise_tex)
		Aeron_DestroyTexture(s->ssao_noise_tex);
#ifdef AERON_DEBUG_UI
	if (s->ssao_debug_pipeline)
		Aeron_DestroyGraphicsPipeline(s->ssao_debug_pipeline);
	if (s->ssao_debug_ps)
		Aeron_DestroyShader(s->ssao_debug_ps);
#endif
	if (s->mb_camera_fill_pipeline)
		Aeron_DestroyGraphicsPipeline(s->mb_camera_fill_pipeline);
	if (s->mb_velocity_viz_pipeline)
		Aeron_DestroyGraphicsPipeline(s->mb_velocity_viz_pipeline);
	if (s->mb_velocity_viz_output_pipeline)
		Aeron_DestroyGraphicsPipeline(s->mb_velocity_viz_output_pipeline);
	if (s->mb_fsr_tilemax_pipeline)
		Aeron_DestroyComputePipeline(s->mb_fsr_tilemax_pipeline);
	if (s->mb_tilemax_compute_pipeline)
		Aeron_DestroyComputePipeline(s->mb_tilemax_compute_pipeline);
	if (s->mb_reconstruct_pipeline)
		Aeron_DestroyGraphicsPipeline(s->mb_reconstruct_pipeline);
	if (s->mb_neighbormax_pipeline)
		Aeron_DestroyGraphicsPipeline(s->mb_neighbormax_pipeline);
	if (s->mb_camera_fill_ps)
		Aeron_DestroyShader(s->mb_camera_fill_ps);
	if (s->mb_velocity_viz_ps)
		Aeron_DestroyShader(s->mb_velocity_viz_ps);
	if (s->mb_reconstruct_ps)
		Aeron_DestroyShader(s->mb_reconstruct_ps);
	if (s->mb_neighbormax_ps)
		Aeron_DestroyShader(s->mb_neighbormax_ps);
	if (s->velocity_rt)
		Aeron_DestroyRenderTarget(s->velocity_rt);
	if (s->mb_rt)
		Aeron_DestroyRenderTarget(s->mb_rt);
	if (s->mb_tile_rt)
		Aeron_DestroyRenderTarget(s->mb_tile_rt);
	if (s->mb_neighbor_rt)
		Aeron_DestroyRenderTarget(s->mb_neighbor_rt);
	if (s->fullscreen_vs)
		Aeron_DestroyShader(s->fullscreen_vs);
	if (s->post_point_sampler)
		Aeron_DestroySampler(s->post_point_sampler);
	if (s->post_linear_sampler)
		Aeron_DestroySampler(s->post_linear_sampler);
	s->post_ssao_tried = 0;
	s->post_mb_tried = 0;
	s->fullscreen_vs = NULL;
	s->post_point_sampler = NULL;
	s->post_linear_sampler = NULL;
	s->ssao_ps = NULL;
	s->ssao_receiver_local_ps = NULL;
	s->ssao_receiver_local_pipeline = NULL;
	s->ssao_blur_ps = NULL;
	s->ssao_blur_lq_ps = NULL;
	s->ssao_pipeline = NULL;
	s->ssao_blur_pipeline = NULL;
	s->ssao_blur_lq_pipeline = NULL;
	s->ao_rt = NULL;
	s->ao_blur_rt = NULL;
	s->ssao_depth_mips_pipeline = NULL;
	s->ao_depth_mips = NULL;
	s->ssao_blur_history_ps = NULL;
	s->ssao_blur_lq_history_ps = NULL;
	s->ssao_blur_history_pipeline = NULL;
	s->ssao_blur_lq_history_pipeline = NULL;
	memset(s->ao_history, 0, sizeof s->ao_history);
	memset(s->ao_history_noise, 0, sizeof s->ao_history_noise);
	memset(s->ao_history_read, 0, sizeof s->ao_history_read);
	memset(s->ao_history_frame, 0, sizeof s->ao_history_frame);
	memset(s->ao_history_jitter, 0, sizeof s->ao_history_jitter);
	s->ao_rt_w = 0;
	s->ao_rt_h = 0;
	s->ssao_noise_tex = NULL;
#ifdef AERON_DEBUG_UI
	s->post_ssao_debug_tried = 0;
	s->ssao_debug_ps = NULL;
	s->ssao_debug_pipeline = NULL;
#endif
	s->mb_camera_fill_ps = NULL;
	s->mb_velocity_viz_ps = NULL;
	s->mb_reconstruct_ps = NULL;
	s->mb_neighbormax_ps = NULL;
	s->mb_camera_fill_pipeline = NULL;
	s->mb_velocity_viz_pipeline = NULL;
	s->mb_velocity_viz_output_pipeline = NULL;
	s->mb_fsr_tilemax_pipeline = NULL;
	s->mb_tilemax_compute_pipeline = NULL;
	s->mb_reconstruct_pipeline = NULL;
	s->mb_neighbormax_pipeline = NULL;
	s->velocity_rt = NULL;
	s->mb_rt = NULL;
	s->mb_tile_rt = NULL;
	s->mb_neighbor_rt = NULL;
	s->mb_tile_w = 0;
	s->mb_tile_h = 0;
	s->mb_tile_size = 0;
	s->mb_velocity_valid = 0;
	s->mb_temporal_motion_valid = 0;
	s->mb_tile_valid = 0;
	s->mb_neighbor_valid = 0;
}

/* ===== SSAO compute + blur (from flight_gpu_passes) ================= */

/* Builds GTAO's depth levels from the depth buffer. */
static int build_ao_depth_mips(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronTexture* depth_tex) {
	AeronComputeTextureBinding levels[4];
	SsaoDepthMipsUniforms u = {
		.depth_size = { (uint32_t)s->render_w, (uint32_t)s->render_h },
		.near_z = s->camera.near_z > 0.0f ? s->camera.near_z : 0.001f,
		.tan_h_half = tanf(s->camera.h_half_rad),
		.radius_view = s->post.ssao_radius_view,
		.min_screen_frac = s->post.ssao_min_screen_frac,
		.max_screen_frac = s->post.ssao_max_screen_frac,
	};
	/* Not cycled: cycling one level would put the others in another
	 * texture. */
	for (uint32_t k = 0; k < 4; k++) {
		levels[k] = (AeronComputeTextureBinding) { .texture = s->ao_depth_mips, .mip_level = k };
		u.mip_width[k] = (uint32_t)(s->ao_rt_w >> k > 0 ? s->ao_rt_w >> k : 1);
		u.mip_height[k] = (uint32_t)(s->ao_rt_h >> k > 0 ? s->ao_rt_h >> k : 1);
	}
	AeronComputePass* pass = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd,
		.write_textures = levels,
		.write_texture_count = 4,
		.debug_label = "AO depth levels",
	});
	if (!pass) {
		return 0;
	}
	Aeron_BindComputePipeline(pass, s->ssao_depth_mips_pipeline);
	Aeron_BindComputeTextureSampler(pass, 0, depth_tex, s->post_point_sampler);
	Aeron_BindComputeUniformData(pass, 0, &u, sizeof u);
	Aeron_DispatchCompute(pass, ((uint32_t)s->render_w + 15u) / 16u, ((uint32_t)s->render_h + 15u) / 16u, 1);
	Aeron_EndComputePass(pass);
	return 1;
}

/* GTAO's long and short averages hold at most this many frames
 * (scene_ssao_history.hlsli). */
#define AO_HISTORY_MAX_FRAMES 32
#define AO_HISTORY_SHORT_FRAMES 4

/* Runs the horizontal blur pass with GTAO's denoiser and history
 * (scene_ssao_blur_history.frag, or the low-quality version). It reads
 * s->ao_rt and the view's current history, and writes s->ao_blur_rt and
 * the view's other history targets. */
static int run_ao_blur_history(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronGraphicsPipeline* pipe,
							   const SsaoBlurUniforms* blur, const AeronSceneFullscreenMesh* area,
							   const float clear_rgba[4], const char* debug_label) {
	const int view = s->current_view;
	for (int k = 0; k < 2; k++) {
		if (!s->ao_history[view][k] || !s->ao_history_noise[view][k]) {
			if (!s->ao_history[view][k]) {
				s->ao_history[view][k] = AeronSceneInternal_CreateColorRt(
					AERON_TEXTURE_FORMAT_RGBA16_FLOAT, s->ao_rt_w, s->ao_rt_h, "scene.ao_history");
			}
			if (!s->ao_history_noise[view][k]) {
				s->ao_history_noise[view][k] = AeronSceneInternal_CreateColorRt(
					AERON_TEXTURE_FORMAT_R16_FLOAT, s->ao_rt_w, s->ao_rt_h, "scene.ao_history_noise");
			}
			s->ao_history_frame[view] = 0;
			if (!s->ao_history[view][k] || !s->ao_history_noise[view][k]) {
				return 0;
			}
		}
	}
	const int read = s->ao_history_read[view];
	SsaoHistoryUniforms u = {
		.use_motion = s->ao_velocity_fresh && s->velocity_rt ? 1.0f : 0.0f,
		.max_frames = AO_HISTORY_MAX_FRAMES,
		.short_frames = AO_HISTORY_SHORT_FRAMES,
		/* The temporal upscaler shifts the projection by this much
		 * (scene_view_enter), which moves each point right and down on
		 * screen. The motion vectors leave the shift out. */
		.jitter = { s->temporal_jitter[0] / (float)s->render_w, s->temporal_jitter[1] / (float)s->render_h,
					s->ao_history_jitter[view][0], s->ao_history_jitter[view][1] },
	};
	/* The history is valid when it holds this view's previous frame and the
	 * caller gave the previous camera. Otherwise the camera jumped. */
	float inverse[16];
	u.history_valid = s->ao_history_frame[view] + 1 == s->ao_frame && s->views[view].mb_prev_view_proj_set &&
							  AeronSceneInternal_Mat4Invert(inverse, s->unjittered_view_proj)
						  ? 1.0f
						  : 0.0f;
	if (u.history_valid != 0.0f) {
		for (int row = 0; row < 4; row++) {
			for (int col = 0; col < 4; col++) {
				u.reprojection[row * 4 + col] = s->mb_prev_view_proj[row * 4 + 0] * inverse[0 * 4 + col] +
												s->mb_prev_view_proj[row * 4 + 1] * inverse[1 * 4 + col] +
												s->mb_prev_view_proj[row * 4 + 2] * inverse[2 * 4 + col] +
												s->mb_prev_view_proj[row * 4 + 3] * inverse[3 * 4 + col];
			}
		}
	}
	/* As in AeronScenePost_FullscreenMesh, clear the targets when the mesh
	 * doesn't cover every pixel. */
	const int whole = AeronSceneFullscreen_IsWhole(area);
	AeronRenderTarget* history_out[2] = { s->ao_history[view][1 - read],
										  s->ao_history_noise[view][1 - read] };
	AeronRenderPass* pass = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
		.color_target = s->ao_blur_rt,
		.extra_color_target_count = 2,
		.extra_color_targets = history_out,
		.discard_color = whole,
		.clear_color = !whole,
		.clear_color_rgba = { clear_rgba[0], clear_rgba[1], clear_rgba[2], clear_rgba[3] },
		.command_buffer = cmd,
		.debug_label = debug_label,
	});
	if (!pass) {
		return 0;
	}
	AeronTexture* motion = s->velocity_rt ? Aeron_RenderTargetGetTexture(s->velocity_rt)
										  : Aeron_RenderTargetGetTexture(s->ao_rt);
	AeronTexture* texs[5] = { Aeron_RenderTargetGetTexture(s->ao_rt),
							  Aeron_DepthTargetGetTexture(s->depth_rt),
							  Aeron_RenderTargetGetTexture(s->ao_history[view][read]), motion,
							  Aeron_RenderTargetGetTexture(s->ao_history_noise[view][read]) };
	Aeron_BindGraphicsPipeline(pass, pipe);
	for (uint32_t k = 0; k < 5; k++) {
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, k, texs[k], s->post_point_sampler);
	}
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, blur, sizeof *blur);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 1, &u, sizeof u);
	AeronSceneFullscreen_Draw(pass, area);
	Aeron_EndRenderPass(pass);

	s->ao_history_read[view] = 1 - read;
	s->ao_history_frame[view] = s->ao_frame;
	s->ao_history_jitter[view][0] = u.jitter[0];
	s->ao_history_jitter[view][1] = u.jitter[1];
	return 1;
}

int AeronScenePost_RunSsao(struct AeronScene3D* s, AeronCommandBuffer* cmd, int ao_enabled) {
	/* Without AO, the shadow uses the high-quality blur. */
	const int low = ao_enabled && s->post.ssao_quality == 1;
	const int receiver_local_mode = AeronSceneDirectionalShadow_ReceiverLocalMode(s);
	const int receiver_local_pass = receiver_local_mode == AERON_SHADOW_RECEIVER_LOCAL_MAP &&
									!s->directional_shadow.debug_cascades && !s->post.ssao_debug_viz;

	AeronTexture* depth_tex = Aeron_DepthTargetGetTexture(s->depth_rt);
	AeronTexture* normal_tex = Aeron_RenderTargetGetTexture(s->normal_rt);

	/* The passes only draw the view's visible area, which leaves out the
	 * hidden corners in a headset. The blurs read across their edge, so the
	 * passes clear the targets there to no occlusion, full light and the
	 * sky's depth. */
	const AeronSceneFullscreenMesh* area = AeronScene_FullscreenMesh(s);
	const int area_whole = AeronSceneFullscreen_IsWhole(area);
	static const float k_ao_outside[4] = { 1.0f, 1.0f, 1.0f, 0.0f };

	/* GTAO's denoiser replaces the AO's blur. With its history or the
	 * temporal upscaler, GTAO changes its noise on every frame and runs
	 * XeGTAO's single denoiser pass, which expects TAA to follow. The
	 * denoiser then runs in the horizontal pass, followed by the history,
	 * and the vertical pass keeps the AO. Otherwise the denoiser runs in
	 * both passes. */
	const int gtao = ao_enabled && s->post.ssao_method == AERON_SCENE_SSAO_GTAO;
	const int gtao_history = gtao && s->post.ssao_history;
	const int gtao_temporal = gtao_history || (gtao && s->temporal_active);
	const float denoise_horizontal = !gtao ? 0.0f : gtao_temporal ? 1.0f : 3.0f;
	const float denoise_vertical = !gtao ? 0.0f : gtao_temporal ? 2.0f : 1.0f;
	if (gtao && !build_ao_depth_mips(s, cmd, depth_tex)) {
		return 0;
	}

	{
		AeronTexture* texs[2] = { depth_tex, normal_tex };
		AeronSampler* smps[2] = { s->post_point_sampler, s->post_point_sampler };
		SsaoUniforms su = { 0 };
		su.tan_h_half = tanf(s->camera.h_half_rad);
		su.tan_v_half = tanf(s->camera.v_half_rad);
		su.near_z = s->camera.near_z > 0.0f ? s->camera.near_z : 0.001f;
		su.proj_y_offset = s->camera.proj_y_offset;
		su.proj_x_offset = s->camera.proj_x_offset;
		if (s->camera.viewport.width > 0 && s->camera.viewport.height > 0) {
			su.proj_x_offset += 2.0f * s->temporal_jitter[0] / (float)s->camera.viewport.width;
			su.proj_y_offset -= 2.0f * s->temporal_jitter[1] / (float)s->camera.viewport.height;
		}
		su.radius_view = s->post.ssao_radius_view;
		su.bias_view = s->post.ssao_bias_view;
		/* The forward shaders apply the AO intensity, so the kernel uses 1. */
		su.intensity = 1.0f;
		su.low_quality = low ? 1.0f : 0.0f;
		su.min_screen_frac = s->post.ssao_min_screen_frac;
		su.max_screen_frac = s->post.ssao_max_screen_frac;
		su.sample_jitter = s->post.ssao_sample_jitter;
		su.visibility_params[0] = ao_enabled ? 1.0f : 0.0f;
		su.visibility_params[1] =
			receiver_local_pass || receiver_local_mode == AERON_SHADOW_RECEIVER_LOCAL_UNSHADOWED ? 1.0f
																								 : 0.0f;
		/* Convert 1 m to scene units with the first probe set's scale. 0 turns
		 * off the key light's shadow 1 m out. */
		su.visibility_params[2] =
			s->probe_key_shadow && s->probe_set_count > 0 && s->probe_sets[0].metres_per_unit > 0.0f
				? 1.0f / s->probe_sets[0].metres_per_unit
				: 0.0f;
		su.visibility_params[3] = gtao ? 1.0f : 0.0f;
		su.gtao_params[0] = s->post.ssao_power;
		su.gtao_params[1] = gtao_temporal ? (float)(s->ao_frame % 64u) : 0.0f;
		/* High uses XeGTAO's 3 slices of 3 steps per side, and Low 2 of 2.
		 * With the history, High drops to 2 slices: the slices turn on
		 * every frame, and the history averages them over many frames. The
		 * AO comes out a little lighter, because the final power applies to
		 * each frame before the average. High keeps 3 steps: each side
		 * keeps its highest horizon, so fewer steps find less AO. */
		su.gtao_params[2] = low || gtao_history ? 2.0f : 3.0f;
		AeronSceneProbeOcclusion_OccupancyMapping(s, su.occupancy_rows, su.occupancy_dims,
												  su.occupancy_boxes);
		float view_rot[9];
		AeronSceneInternal_QuatToMat3(s->camera.ori, view_rot);
		for (int row = 0; row < 3; row++) {
			su.view_rot[row][0] = view_rot[row * 3 + 0];
			su.view_rot[row][1] = view_rot[row * 3 + 1];
			su.view_rot[row][2] = view_rot[row * 3 + 2];
		}
		AeronRenderPass* pass = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
			.color_target = s->ao_rt,
			.discard_color = area_whole,
			.clear_color = !area_whole,
			.clear_color_rgba = { k_ao_outside[0], k_ao_outside[1], k_ao_outside[2], k_ao_outside[3] },
			.command_buffer = cmd,
			.debug_label = "AO and directional shadow evaluate",
		});
		if (!pass) {
			return 0;
		}
		Aeron_BindGraphicsPipeline(pass, s->ssao_pipeline);
		for (uint32_t i = 0; i < 2; i++) {
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, i, texs[i], smps[i]);
		}
		AeronSceneDirectionalShadow_BindScreen(s, pass);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 4, AeronSceneProbeOcclusion_Occupancy(s),
								 AeronSceneProbeOcclusion_Sampler(s));
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 5, s->ao_depth_mips,
								 s->post_point_sampler);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &su, sizeof su);
		AeronSceneFullscreen_Draw(pass, area);
		Aeron_EndRenderPass(pass);

		/* Receiver-local pixels (the cockpit) take their shadow from their
		 * own map. The first pass left them to this pass. */
		if (receiver_local_pass) {
			AeronRenderPass* local = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
				.color_target = s->ao_rt,
				.command_buffer = cmd,
				.debug_label = "Receiver-local directional shadow evaluate",
			});
			if (!local) {
				return 0;
			}
			Aeron_BindGraphicsPipeline(local, s->ssao_receiver_local_pipeline);
			for (uint32_t i = 0; i < 2; i++) {
				Aeron_BindTextureSampler(local, AERON_SHADER_STAGE_FRAGMENT, i, texs[i], smps[i]);
			}
			AeronSceneDirectionalShadow_BindScreenReceiverLocal(s, local);
			Aeron_BindUniformData(local, AERON_SHADER_STAGE_FRAGMENT, 0, &su, sizeof su);
			AeronSceneFullscreen_Draw(local, area);
			Aeron_EndRenderPass(local);
		}
	}

	const float ao_w = (float)s->ao_rt_w;
	const float ao_h = (float)s->ao_rt_h;
	const float near_z = s->camera.near_z > 0.0f ? s->camera.near_z : 0.001f;
	const float view_texel_scale[2] = {
		2.0f * tanf(s->camera.h_half_rad) / ao_w,
		2.0f * tanf(s->camera.v_half_rad) / ao_h,
	};

	if (low) {
		/* Run two centred five-tap passes between the two visibility
		 * targets. Their 10 reads cover 5x5 texels, with depth weights. */
		for (int blur_pass = 0; blur_pass < 2; blur_pass++) {
			const int horizontal = blur_pass == 0;
			AeronRenderTarget* src = horizontal ? s->ao_rt : s->ao_blur_rt;
			AeronRenderTarget* dst = horizontal ? s->ao_blur_rt : s->ao_rt;
			AeronTexture* texs[2] = { Aeron_RenderTargetGetTexture(src), depth_tex };
			AeronSampler* smps[2] = { s->post_point_sampler, s->post_point_sampler };
			SsaoBlurUniforms bu = { 0 };
			bu.direction_uv[0] = horizontal ? 1.0f / ao_w : 0.0f;
			bu.direction_uv[1] = horizontal ? 0.0f : 1.0f / ao_h;
			bu.near_z = near_z;
			bu.ao_mode = horizontal ? denoise_horizontal : denoise_vertical;
			bu.view_texel_scale[0] = view_texel_scale[0];
			bu.view_texel_scale[1] = view_texel_scale[1];
			const char* label = horizontal ? "SSAO low blur horizontal" : "SSAO low blur vertical";
			if (horizontal && gtao_history
					? !run_ao_blur_history(s, cmd, s->ssao_blur_lq_history_pipeline, &bu, area, k_ao_outside,
										   "SSAO low blur horizontal and AO history")
					: !AeronScenePost_FullscreenMesh(cmd, s->ssao_blur_lq_pipeline, dst, texs, smps, 2, &bu,
													 sizeof bu, area, k_ao_outside, label)) {
				return 0;
			}
		}
		return 1;
	}

	/* High quality runs the nine-tap blur, horizontally, then vertically. */
	for (int blur_pass = 0; blur_pass < 2; blur_pass++) {
		const int horizontal = (blur_pass == 0);
		AeronRenderTarget* src = horizontal ? s->ao_rt : s->ao_blur_rt;
		AeronRenderTarget* dst = horizontal ? s->ao_blur_rt : s->ao_rt;
		AeronTexture* texs[2] = { Aeron_RenderTargetGetTexture(src), depth_tex };
		AeronSampler* smps[2] = { s->post_point_sampler, s->post_point_sampler };
		SsaoBlurUniforms bu = { 0 };
		bu.direction_uv[0] = horizontal ? 1.0f / ao_w : 0.0f;
		bu.direction_uv[1] = horizontal ? 0.0f : 1.0f / ao_h;
		bu.near_z = near_z;
		bu.ao_mode = horizontal ? denoise_horizontal : denoise_vertical;
		bu.view_texel_scale[0] = view_texel_scale[0];
		bu.view_texel_scale[1] = view_texel_scale[1];
		const char* label = horizontal ? "SSAO blur horizontal" : "SSAO blur vertical";
		if (horizontal && gtao_history
				? !run_ao_blur_history(s, cmd, s->ssao_blur_history_pipeline, &bu, area, k_ao_outside,
									   "SSAO blur horizontal and AO history")
				: !AeronScenePost_FullscreenMesh(cmd, s->ssao_blur_pipeline, dst, texs, smps, 2, &bu,
												 sizeof bu, area, k_ao_outside, label)) {
			return 0;
		}
	}
	return 1;
}

int AeronScenePost_DebugVisualizeSsao(struct AeronScene3D* s, AeronCommandBuffer* cmd) {
#ifdef AERON_DEBUG_UI
	if (!s || !cmd || !s->post.ssao_debug_viz || !s->ao_rt || !s->scene_rt_out ||
		!ensure_ssao_debug_pipeline(s) || !AeronSceneTemporal_EnsureMutableOutput(s, cmd)) {
		return 0;
	}
	AeronTexture* visibility = Aeron_RenderTargetGetTexture(s->ao_rt);
	if (!visibility) {
		return 0;
	}
	const SsaoDebugUniforms uniforms = {
		.intensity = s->post.ssao_intensity,
		/* GTAO's AO already has its power. */
		.power = s->post.ssao_method == AERON_SCENE_SSAO_GTAO ? 1.0f : s->post.ssao_power,
	};
	return AeronScenePost_Fullscreen(cmd, s->ssao_debug_pipeline, s->scene_rt_out, &visibility,
									 &s->post_linear_sampler, 1, &uniforms, sizeof uniforms,
									 "SSAO visualization");
#else
	(void)s;
	(void)cmd;
	return 0;
#endif
}

/* ===== Motion-blur resolve (from flight_gpu_passes) ================= */

static int mb_tile_pass(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronGraphicsPipeline* pipe,
						AeronRenderTarget* dst, AeronRenderTarget* src, const MbTileUniforms* u,
						const char* label) {
	AeronTexture* tex = Aeron_RenderTargetGetTexture(src);
	AeronSampler* smp = s->post_point_sampler;
	return AeronScenePost_Fullscreen(cmd, pipe, dst, &tex, &smp, 1, u, sizeof *u, label);
}

static int mb_prepare_tilemax(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronTexture* velocity) {
	if (!s->mb_tilemax_compute_pipeline || !s->mb_tile_rt || !velocity) {
		return 0;
	}
	AeronComputeTextureBinding output = {
		.texture = Aeron_RenderTargetGetTexture(s->mb_tile_rt),
	};
	AeronComputePass* pass = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd,
		.write_textures = &output,
		.write_texture_count = 1,
		.debug_label = "Motion blur TileMax",
	});
	if (!pass) {
		return 0;
	}
	const MbTileMaxComputeUniforms uniforms = {
		.output_size = { (uint32_t)s->output_w, (uint32_t)s->output_h },
		.tile_size = (uint32_t)s->mb_tile_size,
	};
	Aeron_BindComputePipeline(pass, s->mb_tilemax_compute_pipeline);
	Aeron_BindComputeTextureSampler(pass, 0, velocity, s->post_point_sampler);
	Aeron_BindComputeUniformData(pass, 0, &uniforms, sizeof uniforms);
	Aeron_DispatchCompute(pass, (uint32_t)s->mb_tile_w, (uint32_t)s->mb_tile_h, 1);
	Aeron_EndComputePass(pass);
	return 1;
}

static int mb_prepare_fsr_tilemax(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronTexture* motion) {
	if (!s->mb_fsr_tilemax_pipeline || !s->mb_tile_rt || !motion) {
		return 0;
	}
	AeronComputeTextureBinding output = {
		.texture = Aeron_RenderTargetGetTexture(s->mb_tile_rt),
	};
	AeronComputePass* pass = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd,
		.write_textures = &output,
		.write_texture_count = 1,
		.debug_label = "Motion blur direct FSR TileMax",
	});
	if (!pass) {
		return 0;
	}
	const MbFsrTileMaxUniforms uniforms = {
		.render_size = { (uint32_t)s->render_w, (uint32_t)s->render_h },
		.output_size = { (uint32_t)s->output_w, (uint32_t)s->output_h },
		.tile_size = (uint32_t)s->mb_tile_size,
	};
	Aeron_BindComputePipeline(pass, s->mb_fsr_tilemax_pipeline);
	Aeron_BindComputeStorageTexture(pass, 0, motion);
	Aeron_BindComputeUniformData(pass, 0, &uniforms, sizeof uniforms);
	Aeron_DispatchCompute(pass, (uint32_t)s->mb_tile_w, (uint32_t)s->mb_tile_h, 1);
	Aeron_EndComputePass(pass);
	return 1;
}

int AeronScenePost_MbPrepareTemporalMotion(struct AeronScene3D* s, AeronCommandBuffer* cmd) {
	if (!s || !cmd || !s->temporal_upscaler || s->render_w <= 0 || s->render_h <= 0) {
		return 0;
	}
	s->mb_tile_valid = 0;
	s->mb_neighbor_valid = 0;
	/* Motion blur reads FSR's render-resolution motion as it is. Without it
	 * (the dispatch failed), the frame has no blur. */
	AeronTexture* retained = AeronTemporalUpscaler_RetainedDilatedMotionVectors(s->temporal_upscaler);
	if (!retained || (s->post.mb_quality == 2 && !mb_prepare_fsr_tilemax(s, cmd, retained))) {
		return 0;
	}
	s->mb_tile_valid = s->post.mb_quality == 2;
	return 1;
}

int AeronScenePost_MbVisualizeTemporal(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronTexture* motion,
									   int direct_fsr_motion) {
	if (!s || !cmd || !s->scene_rt_out || !motion || !s->mb_velocity_viz_output_pipeline) {
		return 0;
	}
	AeronSampler* sampler = direct_fsr_motion ? s->post_point_sampler : s->post_linear_sampler;
	const MbVelocityVizUniforms uniforms = {
		.gain = 20.0f,
		.direct_fsr_motion = direct_fsr_motion ? 1u : 0u,
		.velocity_size = { direct_fsr_motion ? (uint32_t)s->render_w : (uint32_t)s->output_w,
						   direct_fsr_motion ? (uint32_t)s->render_h : (uint32_t)s->output_h },
	};
	return AeronScenePost_Fullscreen(cmd, s->mb_velocity_viz_output_pipeline, s->scene_rt_out, &motion,
									 &sampler, 1, &uniforms, sizeof uniforms,
									 "Motion blur temporal velocity visualization");
}

int AeronScenePost_MbResolve(struct AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderTarget* color,
							 AeronTexture* velocity, int direct_fsr_motion) {
	if (!s || !cmd || !color || !velocity || s->output_w <= 0 || s->output_h <= 0) {
		return 0;
	}
	const int high = (s->post.mb_quality == 2);
	/* Scale blur length and sample budget from 2160p. High keeps at least a
	 * 24-sample budget at lower resolutions to limit visible sampling patterns.
	 * Short streaks still use fewer samples; reconstruction rounds up. */
	const float resolution_scale = (float)s->output_h / (float)AERON_SCENE_MB_REFERENCE_HEIGHT;
	const float max_length_pixels =
		(float)(high ? 3 * AERON_SCENE_MB_TILE_SIZE : AERON_SCENE_MB_TILE_SIZE) * resolution_scale;

	AeronTexture* gather = velocity; /* Low: own velocity */
	if (high && s->mb_neighbormax_pipeline && s->mb_tile_rt && s->mb_neighbor_rt) {
		if (!s->mb_tile_valid) {
			s->mb_neighbor_valid = 0;
			const int prepared = direct_fsr_motion ? mb_prepare_fsr_tilemax(s, cmd, velocity)
												   : mb_prepare_tilemax(s, cmd, velocity);
			if (!prepared) {
				return 0;
			}
			s->mb_tile_valid = 1;
		}
		if (!s->mb_neighbor_valid) {
			MbTileUniforms tn = {
				.src_texel = { 1.0f / (float)s->mb_tile_w, 1.0f / (float)s->mb_tile_h },
				.output_size = { (float)s->output_w, (float)s->output_h },
			};
			if (!mb_tile_pass(s, cmd, s->mb_neighbormax_pipeline, s->mb_neighbor_rt, s->mb_tile_rt, &tn,
							  "Motion blur NeighborMax")) {
				return 0;
			}
			s->mb_neighbor_valid = 1;
		}
		gather = Aeron_RenderTargetGetTexture(s->mb_neighbor_rt); /* High: dominant motion */
	}

	/* The scene depth classifies taps in front of or behind each pixel. */
	AeronTexture* texs[5] = { Aeron_RenderTargetGetTexture(color), velocity, gather, s->ssao_noise_tex,
							  Aeron_DepthTargetGetTexture(s->depth_rt) };
	/* FSR's render-resolution motion is read at the nearest texel. So is the
	 * NeighborMax motion: filtering it would blend the motions of two tiles
	 * into one that neither has, shorter than the pixel's own. */
	const int direct_gather = direct_fsr_motion && !high;
	AeronSampler* smps[5] = { s->post_linear_sampler,
							  direct_fsr_motion ? s->post_point_sampler : s->post_linear_sampler,
							  direct_gather || high ? s->post_point_sampler : s->post_linear_sampler,
							  s->post_point_sampler, s->post_point_sampler };
	MbReconstructUniforms u = {
		.shutter_scale = s->post.mb_shutter,
		.tap_count = high ? fmaxf(24.0f, 32.0f * resolution_scale) : 16.0f * resolution_scale,
		.low_quality = high ? 0u : 1u,
		.max_length_pixels = max_length_pixels,
		.output_size = { (float)s->output_w, (float)s->output_h },
		.direct_velocity = direct_fsr_motion ? 1u : 0u,
		.direct_gather = direct_gather ? 1u : 0u,
	};
	return AeronScenePost_Fullscreen(cmd, s->mb_reconstruct_pipeline, s->mb_rt, texs, smps, 5, &u, sizeof u,
									 "Motion blur reconstruct");
}
