/* Stabilized cascaded depth shadows for the scene's key directional light. */

#include "internal.h"

#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct ShadowVsBlock {
	float    view_proj[16];
	float    model_to_world[16];
	uint32_t mesh_table_base;
	uint32_t variant_row_base;
	uint32_t variant_group_count;
	uint32_t material_count;
	uint32_t table_component_count;
	uint32_t hidden_tag_groups;
	uint32_t _pad[2];
} ShadowVsBlock;

typedef char ShadowVsBlockSizeCheck[sizeof(ShadowVsBlock) == 160 ? 1 : -1];

typedef struct ShadowDebugUniforms {
	float output_size[2];
	float cascade_count;
	float selected_cascade;
} ShadowDebugUniforms;

typedef struct ShadowBounds {
	float min[3];
	float max[3];
} ShadowBounds;

/* One view's frustum between two depths. */
typedef struct ShadowSplitFrustum {
	const AeronSceneCamera* camera;
	float                   corners[8][3];
	float                   eye_to_world[9];
	float                   center[3];
	float                   radius;
} ShadowSplitFrustum;

/* The frusta of all the frame's views between two depths, and a sphere
 * around them. With one view, the sphere is that view's. */
typedef struct ShadowSplit {
	ShadowSplitFrustum view[AERON_MAX_VIEWS];
	int                count;
	float              center[3];
	float              radius;
} ShadowSplit;

/* One receiver-local tile: light-space centre and half extent, texel size,
 * and the camera distance it serves up to. */
typedef struct ShadowLocalTile {
	float center_x, center_y, extent, world_per_texel, split_far;
} ShadowLocalTile;

#define SHADOW_FIT_EXTENT_BUCKETS 32.0f
#define SHADOW_FIT_SHRINK_FRAMES 30u

static float shadow_dot3(const float a[3], const float b[3]) {
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static double shadow_dot_origin(const double origin[3], const float axis[3]) {
	return origin[0] * (double)axis[0] + origin[1] * (double)axis[1] + origin[2] * (double)axis[2];
}

static void shadow_cross3(float out[3], const float a[3], const float b[3]) {
	out[0] = a[1] * b[2] - a[2] * b[1];
	out[1] = a[2] * b[0] - a[0] * b[2];
	out[2] = a[0] * b[1] - a[1] * b[0];
}

static int shadow_normalize3(float v[3]) {
	const float length = sqrtf(shadow_dot3(v, v));
	if (!(length > 1.0e-5f) || !isfinite(length)) {
		return 0;
	}
	v[0] /= length;
	v[1] /= length;
	v[2] /= length;
	return 1;
}

static void shadow_bounds_reset(ShadowBounds* bounds) {
	for (int axis = 0; axis < 3; axis++) {
		bounds->min[axis] = FLT_MAX;
		bounds->max[axis] = -FLT_MAX;
	}
}

static int shadow_bounds_valid(const ShadowBounds* bounds) {
	return bounds->min[0] <= bounds->max[0] && bounds->min[1] <= bounds->max[1] &&
		   bounds->min[2] <= bounds->max[2];
}

static void shadow_bounds_include_box(ShadowBounds* bounds, const AeronSceneInstanceBox* box,
									  const float x_axis[3], const float y_axis[3], const float z_axis[3]) {
	const float projected[3] = {
		shadow_dot3(box->center, x_axis),
		shadow_dot3(box->center, y_axis),
		shadow_dot3(box->center, z_axis),
	};
	for (int axis = 0; axis < 3; axis++) {
		bounds->min[axis] = fminf(bounds->min[axis], projected[axis] - box->half[axis]);
		bounds->max[axis] = fmaxf(bounds->max[axis], projected[axis] + box->half[axis]);
	}
}

static const AeronSceneMeshInstance* shadow_caster(const struct AeronScene3D* scene, uint16_t index) {
	if (index < AERON_SCENE_SHADOW_ONLY_BASE) {
		return index < (uint16_t)scene->instance_count ? &scene->instances[index] : NULL;
	}
	index = (uint16_t)(index - AERON_SCENE_SHADOW_ONLY_BASE);
	return index < (uint16_t)scene->shadow_only_count ? &scene->shadow_only[index] : NULL;
}

static void shadow_build_split_frustum(const AeronSceneCamera* camera, float near_z, float far_z,
									   ShadowSplitFrustum* out) {
	double       eye_corners[8][3];
	double       eye_center[3] = { 0.0, 0.0, 0.0 };
	const double tan_h         = tan((double)camera->h_half_rad);
	const double tan_v         = tan((double)camera->v_half_rad);
	out->camera                = camera;
	for (int depth_index = 0; depth_index < 2; depth_index++) {
		const double depth = depth_index ? (double)far_z : (double)near_z;
		for (int corner = 0; corner < 4; corner++) {
			const double ndc_x = (corner & 1) ? 1.0 : -1.0;
			const double ndc_y = (corner & 2) ? 1.0 : -1.0;
			double*      eye   = eye_corners[depth_index * 4 + corner];
			eye[0]             = (ndc_x - (double)camera->proj_x_offset) * depth * tan_h;
			eye[1]             = -(ndc_y - (double)camera->proj_y_offset) * depth * tan_v;
			eye[2]             = depth;
			for (int axis = 0; axis < 3; axis++) {
				eye_center[axis] += eye[axis] * 0.125;
			}
		}
	}
	double radius_sq = 0.0;
	for (int corner = 0; corner < 8; corner++) {
		double distance_sq = 0.0;
		for (int axis = 0; axis < 3; axis++) {
			const double delta = eye_corners[corner][axis] - eye_center[axis];
			distance_sq += delta * delta;
		}
		radius_sq = fmax(radius_sq, distance_sq);
	}

	AeronSceneInternal_QuatToMat3(camera->ori, out->eye_to_world);
	for (int axis = 0; axis < 3; axis++) {
		out->center[axis] = camera->pos[axis] + out->eye_to_world[0 * 3 + axis] * (float)eye_center[0] +
							out->eye_to_world[1 * 3 + axis] * (float)eye_center[1] +
							out->eye_to_world[2 * 3 + axis] * (float)eye_center[2];
	}
	for (int corner = 0; corner < 8; corner++) {
		for (int axis = 0; axis < 3; axis++) {
			out->corners[corner][axis] = camera->pos[axis] +
										 out->eye_to_world[0 * 3 + axis] * (float)eye_corners[corner][0] +
										 out->eye_to_world[1 * 3 + axis] * (float)eye_corners[corner][1] +
										 out->eye_to_world[2 * 3 + axis] * (float)eye_corners[corner][2];
		}
	}
	/* Radius is calculated entirely in eye space, so camera rotation cannot
	 * move it across a rounding boundary and resize the shadow texel grid. */
	out->radius = ceilf(fmaxf((float)sqrt(radius_sq), 1.0f));
}

/* Builds the split of every view of the frame. `kept_radius` holds the
 * radius from the previous frame, and the function stores the new radius in
 * it. */
static void shadow_build_split(struct AeronScene3D* scene, float near_z, float far_z, float* kept_radius,
							   ShadowSplit* out) {
	out->count = scene->view_count;
	for (int view = 0; view < out->count; view++) {
		shadow_build_split_frustum(&scene->views[view].camera, near_z, far_z, &out->view[view]);
	}
	if (out->count == 1) {
		memcpy(out->center, out->view[0].center, sizeof out->center);
		out->radius  = out->view[0].radius;
		*kept_radius = 0.0f;
		return;
	}
	/* Build a sphere that contains every view's sphere. Its centre is the
	 * average of their centres. */
	for (int axis = 0; axis < 3; axis++) {
		out->center[axis] = 0.0f;
		for (int view = 0; view < out->count; view++) {
			out->center[axis] += out->view[view].center[axis] / (float)out->count;
		}
	}
	float reach = 0.0f;
	for (int view = 0; view < out->count; view++) {
		float distance_sq = 0.0f;
		for (int axis = 0; axis < 3; axis++) {
			const float delta = out->view[view].center[axis] - out->center[axis];
			distance_sq += delta * delta;
		}
		reach = fmaxf(reach, sqrtf(distance_sq) + out->view[view].radius);
	}
	/* The views keep the same positions relative to each other, so this
	 * radius should not change, and the shadow texels keep their size. But the
	 * radius is computed in world space, and rounding changes it slightly when
	 * the head turns. So the previous radius is kept unless the new one is
	 * larger, or smaller by more than a rounding error. */
	const float radius = ceilf(reach);
	if (*kept_radius >= reach && *kept_radius - reach < 1.5f) {
		out->radius = *kept_radius;
	} else {
		out->radius  = radius;
		*kept_radius = radius;
	}
}

static void shadow_project_split_bounds(const ShadowSplit* split, const float x_axis[3],
										const float y_axis[3], const float z_axis[3], ShadowBounds* out) {
	shadow_bounds_reset(out);
	for (int view = 0; view < split->count; view++) {
		for (int corner = 0; corner < 8; corner++) {
			const float projected[3] = {
				shadow_dot3(split->view[view].corners[corner], x_axis),
				shadow_dot3(split->view[view].corners[corner], y_axis),
				shadow_dot3(split->view[view].corners[corner], z_axis),
			};
			for (int axis = 0; axis < 3; axis++) {
				out->min[axis] = fminf(out->min[axis], projected[axis]);
				out->max[axis] = fmaxf(out->max[axis], projected[axis]);
			}
		}
	}
}

static int shadow_bound_intersects_frustum(const ShadowSplitFrustum*    frustum,
										   const AeronSceneInstanceBox* bound, float near_z, float far_z) {
	const AeronSceneCamera* camera   = frustum->camera;
	float                   delta[3] = {
		bound->center[0] - camera->pos[0],
		bound->center[1] - camera->pos[1],
		bound->center[2] - camera->pos[2],
	};
	const float eye[3] = {
		shadow_dot3(delta, &frustum->eye_to_world[0]),
		shadow_dot3(delta, &frustum->eye_to_world[3]),
		shadow_dot3(delta, &frustum->eye_to_world[6]),
	};
	if (eye[2] + bound->radius < near_z || eye[2] - bound->radius > far_z) {
		return 0;
	}
	const float tan_h       = tanf(camera->h_half_rad);
	const float tan_v       = tanf(camera->v_half_rad);
	const float plane[4][3] = {
		{ 1.0f, 0.0f, (1.0f + camera->proj_x_offset) * tan_h },
		{ -1.0f, 0.0f, (1.0f - camera->proj_x_offset) * tan_h },
		{ 0.0f, 1.0f, (1.0f - camera->proj_y_offset) * tan_v },
		{ 0.0f, -1.0f, (1.0f + camera->proj_y_offset) * tan_v },
	};
	for (int side = 0; side < 4; side++) {
		const float normal_length = sqrtf(shadow_dot3(plane[side], plane[side]));
		if (shadow_dot3(eye, plane[side]) < -bound->radius * normal_length) {
			return 0;
		}
	}
	return 1;
}

/* Returns nonzero when the bound is inside the split of at least one view. */
static int shadow_bound_intersects_split(const ShadowSplit* split, const AeronSceneInstanceBox* bound,
										 float near_z, float far_z) {
	for (int view = 0; view < split->count; view++) {
		if (shadow_bound_intersects_frustum(&split->view[view], bound, near_z, far_z)) {
			return 1;
		}
	}
	return 0;
}

static void shadow_build_matrix(float out[16], const float x_axis[3], const float y_axis[3],
								const float light_dir[3], float center_x, float center_y, float extent_x,
								float extent_y, float z_min, float z_max) {
	memset(out, 0, 16 * sizeof(float));
	const float inv_extent_x = 1.0f / extent_x;
	const float inv_extent_y = 1.0f / extent_y;
	const float inv_depth    = 1.0f / (z_max - z_min);
	for (int axis = 0; axis < 3; axis++) {
		out[0 * 4 + axis] = x_axis[axis] * inv_extent_x;
		out[1 * 4 + axis] = y_axis[axis] * inv_extent_y;
		out[2 * 4 + axis] = light_dir[axis] * inv_depth;
	}
	out[0 * 4 + 3] = -center_x * inv_extent_x;
	out[1 * 4 + 3] = -center_y * inv_extent_y;
	out[2 * 4 + 3] = -z_min * inv_depth;
	out[15]        = 1.0f;
}

/* `history` is the fit's state from the previous frame, and `tile_size` the
 * size of the map's tile. */
static void shadow_stabilize_fit(struct AeronScene3D* scene, AeronSceneShadowFitHistory* history,
								 uint32_t tile_size, const AeronSceneDirectionalShadowDesc* desc,
								 const float light_dir[3], const float x_axis[3], const float y_axis[3],
								 const ShadowBounds* raw, float reference_extent, uint32_t usable_size,
								 float center[2], float extent[2], float world_per_texel[2]) {
	const float light_alignment = history->light_dir[0] * light_dir[0] +
								  history->light_dir[1] * light_dir[1] + history->light_dir[2] * light_dir[2];
	const float axis_alignment =
		history->x_axis[0] * x_axis[0] + history->x_axis[1] * x_axis[1] + history->x_axis[2] * x_axis[2];
	const float reference_delta = fabsf(history->reference_extent - reference_extent);
	const int   history_compatible =
		history->valid && history->fit_mode == desc->fit_mode && history->tile_size == tile_size &&
		light_alignment > 0.9999f && axis_alignment > 0.9999f &&
		reference_delta <= fmaxf(reference_extent * 0.001f, 0.01f) && !scene->temporal.reset_history;
	if (!history_compatible) {
		memset(history, 0, sizeof *history);
		history->valid            = 1;
		history->fit_mode         = desc->fit_mode;
		history->tile_size        = tile_size;
		history->light_dir[0]     = light_dir[0];
		history->light_dir[1]     = light_dir[1];
		history->light_dir[2]     = light_dir[2];
		history->x_axis[0]        = x_axis[0];
		history->x_axis[1]        = x_axis[1];
		history->x_axis[2]        = x_axis[2];
		history->reference_extent = reference_extent;
	}

	const float bucket = fmaxf(reference_extent / SHADOW_FIT_EXTENT_BUCKETS, 1.0e-3f);
	/* The stable split radius makes bucket sizes invariant under camera
	 * rotation. Grow immediately, but delay shrinking to prevent pulsing as
	 * receivers enter and leave the camera frustum. */
	float target[2] = {
		ceilf(fmaxf(0.5f * (raw->max[0] - raw->min[0]), 1.0f) / bucket) * bucket,
		ceilf(fmaxf(0.5f * (raw->max[1] - raw->min[1]), 1.0f) / bucket) * bucket,
	};
	for (int axis = 0; axis < 2; axis++) {
		if (history->extent[axis] <= 0.0f || target[axis] > history->extent[axis]) {
			history->extent[axis]        = target[axis];
			history->shrink_frames[axis] = 0;
		} else if (target[axis] < history->extent[axis] - 0.5f * bucket) {
			history->shrink_frames[axis]++;
			if (history->shrink_frames[axis] >= SHADOW_FIT_SHRINK_FRAMES) {
				history->extent[axis]        = target[axis];
				history->shrink_frames[axis] = 0;
			}
		} else {
			history->shrink_frames[axis] = 0;
		}
		extent[axis] = history->extent[axis];
	}

	const double origin[2] = {
		shadow_dot_origin(desc->world_origin, x_axis),
		shadow_dot_origin(desc->world_origin, y_axis),
	};
	for (int attempt = 0; attempt < 2; attempt++) {
		for (int axis = 0; axis < 2; axis++) {
			world_per_texel[axis]        = (2.0f * extent[axis]) / (float)usable_size;
			const double raw_center      = 0.5 * ((double)raw->min[axis] + (double)raw->max[axis]);
			const double absolute_center = origin[axis] + raw_center;
			center[axis]         = (float)(floor(absolute_center / (double)world_per_texel[axis] + 0.5) *
											   (double)world_per_texel[axis] -
										   origin[axis]);
			const float required = fmaxf(center[axis] - raw->min[axis], raw->max[axis] - center[axis]);
			if (required > extent[axis]) {
				extent[axis]          = ceilf(required / bucket) * bucket;
				history->extent[axis] = extent[axis];
			}
		}
	}
}

static AeronGraphicsPipeline* shadow_pipeline(struct AeronScene3D* scene, AeronCullMode cull, int masked) {
	AeronVertexAttributeDesc attributes[4] = {
		{ .location    = 0,
		  .buffer_slot = 0,
		  .format      = AERON_VERTEX_FORMAT_FLOAT3,
		  .offset      = (uint32_t)offsetof(AeronGltfVertex, pos) },
		{ .location    = 1,
		  .buffer_slot = 0,
		  .format      = AERON_VERTEX_FORMAT_FLOAT,
		  .offset      = (uint32_t)offsetof(AeronGltfVertex, component) },
		{ .location    = 2,
		  .buffer_slot = 0,
		  .format      = AERON_VERTEX_FORMAT_UINT,
		  .offset      = (uint32_t)offsetof(AeronGltfVertex, prim_id) },
	};
	if (masked) {
		attributes[1] = (AeronVertexAttributeDesc) { .location    = 1,
													 .buffer_slot = 0,
													 .format      = AERON_VERTEX_FORMAT_FLOAT2,
													 .offset      = (uint32_t)offsetof(AeronGltfVertex, uv) };
		attributes[2] =
			(AeronVertexAttributeDesc) { .location    = 2,
										 .buffer_slot = 0,
										 .format      = AERON_VERTEX_FORMAT_FLOAT,
										 .offset      = (uint32_t)offsetof(AeronGltfVertex, component) };
		attributes[3] = (AeronVertexAttributeDesc) { .location    = 3,
													 .buffer_slot = 0,
													 .format      = AERON_VERTEX_FORMAT_UINT,
													 .offset = (uint32_t)offsetof(AeronGltfVertex, prim_id) };
	}
	const AeronVertexBufferLayoutDesc vertex_buffer = {
		.slot   = 0,
		.stride = (uint32_t)sizeof(AeronGltfVertex),
	};
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader       = masked ? scene->shadow_mask_vs : scene->shadow_vs,
		.fragment_shader     = masked ? scene->shadow_mask_fs : scene->shadow_fs,
		.primitive_type      = AERON_PRIMITIVE_TRIANGLES,
		.cull_mode           = cull,
		.vertex_buffers      = &vertex_buffer,
		.vertex_buffer_count = 1,
		.attributes          = attributes,
		.attribute_count     = masked ? 4u : 3u,
		.depth_format        = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.depth               = { .depth_test = 1, .depth_write = 1, .compare = AERON_COMPARE_GREATER_EQUAL },
	});
}

static int shadow_ensure_common(struct AeronScene3D* scene) {
	if (!scene->shadow_sampler) {
		scene->shadow_sampler = Aeron_CreateSampler(&(AeronSamplerDesc) {
			.min_filter     = AERON_FILTER_LINEAR,
			.mag_filter     = AERON_FILTER_LINEAR,
			.mip_filter     = AERON_FILTER_NEAREST,
			.address_u      = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_v      = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_w      = AERON_ADDRESS_CLAMP_TO_EDGE,
			.enable_compare = 1,
			.compare        = AERON_COMPARE_GREATER_EQUAL,
		});
	}
	if (!scene->shadow_depth_sampler) {
		scene->shadow_depth_sampler = Aeron_CreateSampler(&(AeronSamplerDesc) {
			.min_filter = AERON_FILTER_NEAREST,
			.mag_filter = AERON_FILTER_NEAREST,
			.mip_filter = AERON_FILTER_NEAREST,
			.address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
		});
	}
	if (!scene->shadow_fallback) {
		scene->shadow_fallback = Aeron_CreateDepthTarget(&(AeronDepthTargetDesc) {
			.width      = 1,
			.height     = 1,
			.format     = AERON_TEXTURE_FORMAT_D32_FLOAT,
			.sampled    = 1,
			.debug_name = "scene.shadow_fallback",
		});
	}
	return scene->shadow_sampler && scene->shadow_depth_sampler && scene->shadow_fallback;
}

static int shadow_ensure_pipelines(struct AeronScene3D* scene) {
	int complete = 1;
	for (int cull = 0; cull < 3; cull++) {
		complete = complete && scene->shadow_pipes[cull] != NULL && scene->shadow_mask_pipes[cull] != NULL;
	}
	if (complete) {
		return 1;
	}

	AeronGraphicsPipeline* replacement[3]      = { NULL, NULL, NULL };
	AeronGraphicsPipeline* mask_replacement[3] = { NULL, NULL, NULL };
	for (int cull = 0; cull < 3; cull++) {
		replacement[cull]      = shadow_pipeline(scene, (AeronCullMode)cull, 0);
		mask_replacement[cull] = shadow_pipeline(scene, (AeronCullMode)cull, 1);
		if (!replacement[cull] || !mask_replacement[cull]) {
			for (int created = 0; created < 3; created++) {
				Aeron_DestroyGraphicsPipeline(replacement[created]);
				Aeron_DestroyGraphicsPipeline(mask_replacement[created]);
			}
			return 0;
		}
	}
	for (int cull = 0; cull < 3; cull++) {
		Aeron_DestroyGraphicsPipeline(scene->shadow_pipes[cull]);
		Aeron_DestroyGraphicsPipeline(scene->shadow_mask_pipes[cull]);
		scene->shadow_pipes[cull]      = replacement[cull];
		scene->shadow_mask_pipes[cull] = mask_replacement[cull];
	}
	return 1;
}

static int shadow_ensure_debug_pipeline(struct AeronScene3D* scene) {
	if (scene->shadow_debug_tried) {
		return scene->shadow_debug_pipe != NULL;
	}
	scene->shadow_debug_tried = 1;
	scene->shadow_debug_vs =
		AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert", AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	scene->shadow_debug_fs = AeronSceneInternal_CompileShader("scene_directional_shadow_debug.frag",
															  AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	if (!scene->shadow_debug_vs || !scene->shadow_debug_fs) {
		return 0;
	}
	scene->shadow_debug_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader   = scene->shadow_debug_vs,
		.fragment_shader = scene->shadow_debug_fs,
		.color_format    = scene->color_format,
	});
	return scene->shadow_debug_pipe != NULL;
}

/* The caster shaders and pipelines; 0 when they do not load. */
static int shadow_ensure_draw(struct AeronScene3D* scene) {
	if (!scene->shadow_tried) {
		scene->shadow_tried   = 1;
		scene->shadow_vs      = AeronSceneInternal_CompileShader("scene_directional_shadow.vert",
																 AERON_SHADER_STAGE_VERTEX, 0, 1, 2);
		scene->shadow_fs      = AeronSceneInternal_CompileShader("scene_directional_shadow.frag",
																 AERON_SHADER_STAGE_FRAGMENT, 0, 0, 0);
		scene->shadow_mask_vs = AeronSceneInternal_CompileShader("scene_directional_shadow_mask.vert",
																 AERON_SHADER_STAGE_VERTEX, 0, 1, 2);
		scene->shadow_mask_fs = AeronSceneInternal_CompileShader("scene_directional_shadow_mask.frag",
																 AERON_SHADER_STAGE_FRAGMENT, 1, 0, 2);
	}
	return scene->shadow_vs && scene->shadow_fs && scene->shadow_mask_vs && scene->shadow_mask_fs &&
		   shadow_ensure_pipelines(scene);
}

static int shadow_ensure_resources(struct AeronScene3D* scene, uint32_t atlas_size) {
	if (!shadow_ensure_common(scene) || !shadow_ensure_draw(scene)) {
		return 0;
	}
	if (!scene->shadow_atlas || scene->shadow_resource_atlas_size != atlas_size) {
		if (scene->shadow_atlas) {
			Aeron_DestroyDepthTarget(scene->shadow_atlas);
		}
		scene->shadow_atlas               = Aeron_CreateDepthTarget(&(AeronDepthTargetDesc) {
			.width      = (int)atlas_size,
			.height     = (int)atlas_size,
			.format     = AERON_TEXTURE_FORMAT_D32_FLOAT,
			.sampled    = 1,
			.debug_name = "scene.directional_shadow_atlas",
		});
		scene->shadow_resource_atlas_size = scene->shadow_atlas ? atlas_size : 0;
	}
	return scene->shadow_atlas != NULL;
}

/* The receiver-local map matches one cascade tile of a four-cascade atlas
 * (half its size), within 1024..4096: shadow quality scales both. */
static uint32_t shadow_receiver_local_size(const AeronSceneDirectionalShadowDesc* desc) {
	const uint32_t size = desc->atlas_size / 2u;
	return size < 1024u ? 1024u : (size > 4096u ? 4096u : size);
}

/* One row of `tiles` square tiles of `size` texels. */
static int shadow_ensure_receiver_local_atlas(struct AeronScene3D* scene, uint32_t size, uint32_t tiles) {
	if (scene->receiver_local_shadow_atlas &&
		(scene->receiver_local_shadow_size != size || scene->receiver_local_shadow_tiles != tiles)) {
		Aeron_DestroyDepthTarget(scene->receiver_local_shadow_atlas);
		scene->receiver_local_shadow_atlas = NULL;
	}
	if (!scene->receiver_local_shadow_atlas) {
		scene->receiver_local_shadow_atlas = Aeron_CreateDepthTarget(&(AeronDepthTargetDesc) {
			.width      = (int)(size * tiles),
			.height     = (int)size,
			.format     = AERON_TEXTURE_FORMAT_D32_FLOAT,
			.sampled    = 1,
			.debug_name = "scene.receiver_local_shadow",
		});
		scene->receiver_local_shadow_size  = scene->receiver_local_shadow_atlas ? size : 0;
		scene->receiver_local_shadow_tiles = scene->receiver_local_shadow_atlas ? tiles : 0;
	}
	return scene->receiver_local_shadow_atlas != NULL;
}

static uint32_t shadow_sanitize_atlas(uint32_t atlas_size) {
	if (atlas_size < 1024) {
		return 1024;
	}
	if (atlas_size > 8192) {
		return 8192;
	}
	uint32_t power = 1;
	while (power < atlas_size) {
		power <<= 1;
	}
	return power;
}

static float shadow_filter_footprint_radius(const AeronSceneDirectionalShadowDesc* desc) {
	return fmaxf(desc->max_filter_radius, 1.0f);
}

/* Snaps a light-space centre to the texel grid whose origin is `origin`. */
static float shadow_snap(float center, double origin, float world_per_texel) {
	const double absolute = origin + (double)center;
	return (float)(floor(absolute / (double)world_per_texel + 0.5) * (double)world_per_texel - origin);
}

/* Light-space axes that turn with `instance` (row-major model->world), built
 * as the cascades build theirs from a world axis: from the model's up axis,
 * or its forward axis while up is within ~25 degrees of the light. Returns
 * zero for a degenerate transform. */
static int shadow_instance_light_axes(const AeronSceneMeshInstance* instance, const float light_dir[3],
									  float x_axis[3], float y_axis[3]) {
	float reference[3] = { instance->transform[0 * 4 + 2], instance->transform[1 * 4 + 2],
						   instance->transform[2 * 4 + 2] };
	if (!shadow_normalize3(reference)) {
		return 0;
	}
	if (fabsf(shadow_dot3(reference, light_dir)) > 0.9f) {
		reference[0] = instance->transform[0 * 4 + 1];
		reference[1] = instance->transform[1 * 4 + 1];
		reference[2] = instance->transform[2 * 4 + 1];
	}
	shadow_cross3(x_axis, reference, light_dir);
	if (!shadow_normalize3(x_axis)) {
		return 0;
	}
	shadow_cross3(y_axis, light_dir, x_axis);
	return shadow_normalize3(y_axis);
}

static void shadow_prepare_receiver_local(struct AeronScene3D*                   scene,
										  const AeronSceneDirectionalShadowDesc* desc,
										  const float light_dir[3], const float world_x_axis[3],
										  const float world_y_axis[3]) {
	memset(&scene->receiver_local_shadow_uniform, 0, sizeof scene->receiver_local_shadow_uniform);
	scene->receiver_local_shadow_caster_count         = 0;
	scene->receiver_local_owned                       = 0;
	scene->receiver_local_empty                       = 0;
	scene->shadow_stats.receiver_local_active         = 0;
	scene->shadow_stats.receiver_local_size           = 0;
	scene->shadow_stats.receiver_local_caster_count   = 0;
	scene->shadow_stats.receiver_local_triangle_count = 0;

	/* The map's texel grid turns and moves with the first receiver, so its
	 * own geometry keeps its texels as it moves or turns about the light;
	 * only the light's angle to it moves its shadows. */
	const AeronSceneMeshInstance* anchor = NULL;
	for (int index = 0; index < scene->instance_count && !anchor; index++) {
		const AeronSceneMeshInstance* instance = &scene->instances[index];
		if ((instance->shadow_flags & AERON_SCENE_INSTANCE_USE_RECEIVER_LOCAL_SHADOW) != 0 &&
			(instance->shadow_flags & AERON_SCENE_INSTANCE_NO_RECEIVE_SHADOW) == 0) {
			anchor = instance;
		}
	}
	float x_axis[3], y_axis[3];
	if (!anchor || !shadow_instance_light_axes(anchor, light_dir, x_axis, y_axis)) {
		memcpy(x_axis, world_x_axis, sizeof x_axis);
		memcpy(y_axis, world_y_axis, sizeof y_axis);
		anchor = NULL;
	}

	float receiver_x_min = FLT_MAX;
	float receiver_x_max = -FLT_MAX;
	float receiver_y_min = FLT_MAX;
	float receiver_y_max = -FLT_MAX;
	float receiver_z_min = FLT_MAX;
	float receiver_z_max = -FLT_MAX;
	for (int index = 0; index < scene->instance_count; index++) {
		const AeronSceneMeshInstance* instance = &scene->instances[index];
		if ((instance->shadow_flags & AERON_SCENE_INSTANCE_USE_RECEIVER_LOCAL_SHADOW) == 0 ||
			(instance->shadow_flags & AERON_SCENE_INSTANCE_NO_RECEIVE_SHADOW) != 0) {
			continue;
		}
		AeronSceneInstanceBox bound;
		if (!AeronSceneInternal_InstanceBox(instance, x_axis, y_axis, light_dir, &bound)) {
			continue;
		}
		const float bx = shadow_dot3(bound.center, x_axis);
		const float by = shadow_dot3(bound.center, y_axis);
		const float bz = shadow_dot3(bound.center, light_dir);
		receiver_x_min = fminf(receiver_x_min, bx - bound.half[0]);
		receiver_x_max = fmaxf(receiver_x_max, bx + bound.half[0]);
		receiver_y_min = fminf(receiver_y_min, by - bound.half[1]);
		receiver_y_max = fmaxf(receiver_y_max, by + bound.half[1]);
		receiver_z_min = fminf(receiver_z_min, bz - bound.half[2]);
		receiver_z_max = fmaxf(receiver_z_max, bz + bound.half[2]);
	}
	if (receiver_x_min == FLT_MAX) {
		return;
	}

	const uint32_t atlas_size    = shadow_receiver_local_size(desc);
	const uint32_t usable_size   = atlas_size - 2u * AERON_SCENE_SHADOW_GUARD_TEXELS;
	const float    filter_radius = shadow_filter_footprint_radius(desc);
	/* Snap relative to the anchor's origin (else the world origin). */
	double origin_x = shadow_dot_origin(desc->world_origin, x_axis);
	double origin_y = shadow_dot_origin(desc->world_origin, y_axis);
	if (anchor) {
		const float anchor_origin[3] = { anchor->transform[3], anchor->transform[7], anchor->transform[11] };
		origin_x                     = -(double)shadow_dot3(anchor_origin, x_axis);
		origin_y                     = -(double)shadow_dot3(anchor_origin, y_axis);
	}

	/* Tiles, nearest first as the shader selects them: an optional near
	 * tile around the camera's first `receiver_local_near_distance`, where
	 * texels are largest on screen, then the whole receivers. Each keeps its
	 * size (the near one from the eye-space slice, which head look does not
	 * change) and snaps to whole texels. */
	ShadowLocalTile tiles[2];
	uint32_t        tile_count = 0;
	float           extent     = fmaxf(
		fmaxf(0.5f * (receiver_x_max - receiver_x_min), 0.5f * (receiver_y_max - receiver_y_min)), 1.0f);
	const float far_extent =
		extent + (desc->normal_bias_texels + filter_radius + 2.0f) * ((2.0f * extent) / (float)usable_size);
	if (desc->receiver_local_near_distance > 0.0f) {
		const float camera_near = fmaxf(scene->camera.near_z, 0.001f);
		ShadowSplit slice;
		shadow_build_split(scene, camera_near, fmaxf(desc->receiver_local_near_distance, camera_near * 2.0f),
						   &scene->shadow_union_radius[AERON_SCENE_SHADOW_MAX_CASCADES], &slice);
		const float near_extent = slice.radius + (desc->normal_bias_texels + filter_radius + 2.0f) *
													 ((2.0f * slice.radius) / (float)usable_size);
		/* Only worth a tile when markedly finer than the whole fit. */
		if (near_extent < 0.75f * far_extent) {
			ShadowLocalTile* tile = &tiles[tile_count++];
			tile->extent          = near_extent;
			tile->world_per_texel = (2.0f * near_extent) / (float)usable_size;
			tile->center_x  = shadow_snap(shadow_dot3(slice.center, x_axis), origin_x, tile->world_per_texel);
			tile->center_y  = shadow_snap(shadow_dot3(slice.center, y_axis), origin_y, tile->world_per_texel);
			tile->split_far = desc->receiver_local_near_distance;
		}
	}
	ShadowLocalTile* whole = &tiles[tile_count++];
	whole->extent          = far_extent;
	whole->world_per_texel = (2.0f * far_extent) / (float)usable_size;
	whole->center_x = shadow_snap(0.5f * (receiver_x_min + receiver_x_max), origin_x, whole->world_per_texel);
	whole->center_y = shadow_snap(0.5f * (receiver_y_min + receiver_y_max), origin_y, whole->world_per_texel);
	whole->split_far = desc->max_distance;
	/* Casters are gathered against the whole fit, which holds the near one. */
	const float center_x        = whole->center_x;
	const float center_y        = whole->center_y;
	const float world_per_texel = whole->world_per_texel;
	extent                      = whole->extent;

	float     caster_z_max    = receiver_z_max;
	int       excluded_caster = 0;
	int       local_only_cast = 0;
	const int combined_count  = scene->instance_count + scene->shadow_only_count;
	for (int candidate = 0; candidate < combined_count; candidate++) {
		const uint16_t encoded =
			candidate < scene->instance_count
				? (uint16_t)candidate
				: (uint16_t)(AERON_SCENE_SHADOW_ONLY_BASE + candidate - scene->instance_count);
		const AeronSceneMeshInstance* instance = shadow_caster(scene, encoded);
		AeronSceneInstanceBox         bound;
		if (!instance || !instance->mesh ||
			(instance->mesh->opaque_index_count + instance->mesh->mask_index_count) == 0 ||
			(instance->shadow_flags & AERON_SCENE_INSTANCE_NO_CAST_SHADOW) != 0 ||
			!AeronSceneInternal_InstanceBox(instance, x_axis, y_axis, light_dir, &bound)) {
			continue;
		}
		const float bx = shadow_dot3(bound.center, x_axis);
		const float by = shadow_dot3(bound.center, y_axis);
		const float bz = shadow_dot3(bound.center, light_dir);
		if (fabsf(bx - center_x) > extent + bound.half[0] || fabsf(by - center_y) > extent + bound.half[1] ||
			bz + bound.half[2] < receiver_z_min || bz - bound.half[2] > receiver_z_max + desc->max_distance) {
			continue;
		}
		if ((instance->shadow_flags & AERON_SCENE_INSTANCE_EXCLUDE_FROM_RECEIVER_LOCAL_SHADOW) != 0) {
			excluded_caster = 1;
			continue;
		}
		if (scene->receiver_local_shadow_caster_count < combined_count) {
			scene->receiver_local_shadow_casters[scene->receiver_local_shadow_caster_count++] = encoded;
			caster_z_max = fmaxf(caster_z_max, bz + bound.half[2]);
			if ((instance->shadow_flags & AERON_SCENE_INSTANCE_CAST_RECEIVER_LOCAL_ONLY) != 0) {
				local_only_cast = 1;
			}
		}
	}
	/* The cascades serve the receivers as well unless a caster must be left
	 * out of them, or one casts only here. */
	if (!excluded_caster && !local_only_cast) {
		scene->receiver_local_shadow_caster_count = 0;
		return;
	}
	/* Nothing casts onto the receivers once the excluded casters are left
	 * out: an empty map would compare fully lit everywhere, so skip both
	 * the pass and the receivers' lookups. */
	if (scene->receiver_local_shadow_caster_count == 0) {
		scene->receiver_local_owned = 1;
		scene->receiver_local_empty = 1;
		return;
	}
	if (!shadow_ensure_receiver_local_atlas(scene, atlas_size, tile_count)) {
		scene->receiver_local_shadow_caster_count = 0;
		return;
	}

	const float  depth_margin       = fmaxf(world_per_texel * 8.0f, 1.0f);
	const float  depth_quantum      = fmaxf(world_per_texel * 16.0f, 1.0f);
	const double origin_z           = shadow_dot_origin(desc->world_origin, light_dir);
	const double raw_absolute_z_min = origin_z + (double)receiver_z_min - (double)depth_margin;
	const double snapped_absolute_z_min =
		floor(raw_absolute_z_min / (double)depth_quantum) * (double)depth_quantum;
	const float z_min               = (float)(snapped_absolute_z_min - origin_z);
	const float required_depth_span = fmaxf(caster_z_max + depth_margin - z_min, depth_quantum);
	const float depth_span          = ceilf(required_depth_span / depth_quantum) * depth_quantum;
	const float z_max               = z_min + depth_span;

	AeronSceneDirectionalShadowUniform* uniform     = &scene->receiver_local_shadow_uniform;
	const float                         atlas_width = (float)(atlas_size * tile_count);
	const float                         atlas_scale = (float)usable_size / (float)atlas_size;
	for (uint32_t index = 0; index < tile_count; index++) {
		const ShadowLocalTile* tile = &tiles[index];
		shadow_build_matrix(uniform->view_proj[index], x_axis, y_axis, light_dir, tile->center_x,
							tile->center_y, tile->extent, tile->extent, z_min, z_max);
		uniform->atlas_scale_bias[index][0] = (float)usable_size / atlas_width;
		uniform->atlas_scale_bias[index][1] = atlas_scale;
		uniform->atlas_scale_bias[index][2] =
			(float)(index * atlas_size + AERON_SCENE_SHADOW_GUARD_TEXELS) / atlas_width;
		uniform->atlas_scale_bias[index][3] = (float)AERON_SCENE_SHADOW_GUARD_TEXELS / (float)atlas_size;
		uniform->atlas_clamp[index][0]      = uniform->atlas_scale_bias[index][2] + 0.5f / atlas_width;
		uniform->atlas_clamp[index][1]      = uniform->atlas_scale_bias[index][3] + 0.5f / (float)atlas_size;
		uniform->atlas_clamp[index][2] =
			uniform->atlas_scale_bias[index][2] + uniform->atlas_scale_bias[index][0] - 0.5f / atlas_width;
		uniform->atlas_clamp[index][3] =
			uniform->atlas_scale_bias[index][3] + atlas_scale - 0.5f / (float)atlas_size;
		/* Blend into the next tile over the last transition_fraction. */
		const float split_near        = index > 0 ? tiles[index - 1].split_far : 0.0f;
		uniform->split_data[index][0] = split_near;
		uniform->split_data[index][1] = tile->split_far;
		uniform->split_data[index][2] =
			index + 1 < tile_count
				? tile->split_far - (tile->split_far - split_near) * desc->transition_fraction
				: tile->split_far;
		uniform->split_data[index][3] = tile->world_per_texel / depth_span;
		uniform->texel_data[index][0] = tile->world_per_texel;
		uniform->texel_data[index][1] = tile->world_per_texel;
		uniform->texel_data[index][2] = tile->world_per_texel / depth_span;
		uniform->texel_data[index][3] = tile->world_per_texel / depth_span;
	}
	uniform->params[0] = 1.0f;
	uniform->params[1] = (float)tile_count;
	memcpy(uniform->camera_pos, scene->shadow_uniform.camera_pos, sizeof uniform->camera_pos);
	memcpy(uniform->camera_forward, scene->shadow_uniform.camera_forward, sizeof uniform->camera_forward);
	memcpy(uniform->bias, scene->shadow_uniform.bias, sizeof uniform->bias);
	uniform->bias[3] = desc->max_distance;
	uniform->fade[0] = desc->max_distance;
	uniform->fade[1] = desc->max_distance;
	uniform->fade[2] = 1.0f / atlas_width;
	uniform->fade[3] = 1.0f / (float)atlas_size;
	memcpy(uniform->pcss, scene->shadow_uniform.pcss, sizeof uniform->pcss);
	memcpy(uniform->pcss_temporal, scene->shadow_uniform.pcss_temporal, sizeof uniform->pcss_temporal);
	memcpy(uniform->light_dir, scene->shadow_uniform.light_dir, sizeof uniform->light_dir);

	scene->receiver_local_owned                     = 1;
	scene->shadow_stats.receiver_local_active       = 1;
	scene->shadow_stats.receiver_local_size         = atlas_size;
	scene->shadow_stats.receiver_local_caster_count = scene->receiver_local_shadow_caster_count;
}

static int shadow_bounds_overlap_xy(const ShadowBounds* bounds, float x, float y, float half_x,
									float half_y) {
	return x + half_x >= bounds->min[0] && x - half_x <= bounds->max[0] && y + half_y >= bounds->min[1] &&
		   y - half_y <= bounds->max[1];
}

static void shadow_prepare_cascade(struct AeronScene3D* scene, const AeronSceneDirectionalShadowDesc* desc,
								   const float light_dir[3], const float x_axis[3], const float y_axis[3],
								   const float split_edges[AERON_SCENE_SHADOW_MAX_CASCADES + 1],
								   uint32_t cascade, uint32_t usable_size,
								   const AeronSceneInstanceBox object_bounds[],
								   const uint16_t object_indices[], const uint8_t bound_valid[],
								   const uint8_t caster_valid[], int combined_count) {
	float fit_near = split_edges[cascade];
	if (cascade > 0) {
		fit_near -= (split_edges[cascade] - split_edges[cascade - 1]) * desc->transition_fraction;
	}
	const float fit_far = split_edges[cascade + 1];
	ShadowSplit frustum;
	shadow_build_split(scene, fit_near, fit_far, &scene->shadow_union_radius[cascade], &frustum);
	ShadowBounds split_bounds;
	shadow_project_split_bounds(&frustum, x_axis, y_axis, light_dir, &split_bounds);

	ShadowBounds fit_bounds = split_bounds;
	ShadowBounds receiver_bounds;
	shadow_bounds_reset(&receiver_bounds);
	uint32_t receiver_count = 0;
	if (desc->fit_mode == AERON_SCENE_SHADOW_FIT_SCENE_DEPENDENT) {
		/* Receiver bounds exclude off-screen objects. Caster bounds remain
		 * independent of camera visibility so shadows can enter the view. */
		for (int candidate = 0; candidate < scene->instance_count; candidate++) {
			const AeronSceneMeshInstance* instance = &scene->instances[candidate];
			/* Instances served by the receiver-local map never sample the
			 * cascades. */
			if (!bound_valid[candidate] ||
				(instance->shadow_flags & AERON_SCENE_INSTANCE_NO_RECEIVE_SHADOW) != 0 ||
				(scene->receiver_local_owned &&
				 (instance->shadow_flags & AERON_SCENE_INSTANCE_USE_RECEIVER_LOCAL_SHADOW) != 0) ||
				!shadow_bound_intersects_split(&frustum, &object_bounds[candidate], fit_near, fit_far)) {
				continue;
			}
			shadow_bounds_include_box(&receiver_bounds, &object_bounds[candidate], x_axis, y_axis, light_dir);
			receiver_count++;
		}
		if (shadow_bounds_valid(&receiver_bounds)) {
			ShadowBounds caster_bounds;
			shadow_bounds_reset(&caster_bounds);
			for (int candidate = 0; candidate < combined_count; candidate++) {
				if (!caster_valid[candidate]) {
					continue;
				}
				const AeronSceneInstanceBox* bound = &object_bounds[candidate];
				const float                  bx    = shadow_dot3(bound->center, x_axis);
				const float                  by    = shadow_dot3(bound->center, y_axis);
				const float                  bz    = shadow_dot3(bound->center, light_dir);
				if (!shadow_bounds_overlap_xy(&split_bounds, bx, by, bound->half[0], bound->half[1]) ||
					bz + bound->half[2] < receiver_bounds.min[2] ||
					bz - bound->half[2] > receiver_bounds.max[2] + desc->max_distance) {
					continue;
				}
				shadow_bounds_include_box(&caster_bounds, bound, x_axis, y_axis, light_dir);
			}
			for (int axis = 0; axis < 2; axis++) {
				fit_bounds.min[axis] = fmaxf(split_bounds.min[axis], receiver_bounds.min[axis]);
				fit_bounds.max[axis] = fminf(split_bounds.max[axis], receiver_bounds.max[axis]);
				if (shadow_bounds_valid(&caster_bounds)) {
					fit_bounds.min[axis] = fmaxf(fit_bounds.min[axis], caster_bounds.min[axis]);
					fit_bounds.max[axis] = fminf(fit_bounds.max[axis], caster_bounds.max[axis]);
				}
			}
		}
		if (!shadow_bounds_valid(&fit_bounds)) {
			fit_bounds     = split_bounds;
			receiver_count = 0;
		}
	}

	float center[2];
	float extent[2];
	float world_per_texel[2];
	if (desc->fit_mode == AERON_SCENE_SHADOW_FIT_STABLE) {
		extent[0]                      = frustum.radius;
		extent[1]                      = frustum.radius;
		world_per_texel[0]             = (2.0f * extent[0]) / (float)usable_size;
		world_per_texel[1]             = world_per_texel[0];
		const double origin_x          = shadow_dot_origin(desc->world_origin, x_axis);
		const double origin_y          = shadow_dot_origin(desc->world_origin, y_axis);
		const double absolute_center_x = origin_x + (double)shadow_dot3(frustum.center, x_axis);
		const double absolute_center_y = origin_y + (double)shadow_dot3(frustum.center, y_axis);
		center[0] =
			(float)(floor(absolute_center_x / (double)world_per_texel[0] + 0.5) * (double)world_per_texel[0] -
					origin_x);
		center[1] =
			(float)(floor(absolute_center_y / (double)world_per_texel[1] + 0.5) * (double)world_per_texel[1] -
					origin_y);
	} else {
		const float extent_bucket              = fmaxf(frustum.radius / SHADOW_FIT_EXTENT_BUCKETS, 1.0e-3f);
		const float initial_world_per_texel[2] = {
			2.0f * ceilf(fmaxf(0.5f * (fit_bounds.max[0] - fit_bounds.min[0]), 1.0f) / extent_bucket) *
				extent_bucket / (float)usable_size,
			2.0f * ceilf(fmaxf(0.5f * (fit_bounds.max[1] - fit_bounds.min[1]), 1.0f) / extent_bucket) *
				extent_bucket / (float)usable_size,
		};
		const float filter_radius = shadow_filter_footprint_radius(desc);
		const float max_initial_world_per_texel =
			fmaxf(initial_world_per_texel[0], initial_world_per_texel[1]);
		const float normal_bias_world = desc->normal_bias_texels * max_initial_world_per_texel;
		for (int axis = 0; axis < 2; axis++) {
			const float padding = normal_bias_world + (filter_radius + 2.0f) * initial_world_per_texel[axis];
			fit_bounds.min[axis] -= padding;
			fit_bounds.max[axis] += padding;
		}
		shadow_stabilize_fit(scene, &scene->shadow_fit_history[cascade],
							 desc->cascade_count == 1 ? desc->atlas_size : desc->atlas_size / 2, desc,
							 light_dir, x_axis, y_axis, &fit_bounds, frustum.radius, usable_size, center,
							 extent, world_per_texel);
	}

	float receiver_z_min = split_bounds.min[2];
	float receiver_z_max = split_bounds.max[2];
	if (desc->fit_mode == AERON_SCENE_SHADOW_FIT_STABLE) {
		const float receiver_z_center = shadow_dot3(frustum.center, light_dir);
		receiver_z_min                = receiver_z_center - frustum.radius;
		receiver_z_max                = receiver_z_center + frustum.radius;
	} else if (desc->fit_mode == AERON_SCENE_SHADOW_FIT_SCENE_DEPENDENT &&
			   shadow_bounds_valid(&receiver_bounds)) {
		receiver_z_min = receiver_bounds.min[2];
		receiver_z_max = receiver_bounds.max[2];
	}

	/* Scene-dependent fits know their receivers: without any, no fragment
	 * samples this cascade (receivers include the transition band from the
	 * previous cascade), so it draws no casters. */
	const int no_receivers =
		desc->fit_mode == AERON_SCENE_SHADOW_FIT_SCENE_DEPENDENT && !shadow_bounds_valid(&receiver_bounds);
	/* AeronScene_SetShadowCasterMinSize: casters smaller than this, seen
	 * from the light, cover fewer than shadow_caster_min_px render pixels at
	 * fit_near. fit_near is the depth of this cascade's nearest receivers, so
	 * their shadows look even smaller everywhere else in the cascade. */
	/* With several views, use the narrowest one: a caster's shadow covers the
	 * most pixels there. */
	float tan_v = tanf(scene->views[0].camera.v_half_rad);
	for (int view = 1; view < scene->view_count; view++) {
		tan_v = fminf(tan_v, tanf(scene->views[view].camera.v_half_rad));
	}
	const float min_caster_size =
		scene->render_h > 0 ? scene->shadow_caster_min_px * 2.0f * fit_near * tan_v / (float)scene->render_h
							: 0.0f;
	float caster_z_max = receiver_z_max;
	for (int candidate = 0; candidate < combined_count && !no_receivers; candidate++) {
		if (!caster_valid[candidate]) {
			continue;
		}
		const AeronSceneInstanceBox* bound = &object_bounds[candidate];
		const float                  bx    = shadow_dot3(bound->center, x_axis);
		const float                  by    = shadow_dot3(bound->center, y_axis);
		const float                  bz    = shadow_dot3(bound->center, light_dir);
		if (fabsf(bx - center[0]) > extent[0] + bound->half[0] ||
			fabsf(by - center[1]) > extent[1] + bound->half[1] || bz + bound->half[2] < receiver_z_min ||
			bz - bound->half[2] > receiver_z_max + desc->max_distance ||
			2.0f * fmaxf(bound->half[0], bound->half[1]) < min_caster_size) {
			continue;
		}
		uint16_t* count = &scene->shadow_caster_count[cascade];
		if (*count < combined_count) {
			scene->shadow_casters[cascade][(*count)++] = object_indices[candidate];
			caster_z_max                               = fmaxf(caster_z_max, bz + bound->half[2]);
		}
	}

	const float  max_world_per_texel = fmaxf(world_per_texel[0], world_per_texel[1]);
	const float  depth_margin        = fmaxf(max_world_per_texel * 8.0f, 1.0f);
	const float  depth_quantum       = fmaxf(max_world_per_texel * 16.0f, 1.0f);
	const double origin_z            = shadow_dot_origin(desc->world_origin, light_dir);
	const double raw_absolute_z_min  = origin_z + (double)receiver_z_min - (double)depth_margin;
	const double snapped_absolute_z_min =
		floor(raw_absolute_z_min / (double)depth_quantum) * (double)depth_quantum;
	const float z_min = (float)(snapped_absolute_z_min - origin_z);
	float       required_depth_span;
	if (desc->fit_mode == AERON_SCENE_SHADOW_FIT_STABLE) {
		required_depth_span = 2.0f * frustum.radius + desc->max_distance + 2.0f * depth_margin;
	} else {
		required_depth_span = fmaxf(caster_z_max + depth_margin - z_min, depth_quantum);
	}
	const float depth_span = (ceilf(required_depth_span / depth_quantum) +
							  (desc->fit_mode == AERON_SCENE_SHADOW_FIT_STABLE ? 1.0f : 0.0f)) *
							 depth_quantum;
	const float z_max      = z_min + depth_span;
	shadow_build_matrix(scene->shadow_uniform.view_proj[cascade], x_axis, y_axis, light_dir, center[0],
						center[1], extent[0], extent[1], z_min, z_max);

	const uint32_t tile_size   = desc->cascade_count == 1 ? desc->atlas_size : desc->atlas_size / 2;
	const uint32_t tile_x      = cascade & 1u;
	const uint32_t tile_y      = cascade >> 1u;
	const float    atlas_scale = (float)usable_size / (float)desc->atlas_size;
	scene->shadow_uniform.atlas_scale_bias[cascade][0] = atlas_scale;
	scene->shadow_uniform.atlas_scale_bias[cascade][1] = atlas_scale;
	scene->shadow_uniform.atlas_scale_bias[cascade][2] =
		(float)(tile_x * tile_size + AERON_SCENE_SHADOW_GUARD_TEXELS) / (float)desc->atlas_size;
	scene->shadow_uniform.atlas_scale_bias[cascade][3] =
		(float)(tile_y * tile_size + AERON_SCENE_SHADOW_GUARD_TEXELS) / (float)desc->atlas_size;
	const float half_texel = 0.5f / (float)desc->atlas_size;
	scene->shadow_uniform.atlas_clamp[cascade][0] =
		scene->shadow_uniform.atlas_scale_bias[cascade][2] + half_texel;
	scene->shadow_uniform.atlas_clamp[cascade][1] =
		scene->shadow_uniform.atlas_scale_bias[cascade][3] + half_texel;
	scene->shadow_uniform.atlas_clamp[cascade][2] =
		scene->shadow_uniform.atlas_scale_bias[cascade][2] + atlas_scale - half_texel;
	scene->shadow_uniform.atlas_clamp[cascade][3] =
		scene->shadow_uniform.atlas_scale_bias[cascade][3] + atlas_scale - half_texel;
	scene->shadow_uniform.split_data[cascade][0] = split_edges[cascade];
	scene->shadow_uniform.split_data[cascade][1] = split_edges[cascade + 1];
	scene->shadow_uniform.split_data[cascade][2] =
		split_edges[cascade + 1] -
		(split_edges[cascade + 1] - split_edges[cascade]) * desc->transition_fraction;
	scene->shadow_uniform.split_data[cascade][3] = max_world_per_texel / depth_span;
	scene->shadow_uniform.texel_data[cascade][0] = world_per_texel[0];
	scene->shadow_uniform.texel_data[cascade][1] = world_per_texel[1];
	scene->shadow_uniform.texel_data[cascade][2] = world_per_texel[0] / depth_span;
	scene->shadow_uniform.texel_data[cascade][3] = world_per_texel[1] / depth_span;

	const float stable_world_per_texel                   = (2.0f * frustum.radius) / (float)usable_size;
	scene->shadow_stats.split_near[cascade]              = split_edges[cascade];
	scene->shadow_stats.split_far[cascade]               = split_edges[cascade + 1];
	scene->shadow_stats.world_units_per_texel[cascade]   = max_world_per_texel;
	scene->shadow_stats.world_units_per_texel_x[cascade] = world_per_texel[0];
	scene->shadow_stats.world_units_per_texel_y[cascade] = world_per_texel[1];
	scene->shadow_stats.texel_density_gain[cascade] =
		stable_world_per_texel / sqrtf(world_per_texel[0] * world_per_texel[1]);
	scene->shadow_stats.receiver_count[cascade] = receiver_count;
	scene->shadow_stats.caster_count[cascade]   = scene->shadow_caster_count[cascade];
}

/* The fog's shadow map (AeronScene_SetFogQuality 3). The cascades can't
 * serve the fog: they cover only where the ships in their depth range are,
 * and a shaft runs through empty space, away from the light. So the fog has
 * a map of its own, over the volume's frustum. Across the light, it is
 * fitted to the casters: a shaft never leaves its caster's outline seen
 * from the light. Along the light, it reaches from the frustum's far side
 * to the farthest caster. */
#define FOG_SHADOW_MAP_SIZE 1024u
/* A caster is left out when it is narrower than this many fog cells at its
 * distance from the camera: its shaft would be narrower than a cell. */
#define FOG_SHADOW_MIN_CELLS 2.0f
/* The volume's columns across the view at quality 3 (fog.c
 * fog_volume_dims). */
#define FOG_SHADOW_COLUMNS 160.0f

static void shadow_prepare_fog(struct AeronScene3D* scene, const AeronSceneDirectionalShadowDesc* desc,
							   const float light_dir[3], const float x_axis[3], const float y_axis[3],
							   const AeronSceneInstanceBox object_bounds[], const uint16_t object_indices[],
							   const uint8_t caster_valid[], int combined_count) {
	const float range = AeronSceneInternal_FogShadowRange(scene);
	if (!(range > 0.0f)) {
		memset(&scene->fog_shadow_fit_history, 0, sizeof scene->fog_shadow_fit_history);
		return;
	}
	/* The volume starts at the camera, in front of the near plane. */
	ShadowSplit frustum;
	shadow_build_split(scene, 1.0e-3f, range, &scene->fog_shadow_union_radius, &frustum);
	ShadowBounds split_bounds;
	shadow_project_split_bounds(&frustum, x_axis, y_axis, light_dir, &split_bounds);
	/* The light pass's points move across their column by up to half a
	 * column, so some are just outside the frustum. */
	for (int axis = 0; axis < 2; axis++) {
		const float pad = 0.02f * frustum.radius;
		split_bounds.min[axis] -= pad;
		split_bounds.max[axis] += pad;
	}

	/* A cell's width per unit of distance from the camera, in the view with
	 * the narrowest cells. */
	float cell_per_distance = FLT_MAX;
	for (int view = 0; view < scene->view_count; view++) {
		cell_per_distance =
			fminf(cell_per_distance, 2.0f * tanf(scene->views[view].camera.h_half_rad) / FOG_SHADOW_COLUMNS);
	}
	ShadowBounds caster_bounds;
	shadow_bounds_reset(&caster_bounds);
	uint16_t count = 0;
	for (int candidate = 0; candidate < combined_count; candidate++) {
		if (!caster_valid[candidate]) {
			continue;
		}
		const AeronSceneInstanceBox* bound = &object_bounds[candidate];
		const float                  bx    = shadow_dot3(bound->center, x_axis);
		const float                  by    = shadow_dot3(bound->center, y_axis);
		const float                  bz    = shadow_dot3(bound->center, light_dir);
		if (!shadow_bounds_overlap_xy(&split_bounds, bx, by, bound->half[0], bound->half[1]) ||
			bz + bound->half[2] < split_bounds.min[2] ||
			bz - bound->half[2] > split_bounds.max[2] + desc->max_distance) {
			continue;
		}
		float distance = FLT_MAX;
		for (int view = 0; view < scene->view_count; view++) {
			const float* eye      = scene->views[view].camera.pos;
			const float  delta[3] = { bound->center[0] - eye[0], bound->center[1] - eye[1],
									  bound->center[2] - eye[2] };
			distance              = fminf(distance, sqrtf(shadow_dot3(delta, delta)) - bound->radius);
		}
		const float width = 2.0f * fmaxf(bound->half[0], bound->half[1]);
		if (width < FOG_SHADOW_MIN_CELLS * cell_per_distance * fmaxf(distance, 0.0f)) {
			continue;
		}
		scene->fog_shadow_casters[count++] = object_indices[candidate];
		shadow_bounds_include_box(&caster_bounds, bound, x_axis, y_axis, light_dir);
	}
	if (count == 0) {
		return;
	}

	ShadowBounds fit = split_bounds;
	for (int axis = 0; axis < 2; axis++) {
		fit.min[axis]   = fmaxf(split_bounds.min[axis], caster_bounds.min[axis]);
		fit.max[axis]   = fminf(split_bounds.max[axis], caster_bounds.max[axis]);
		const float pad = 2.0f * (fit.max[axis] - fit.min[axis]) / (float)FOG_SHADOW_MAP_SIZE;
		fit.min[axis] -= pad;
		fit.max[axis] += pad;
	}
	float center[2];
	float extent[2];
	float world_per_texel[2];
	shadow_stabilize_fit(scene, &scene->fog_shadow_fit_history, FOG_SHADOW_MAP_SIZE, desc, light_dir, x_axis,
						 y_axis, &fit, frustum.radius, FOG_SHADOW_MAP_SIZE, center, extent, world_per_texel);

	/* As for the cascades, the depth range is snapped so that it doesn't
	 * change with every small move. */
	const float  max_world_per_texel = fmaxf(world_per_texel[0], world_per_texel[1]);
	const float  depth_margin        = fmaxf(max_world_per_texel * 8.0f, 1.0f);
	const float  depth_quantum       = fmaxf(max_world_per_texel * 16.0f, 1.0f);
	const double origin_z            = shadow_dot_origin(desc->world_origin, light_dir);
	const float  z_min = (float)(floor((origin_z + (double)split_bounds.min[2] - (double)depth_margin) /
									   (double)depth_quantum) *
									 (double)depth_quantum -
								 origin_z);
	const float  z_top = fmaxf(split_bounds.max[2], caster_bounds.max[2]) + depth_margin;
	const float  z_max = z_min + ceilf(fmaxf(z_top - z_min, depth_quantum) / depth_quantum) * depth_quantum;
	shadow_build_matrix(scene->fog_shadow_view_proj, x_axis, y_axis, light_dir, center[0], center[1],
						extent[0], extent[1], z_min, z_max);
	scene->fog_shadow_bias         = 2.0f * max_world_per_texel / (z_max - z_min);
	scene->fog_shadow_caster_count = count;
	scene->fog_shadow_active       = 1;
}

AeronTexture* AeronSceneDirectionalShadow_FogMap(struct AeronScene3D* scene, float view_proj[16],
												 float params[4]) {
	memset(view_proj, 0, 16 * sizeof(float));
	memset(params, 0, 4 * sizeof(float));
	if (scene->fog_shadow_active && scene->fog_shadow_map) {
		memcpy(view_proj, scene->fog_shadow_view_proj, 16 * sizeof(float));
		params[0] = 1.0f;
		params[1] = scene->fog_shadow_bias;
		return Aeron_DepthTargetGetTexture(scene->fog_shadow_map);
	}
	return scene->shadow_fallback ? Aeron_DepthTargetGetTexture(scene->shadow_fallback) : NULL;
}

void AeronSceneDirectionalShadow_EnterView(struct AeronScene3D* scene) {
	if (!scene || !scene->shadow_stats.active) {
		return;
	}
	/* The shaders pick a cascade from the depth along the camera's forward
	 * axis, so they need the camera of the view they draw. */
	float camera_rotation[9];
	AeronSceneInternal_QuatToMat3(scene->camera.ori, camera_rotation);
	for (int axis = 0; axis < 3; axis++) {
		scene->shadow_uniform.camera_pos[axis]     = scene->camera.pos[axis];
		scene->shadow_uniform.camera_forward[axis] = camera_rotation[2 * 3 + axis];
	}
	if (scene->shadow_stats.receiver_local_active) {
		memcpy(scene->receiver_local_shadow_uniform.camera_pos, scene->shadow_uniform.camera_pos,
			   sizeof scene->receiver_local_shadow_uniform.camera_pos);
		memcpy(scene->receiver_local_shadow_uniform.camera_forward, scene->shadow_uniform.camera_forward,
			   sizeof scene->receiver_local_shadow_uniform.camera_forward);
	}
}

int AeronSceneDirectionalShadow_Prepare(struct AeronScene3D* scene) {
	if (!scene) {
		return 0;
	}
	memset(&scene->shadow_uniform, 0, sizeof scene->shadow_uniform);
	memset(&scene->receiver_local_shadow_uniform, 0, sizeof scene->receiver_local_shadow_uniform);
	memset(&scene->shadow_stats, 0, sizeof scene->shadow_stats);
	memset(scene->shadow_caster_count, 0, sizeof scene->shadow_caster_count);
	scene->receiver_local_shadow_caster_count = 0;
	scene->receiver_local_owned               = 0;
	scene->receiver_local_empty               = 0;
	scene->shadow_atlas_empty                 = 0;
	scene->fog_shadow_active                  = 0;
	scene->fog_shadow_caster_count            = 0;
	if (!shadow_ensure_common(scene)) {
		return 0;
	}

	AeronSceneDirectionalShadowDesc desc = scene->directional_shadow;
	float light_dir[3]                   = { desc.light_dir[0], desc.light_dir[1], desc.light_dir[2] };
	if (!desc.enabled || !shadow_normalize3(light_dir)) {
		memset(scene->shadow_fit_history, 0, sizeof scene->shadow_fit_history);
		memset(&scene->fog_shadow_fit_history, 0, sizeof scene->fog_shadow_fit_history);
		return 1;
	}
	desc.cascade_count = desc.cascade_count < 1 ? 1 : desc.cascade_count;
	if (desc.cascade_count > AERON_SCENE_SHADOW_MAX_CASCADES) {
		desc.cascade_count = AERON_SCENE_SHADOW_MAX_CASCADES;
	}
	if (desc.fit_mode > AERON_SCENE_SHADOW_FIT_SCENE_DEPENDENT) {
		desc.fit_mode = AERON_SCENE_SHADOW_FIT_STABLE;
	}
	desc.atlas_size         = shadow_sanitize_atlas(desc.atlas_size);
	desc.max_distance       = fmaxf(desc.max_distance, scene->camera.near_z + 1.0f);
	desc.split_lambda       = fminf(fmaxf(desc.split_lambda, 0.0f), 1.0f);
	desc.explicit_splits    = desc.explicit_splits ? 1 : 0;
	const float split_gap   = 0.001f;
	desc.split_positions[0] = fminf(fmaxf(desc.split_positions[0], split_gap), 1.0f - 3.0f * split_gap);
	desc.split_positions[1] =
		fminf(fmaxf(desc.split_positions[1], desc.split_positions[0] + split_gap), 1.0f - 2.0f * split_gap);
	desc.split_positions[2] =
		fminf(fmaxf(desc.split_positions[2], desc.split_positions[1] + split_gap), 1.0f - split_gap);
	desc.light_angular_radius_degrees = fminf(fmaxf(desc.light_angular_radius_degrees, 0.0f), 5.0f);
	desc.max_filter_radius            = fminf(fmaxf(desc.max_filter_radius, 1.0f), 16.0f);
	desc.pcss_min_filter_radius = fminf(fmaxf(desc.pcss_min_filter_radius, 0.5f), desc.max_filter_radius);
	desc.normal_bias_texels     = fminf(fmaxf(desc.normal_bias_texels, 0.0f), 4.0f);
	desc.depth_bias_texels      = fminf(fmaxf(desc.depth_bias_texels, 0.0f), 4.0f);
	for (int axis = 0; axis < 3; axis++) {
		if (!isfinite(desc.world_origin[axis])) {
			desc.world_origin[axis] = 0.0;
		}
	}
	desc.transition_fraction    = fminf(fmaxf(desc.transition_fraction, 0.0f), 0.5f);
	desc.distance_fade_fraction = fminf(fmaxf(desc.distance_fade_fraction, 0.0f), 0.5f);
	desc.receiver_local_near_distance =
		isfinite(desc.receiver_local_near_distance) ? fmaxf(desc.receiver_local_near_distance, 0.0f) : 0.0f;
	desc.debug_atlas = desc.debug_atlas ? 1 : 0;
	desc.debug_atlas_cascade =
		desc.debug_atlas_cascade < -1
			? -1
			: (desc.debug_atlas_cascade >= (int)desc.cascade_count ? (int)desc.cascade_count - 1
																   : desc.debug_atlas_cascade);
	if (!shadow_ensure_resources(scene, desc.atlas_size)) {
		return 0;
	}

	float       x_axis[3];
	const float reference[3] = {
		0.0f,
		fabsf(light_dir[2]) < 0.9f ? 0.0f : 1.0f,
		fabsf(light_dir[2]) < 0.9f ? 1.0f : 0.0f,
	};
	shadow_cross3(x_axis, reference, light_dir);
	if (!shadow_normalize3(x_axis)) {
		return 0;
	}
	float y_axis[3];
	shadow_cross3(y_axis, light_dir, x_axis);
	shadow_normalize3(y_axis);

	const float camera_near = fmaxf(scene->camera.near_z, 0.001f);
	float       split_edges[AERON_SCENE_SHADOW_MAX_CASCADES + 1];
	split_edges[0] = camera_near;
	if (desc.explicit_splits) {
		for (uint32_t i = 1; i < desc.cascade_count; i++) {
			split_edges[i] = camera_near + (desc.max_distance - camera_near) * desc.split_positions[i - 1];
		}
		split_edges[desc.cascade_count] = desc.max_distance;
	} else {
		for (uint32_t i = 1; i <= desc.cascade_count; i++) {
			const float fraction      = (float)i / (float)desc.cascade_count;
			const float uniform_split = camera_near + (desc.max_distance - camera_near) * fraction;
			const float log_split     = camera_near * powf(desc.max_distance / camera_near, fraction);
			split_edges[i]            = uniform_split + (log_split - uniform_split) * desc.split_lambda;
		}
	}

	float camera_rotation[9];
	AeronSceneInternal_QuatToMat3(scene->camera.ori, camera_rotation);
	for (int axis = 0; axis < 3; axis++) {
		scene->shadow_uniform.camera_pos[axis]     = scene->camera.pos[axis];
		scene->shadow_uniform.camera_forward[axis] = camera_rotation[2 * 3 + axis];
	}
	scene->shadow_uniform.params[0] = 1.0f;
	scene->shadow_uniform.params[1] = (float)desc.cascade_count;
	scene->shadow_uniform.params[3] = desc.debug_cascades ? 1.0f : 0.0f;
	scene->shadow_uniform.bias[0]   = desc.normal_bias_texels;
	scene->shadow_uniform.bias[1]   = desc.depth_bias_texels;
	scene->shadow_uniform.bias[3]   = desc.max_distance;
	scene->shadow_uniform.fade[0]   = desc.max_distance * (1.0f - desc.distance_fade_fraction);
	scene->shadow_uniform.fade[1]   = desc.max_distance;
	scene->shadow_uniform.fade[2]   = 1.0f / (float)desc.atlas_size;
	scene->shadow_uniform.fade[3]   = 1.0f / (float)desc.atlas_size;
	scene->shadow_uniform.pcss[1] =
		tanf(desc.light_angular_radius_degrees * (3.14159265358979323846f / 180.0f));
	scene->shadow_uniform.pcss[2] = desc.max_filter_radius;
	scene->shadow_uniform.pcss[3] = desc.pcss_min_filter_radius;
	/* Keep blocker estimation deterministic. FSR accumulates only the
	 * temporally rotated final PCSS coverage samples. */
	scene->shadow_uniform.pcss_temporal[0] = scene->temporal_active_mode != AERON_TEMPORAL_OFF ? 1.0f : 0.0f;
	scene->shadow_uniform.pcss_temporal[1] = (float)(scene->temporal_phase & 4095u);
	memcpy(scene->shadow_uniform.light_dir, light_dir, sizeof light_dir);

	const uint32_t tile_size      = desc.cascade_count == 1 ? desc.atlas_size : desc.atlas_size / 2;
	const uint32_t usable_size    = tile_size - 2u * AERON_SCENE_SHADOW_GUARD_TEXELS;
	const int      combined_count = scene->instance_count + scene->shadow_only_count;
	/* One entry per caster, in the scene: they don't fit the stack. */
	AeronSceneInstanceBox* object_bounds  = scene->shadow_object_bounds;
	uint16_t*              object_indices = scene->shadow_object_indices;
	uint8_t*               bound_valid    = scene->shadow_bound_valid;
	uint8_t*               caster_valid   = scene->shadow_caster_valid;
	if (combined_count > 0) {
		memset(bound_valid, 0, (size_t)combined_count);
		memset(caster_valid, 0, (size_t)combined_count);
	}
	scene->shadow_stats.candidate_count = 0;
	for (int candidate = 0; candidate < combined_count; candidate++) {
		const uint16_t encoded =
			candidate < scene->instance_count
				? (uint16_t)candidate
				: (uint16_t)(AERON_SCENE_SHADOW_ONLY_BASE + candidate - scene->instance_count);
		const AeronSceneMeshInstance* instance = shadow_caster(scene, encoded);
		if (!instance ||
			!AeronSceneInternal_InstanceBox(instance, x_axis, y_axis, light_dir, &object_bounds[candidate])) {
			continue;
		}
		object_indices[candidate] = encoded;
		bound_valid[candidate]    = 1;
		/* An instance small on screen is far away, and so is its shadow
		 * (AeronScene_SetSmallInstanceCull). An instance outside the frustum
		 * has no size: it still casts. */
		const int small =
			candidate < scene->instance_count &&
			scene->prepared_instances[candidate].screen_size_px < scene->small_cull_frame_shadow_px;
		if ((instance->shadow_flags &
			 (AERON_SCENE_INSTANCE_NO_CAST_SHADOW | AERON_SCENE_INSTANCE_CAST_RECEIVER_LOCAL_ONLY)) == 0 &&
			instance->mesh && (instance->mesh->opaque_index_count + instance->mesh->mask_index_count) != 0 &&
			!small) {
			caster_valid[candidate] = 1;
			scene->shadow_stats.candidate_count++;
		}
	}

	/* Before the cascades: they leave out the receivers this map serves. */
	shadow_prepare_receiver_local(scene, &desc, light_dir, x_axis, y_axis);
	uint32_t cascade_casters = 0;
	for (uint32_t cascade = 0; cascade < desc.cascade_count; cascade++) {
		shadow_prepare_cascade(scene, &desc, light_dir, x_axis, y_axis, split_edges, cascade, usable_size,
							   object_bounds, object_indices, bound_valid, caster_valid, combined_count);
		cascade_casters += scene->shadow_caster_count[cascade];
	}
	shadow_prepare_fog(scene, &desc, light_dir, x_axis, y_axis, object_bounds, object_indices, caster_valid,
					   combined_count);
	if (scene->fog_shadow_active && !scene->fog_shadow_map) {
		scene->fog_shadow_map    = Aeron_CreateDepthTarget(&(AeronDepthTargetDesc) {
			.width      = (int)FOG_SHADOW_MAP_SIZE,
			.height     = (int)FOG_SHADOW_MAP_SIZE,
			.format     = AERON_TEXTURE_FORMAT_D32_FLOAT,
			.sampled    = 1,
			.debug_name = "scene.fog_shadow",
		});
		scene->fog_shadow_active = scene->fog_shadow_map != NULL;
	}
	/* The debug views read the atlas and the cascade metadata. */
	scene->shadow_atlas_empty  = cascade_casters == 0 && !desc.debug_cascades && !desc.debug_atlas ? 1u : 0u;
	scene->shadow_stats.active = 1;
	scene->shadow_stats.atlas_size          = desc.atlas_size;
	scene->shadow_stats.cascade_count       = desc.cascade_count;
	scene->shadow_stats.fit_mode            = desc.fit_mode;
	scene->shadow_stats.dropped_shadow_only = (uint32_t)scene->shadow_only_dropped;
	scene->directional_shadow               = desc;
	return 1;
}

static void shadow_draw_class(struct AeronScene3D* scene, AeronRenderPass* pass, const float view_proj[16],
							  const uint16_t* casters, uint16_t caster_count, int masked, int both_faces,
							  uint32_t* triangle_count) {
	const AeronSceneMesh*  bound_mesh     = NULL;
	AeronGraphicsPipeline* bound_pipeline = NULL;
	AeronSampler*          atlas_sampler  = scene->mesh_sampler ? scene->mesh_sampler : scene->pbr_sampler;
	for (uint16_t item = 0; item < caster_count; item++) {
		const AeronSceneMeshInstance* instance = shadow_caster(scene, casters[item]);
		const AeronSceneMesh*         mesh     = instance ? instance->mesh : NULL;
		if (!mesh || !mesh->vbo || !mesh->ibo) {
			continue;
		}
		const uint32_t index_count = masked ? mesh->mask_index_count : mesh->opaque_index_count;
		if (index_count == 0) {
			continue;
		}
		AeronCullMode cull =
			!both_faces && (instance->shadow_flags & AERON_SCENE_INSTANCE_SHADOW_DOUBLE_SIDED) == 0 &&
					instance->cull_mode <= AERON_CULL_BACK
				? (AeronCullMode)instance->cull_mode
				: AERON_CULL_NONE;
		AeronGraphicsPipeline* pipeline = masked ? scene->shadow_mask_pipes[cull] : scene->shadow_pipes[cull];
		if (!pipeline) {
			pipeline =
				masked ? scene->shadow_mask_pipes[AERON_CULL_NONE] : scene->shadow_pipes[AERON_CULL_NONE];
		}
		if (pipeline != bound_pipeline) {
			bound_pipeline = pipeline;
			Aeron_BindGraphicsPipeline(pass, pipeline);
		}
		if (mesh != bound_mesh) {
			bound_mesh = mesh;
			Aeron_BindVertexBuffer(pass, 0, mesh->vbo, 0);
			/* The opaque range has its own copy, which shares vertices that
			 * differ only by normal or UV (AeronSceneMesh.shadow_ibo). The
			 * mask range's alpha test needs the UVs. */
			Aeron_BindIndexBuffer(pass, !masked && mesh->shadow_ibo ? mesh->shadow_ibo : mesh->ibo,
								  AERON_INDEX_FORMAT_UINT32, 0);
			Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 1, mesh->tag_group_buffer);
			if (masked) {
				Aeron_BindTextureSampler(
					pass, AERON_SHADER_STAGE_FRAGMENT, 0,
					mesh->atlas[0] ? mesh->atlas[0] : AeronSceneInternal_WhiteArrayTexture(), atlas_sampler);
				Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 0, mesh->material_buffer);
				Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_FRAGMENT, 1, mesh->variant_buffer);
			}
		}
		ShadowVsBlock block;
		memset(&block, 0, sizeof block);
		memcpy(block.view_proj, view_proj, sizeof block.view_proj);
		memcpy(block.model_to_world, instance->transform, sizeof block.model_to_world);
		block.mesh_table_base =
			AeronSceneStorage_ShadowTableBase(scene, casters[item], &block.table_component_count);
		uint32_t variant = instance->variant;
		if (variant >= mesh->variant_rows)
			variant = mesh->variant_rows ? mesh->variant_rows - 1u : 0u;
		block.variant_row_base    = variant * mesh->variant_groups_per_row;
		block.variant_group_count = mesh->variant_groups_per_row;
		block.material_count      = mesh->material_count;
		block.hidden_tag_groups   = instance->hidden_tag_groups;
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &block, sizeof block);
		const uint32_t index_offset = masked ? mesh->mask_index_offset : 0u;
		Aeron_DrawIndexed(pass, index_count, index_offset, 0);
		*triangle_count += index_count / 3u;
	}
}

static void shadow_draw_list(struct AeronScene3D* scene, AeronRenderPass* pass, const float view_proj[16],
							 const uint16_t* casters, uint16_t caster_count, uint32_t* triangle_count) {
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 0, scene->mesh_table_buffer);
	shadow_draw_class(scene, pass, view_proj, casters, caster_count, 0, 0, triangle_count);
	shadow_draw_class(scene, pass, view_proj, casters, caster_count, 1, 0, triangle_count);
}

int AeronSceneDirectionalShadow_DrawDepth(struct AeronScene3D* scene, AeronRenderPass* pass,
										  const float view_proj[16], const uint16_t* casters,
										  uint16_t caster_count) {
	if (!scene || !pass || !shadow_ensure_draw(scene)) {
		return 0;
	}
	uint32_t triangles = 0;
	Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 0, scene->mesh_table_buffer);
	shadow_draw_class(scene, pass, view_proj, casters, caster_count, 0, 1, &triangles);
	shadow_draw_class(scene, pass, view_proj, casters, caster_count, 1, 1, &triangles);
	return 1;
}

static int shadow_render_atlas(struct AeronScene3D* scene, AeronCommandBuffer* command_buffer) {
	AeronRenderPass* pass = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
		.depth_target = scene->shadow_atlas,
		.viewport = { 0, 0, (int)scene->shadow_resource_atlas_size, (int)scene->shadow_resource_atlas_size },
		.scissor  = { 0, 0, (int)scene->shadow_resource_atlas_size, (int)scene->shadow_resource_atlas_size },
		.clear_depth       = 1,
		.clear_depth_value = 0.0f,
		.command_buffer    = command_buffer,
		.debug_label       = "Directional shadows",
	});
	if (!pass) {
		return 0;
	}

	const uint32_t cascade_count = scene->directional_shadow.cascade_count;
	const uint32_t tile_size =
		cascade_count == 1 ? scene->shadow_resource_atlas_size : scene->shadow_resource_atlas_size / 2;
	const int usable_size = (int)tile_size - 2 * AERON_SCENE_SHADOW_GUARD_TEXELS;
	for (uint32_t cascade = 0; cascade < cascade_count; cascade++) {
		char label[32];
		snprintf(label, sizeof label, "Cascade %u", cascade);
		Aeron_GpuDebugPush(command_buffer, label);
		const AeronRectI tile = {
			(int)((cascade & 1u) * tile_size) + AERON_SCENE_SHADOW_GUARD_TEXELS,
			(int)((cascade >> 1u) * tile_size) + AERON_SCENE_SHADOW_GUARD_TEXELS,
			usable_size,
			usable_size,
		};
		Aeron_SetViewport(pass, &tile);
		Aeron_SetScissor(pass, &tile);
		shadow_draw_list(scene, pass, scene->shadow_uniform.view_proj[cascade],
						 scene->shadow_casters[cascade], scene->shadow_caster_count[cascade],
						 &scene->shadow_stats.triangle_count[cascade]);
		Aeron_GpuDebugPop(command_buffer);
	}
	Aeron_EndRenderPass(pass);
	return 1;
}

int AeronSceneDirectionalShadow_Render(struct AeronScene3D* scene, AeronCommandBuffer* command_buffer) {
	if (!scene || !command_buffer || !scene->storage_ready) {
		return 0;
	}
	if (!scene->shadow_stats.active) {
		return 1;
	}
	if (!scene->shadow_atlas) {
		return 0;
	}
	/* An empty atlas is never sampled (the binds disable it). */
	if (!scene->shadow_atlas_empty && !shadow_render_atlas(scene, command_buffer)) {
		return 0;
	}
	if (scene->fog_shadow_active) {
		AeronRenderPass* fog_pass = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
			.depth_target      = scene->fog_shadow_map,
			.viewport          = { 0, 0, (int)FOG_SHADOW_MAP_SIZE, (int)FOG_SHADOW_MAP_SIZE },
			.scissor           = { 0, 0, (int)FOG_SHADOW_MAP_SIZE, (int)FOG_SHADOW_MAP_SIZE },
			.clear_depth       = 1,
			.clear_depth_value = 0.0f,
			.command_buffer    = command_buffer,
			.debug_label       = "Fog shadow",
		});
		if (!fog_pass) {
			return 0;
		}
		uint32_t triangles = 0;
		shadow_draw_list(scene, fog_pass, scene->fog_shadow_view_proj, scene->fog_shadow_casters,
						 scene->fog_shadow_caster_count, &triangles);
		Aeron_EndRenderPass(fog_pass);
	}

	if (!scene->shadow_stats.receiver_local_active || !scene->receiver_local_shadow_atlas) {
		return 1;
	}
	const int        receiver_size  = (int)scene->receiver_local_shadow_size;
	const int        receiver_tiles = (int)scene->receiver_local_shadow_tiles;
	AeronRenderPass* receiver_pass  = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
		.depth_target      = scene->receiver_local_shadow_atlas,
		.viewport          = { 0, 0, receiver_size * receiver_tiles, receiver_size },
		.scissor           = { 0, 0, receiver_size * receiver_tiles, receiver_size },
		.clear_depth       = 1,
		.clear_depth_value = 0.0f,
		.command_buffer    = command_buffer,
		.debug_label       = "Receiver-local directional shadow",
	});
	if (!receiver_pass) {
		return 0;
	}
	scene->shadow_stats.receiver_local_triangle_count = 0;
	for (int tile = 0; tile < receiver_tiles; tile++) {
		const AeronRectI receiver_viewport = {
			tile * receiver_size + AERON_SCENE_SHADOW_GUARD_TEXELS,
			AERON_SCENE_SHADOW_GUARD_TEXELS,
			receiver_size - 2 * AERON_SCENE_SHADOW_GUARD_TEXELS,
			receiver_size - 2 * AERON_SCENE_SHADOW_GUARD_TEXELS,
		};
		uint32_t triangles = 0;
		Aeron_SetViewport(receiver_pass, &receiver_viewport);
		Aeron_SetScissor(receiver_pass, &receiver_viewport);
		shadow_draw_list(scene, receiver_pass, scene->receiver_local_shadow_uniform.view_proj[tile],
						 scene->receiver_local_shadow_casters, scene->receiver_local_shadow_caster_count,
						 &triangles);
		scene->shadow_stats.receiver_local_triangle_count += triangles;
	}
	Aeron_EndRenderPass(receiver_pass);
	return 1;
}

/* The `depth_slot` of shadow_bind_map for a shader without the raw depth. */
#define SHADOW_NO_DEPTH_SLOT UINT32_MAX

static void shadow_bind_map(struct AeronScene3D* scene, AeronRenderPass* render_pass,
							const AeronSceneDirectionalShadowUniform* active_uniform,
							AeronDepthTarget* active_atlas, int active, uint32_t comparison_slot,
							uint32_t depth_slot, uint32_t uniform_slot) {
	AeronSceneDirectionalShadowUniform        disabled;
	const AeronSceneDirectionalShadowUniform* uniform = active_uniform;
	if (!active) {
		memset(&disabled, 0, sizeof disabled);
		uniform = &disabled;
	}
	Aeron_BindUniformData(render_pass, AERON_SHADER_STAGE_FRAGMENT, uniform_slot, uniform, sizeof *uniform);
	Aeron_BindTextureSampler(render_pass, AERON_SHADER_STAGE_FRAGMENT, comparison_slot,
							 Aeron_DepthTargetGetTexture(active ? active_atlas : scene->shadow_fallback),
							 scene->shadow_sampler);
	if (depth_slot != SHADOW_NO_DEPTH_SLOT) {
		Aeron_BindTextureSampler(render_pass, AERON_SHADER_STAGE_FRAGMENT, depth_slot,
								 Aeron_DepthTargetGetTexture(active ? active_atlas : scene->shadow_fallback),
								 scene->shadow_depth_sampler);
	}
}

void AeronSceneDirectionalShadow_Bind(struct AeronScene3D* scene, AeronRenderPass* render_pass,
									  int raw_depth) {
	if (!scene || !render_pass || !shadow_ensure_common(scene)) {
		return;
	}
	const int active = scene->shadow_stats.active && scene->shadow_atlas && !scene->shadow_atlas_empty;
	shadow_bind_map(scene, render_pass, &scene->shadow_uniform, scene->shadow_atlas, active, 5,
					raw_depth ? 6 : SHADOW_NO_DEPTH_SLOT, 0);
}

void AeronSceneDirectionalShadow_BindAt(struct AeronScene3D* scene, AeronRenderPass* render_pass,
										uint32_t comparison_slot, uint32_t depth_slot) {
	if (!scene || !render_pass || !shadow_ensure_common(scene)) {
		return;
	}
	const int active = scene->shadow_stats.active && scene->shadow_atlas && !scene->shadow_atlas_empty;
	shadow_bind_map(scene, render_pass, &scene->shadow_uniform, scene->shadow_atlas, active, comparison_slot,
					depth_slot, 0);
}

void AeronSceneDirectionalShadow_BindForInstance(struct AeronScene3D* scene, AeronRenderPass* render_pass,
												 uint8_t shadow_flags, int raw_depth) {
	if (!scene || !render_pass || !shadow_ensure_common(scene)) {
		return;
	}
	const int use_receiver_local = (shadow_flags & AERON_SCENE_INSTANCE_USE_RECEIVER_LOCAL_SHADOW) != 0 &&
								   scene->shadow_stats.active && scene->shadow_stats.receiver_local_active &&
								   scene->receiver_local_shadow_atlas;
	const int receiver_local_empty = (shadow_flags & AERON_SCENE_INSTANCE_USE_RECEIVER_LOCAL_SHADOW) != 0 &&
									 scene->receiver_local_owned && scene->receiver_local_empty;
	const uint32_t depth_slot      = raw_depth ? 6 : SHADOW_NO_DEPTH_SLOT;
	if (use_receiver_local || receiver_local_empty) {
		shadow_bind_map(scene, render_pass, &scene->receiver_local_shadow_uniform,
						scene->receiver_local_shadow_atlas, !receiver_local_empty, 5, depth_slot, 0);
	} else {
		const int active = scene->shadow_stats.active && scene->shadow_atlas && !scene->shadow_atlas_empty;
		shadow_bind_map(scene, render_pass, &scene->shadow_uniform, scene->shadow_atlas, active, 5,
						depth_slot, 0);
	}
}

int AeronSceneDirectionalShadow_ReceiverLocalMode(const struct AeronScene3D* scene) {
	/* As BindForInstance chooses for receiver-local instances. */
	if (scene->receiver_local_owned && scene->receiver_local_empty) {
		return AERON_SHADOW_RECEIVER_LOCAL_UNSHADOWED;
	}
	if (scene->shadow_stats.active && scene->shadow_stats.receiver_local_active &&
		scene->receiver_local_shadow_atlas) {
		return AERON_SHADOW_RECEIVER_LOCAL_MAP;
	}
	return AERON_SHADOW_RECEIVER_LOCAL_CASCADES;
}

/* A camera-visible opaque or masked instance takes its shadow from the
 * half-resolution screen pass (pbr.c's screen_shadow rule); the cascades
 * there serve it unless it has its own receiver-local map. Without one,
 * the pass's cascade term is never read. */
static int shadow_screen_receivers(const struct AeronScene3D* scene) {
	const int local_from_cascades =
		AeronSceneDirectionalShadow_ReceiverLocalMode(scene) == AERON_SHADOW_RECEIVER_LOCAL_CASCADES;
	for (int i = 0; i < scene->instance_count; ++i) {
		const AeronSceneMeshInstance* instance = &scene->instances[i];
		const AeronSceneMesh*         mesh     = instance->mesh;
		if (mesh && scene->prepared_instances[i].view_mask &&
			(mesh->opaque_index_count + mesh->mask_index_count) != 0 &&
			(instance->shadow_flags & AERON_SCENE_INSTANCE_NO_RECEIVE_SHADOW) == 0 &&
			(local_from_cascades ||
			 (instance->shadow_flags & AERON_SCENE_INSTANCE_USE_RECEIVER_LOCAL_SHADOW) == 0)) {
			return 1;
		}
	}
	return 0;
}

void AeronSceneDirectionalShadow_BindScreen(struct AeronScene3D* scene, AeronRenderPass* render_pass) {
	if (!scene || !render_pass || !shadow_ensure_common(scene)) {
		return;
	}
	/* Debug views either need per-fragment cascade metadata from the inline
	 * path or replace the output with AO; do not evaluate an unused mask. */
	const int active = scene->shadow_stats.active && scene->shadow_atlas && !scene->shadow_atlas_empty &&
					   !scene->directional_shadow.debug_cascades && !scene->post.ssao_debug_viz &&
					   shadow_screen_receivers(scene);
	shadow_bind_map(scene, render_pass, &scene->shadow_uniform, scene->shadow_atlas, active, 2, 3, 1);
}

void AeronSceneDirectionalShadow_BindScreenReceiverLocal(struct AeronScene3D* scene,
														 AeronRenderPass*     render_pass) {
	if (!scene || !render_pass || !shadow_ensure_common(scene)) {
		return;
	}
	shadow_bind_map(
		scene, render_pass, &scene->receiver_local_shadow_uniform, scene->receiver_local_shadow_atlas,
		AeronSceneDirectionalShadow_ReceiverLocalMode(scene) == AERON_SHADOW_RECEIVER_LOCAL_MAP, 2, 3, 1);
}

void AeronSceneDirectionalShadow_BindDisabled(struct AeronScene3D* scene, AeronRenderPass* render_pass) {
	if (!scene || !render_pass || !shadow_ensure_common(scene)) {
		return;
	}
	AeronSceneDirectionalShadowUniform disabled;
	memset(&disabled, 0, sizeof disabled);
	Aeron_BindUniformData(render_pass, AERON_SHADER_STAGE_FRAGMENT, 0, &disabled, sizeof disabled);
	Aeron_BindTextureSampler(render_pass, AERON_SHADER_STAGE_FRAGMENT, 5,
							 Aeron_DepthTargetGetTexture(scene->shadow_fallback), scene->shadow_sampler);
	Aeron_BindTextureSampler(render_pass, AERON_SHADER_STAGE_FRAGMENT, 6,
							 Aeron_DepthTargetGetTexture(scene->shadow_fallback),
							 scene->shadow_depth_sampler);
}

int AeronSceneDirectionalShadow_DebugVisualize(struct AeronScene3D* scene,
											   AeronCommandBuffer*  command_buffer) {
	if (!scene || !command_buffer || !scene->directional_shadow.debug_atlas || !scene->shadow_stats.active ||
		!scene->shadow_atlas || !scene->scene_rt_out || !shadow_ensure_debug_pipeline(scene)) {
		return 0;
	}
	if (!AeronSceneTemporal_EnsureMutableOutput(scene, command_buffer)) {
		return 0;
	}
	AeronTexture* output = Aeron_RenderTargetGetTexture(scene->scene_rt_out);
	AeronTexture* atlas  = Aeron_DepthTargetGetTexture(scene->shadow_atlas);
	if (!output || !atlas) {
		return 0;
	}
	const ShadowDebugUniforms uniforms = {
		.output_size      = { (float)Aeron_TextureGetWidth(output), (float)Aeron_TextureGetHeight(output) },
		.cascade_count    = (float)scene->shadow_stats.cascade_count,
		.selected_cascade = (float)scene->directional_shadow.debug_atlas_cascade,
	};
	return AeronScenePost_Fullscreen(command_buffer, scene->shadow_debug_pipe, scene->scene_rt_out, &atlas,
									 &scene->shadow_depth_sampler, 1, &uniforms, sizeof uniforms,
									 "Directional shadow atlas visualization");
}

void AeronSceneDirectionalShadow_Release(struct AeronScene3D* scene) {
	if (!scene) {
		return;
	}
	for (int cull = 0; cull < 3; cull++) {
		if (scene->shadow_pipes[cull]) {
			Aeron_DestroyGraphicsPipeline(scene->shadow_pipes[cull]);
		}
		if (scene->shadow_mask_pipes[cull]) {
			Aeron_DestroyGraphicsPipeline(scene->shadow_mask_pipes[cull]);
		}
	}
	if (scene->shadow_vs) {
		Aeron_DestroyShader(scene->shadow_vs);
	}
	if (scene->shadow_fs) {
		Aeron_DestroyShader(scene->shadow_fs);
	}
	if (scene->shadow_mask_vs) {
		Aeron_DestroyShader(scene->shadow_mask_vs);
	}
	if (scene->shadow_mask_fs) {
		Aeron_DestroyShader(scene->shadow_mask_fs);
	}
	if (scene->shadow_debug_pipe) {
		Aeron_DestroyGraphicsPipeline(scene->shadow_debug_pipe);
	}
	if (scene->shadow_debug_vs) {
		Aeron_DestroyShader(scene->shadow_debug_vs);
	}
	if (scene->shadow_debug_fs) {
		Aeron_DestroyShader(scene->shadow_debug_fs);
	}
	if (scene->shadow_sampler) {
		Aeron_DestroySampler(scene->shadow_sampler);
	}
	if (scene->shadow_depth_sampler) {
		Aeron_DestroySampler(scene->shadow_depth_sampler);
	}
	if (scene->shadow_atlas) {
		Aeron_DestroyDepthTarget(scene->shadow_atlas);
	}
	if (scene->receiver_local_shadow_atlas) {
		Aeron_DestroyDepthTarget(scene->receiver_local_shadow_atlas);
	}
	if (scene->fog_shadow_map) {
		Aeron_DestroyDepthTarget(scene->fog_shadow_map);
	}
	if (scene->shadow_fallback) {
		Aeron_DestroyDepthTarget(scene->shadow_fallback);
	}
}
