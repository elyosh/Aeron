/* Generic articulated mesh-overlay pass. See mesh_overlay.h. */

#include "internal.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct OverlayVertexUniforms {
	float    view_proj[16];
	float    transform[16];
	/* The depth bias, and 1 when the fog fades the colour as well as the
	 * alpha. */
	float    params[4];
	uint32_t mesh_table_base;
	uint32_t table_component_count;
	uint32_t         _pad[2];
	AeronSceneFogGPU fog;
} OverlayVertexUniforms;

typedef char OverlayVertexUniformsSizeCheck[sizeof(OverlayVertexUniforms) == 368 ? 1 : -1];

typedef struct OverlayFragmentUniforms {
	float uv_xform[4];
	float uv_rect[4];
	float color[4];
	float layer[4]; /* array textures: layer, max mip level, clamp outside uv_rect */
} OverlayFragmentUniforms;

/* The lit shaders' block, at fragment slot 3. */
typedef struct OverlayLitUniforms {
	OverlayFragmentUniforms base;
	/* 1 when the visibility pass holds the key light's shadow, 1 when the
	 * image is premultiplied (PMA blending). */
	float shading[4];
} OverlayLitUniforms;

/* The uniform block with a projected overlay's images. Both the vertex and
 * the fragment shader read it (see scene_mesh_projection.hlsli). */
typedef struct OverlayProjectedUniforms {
	uint32_t                 count;
	uint32_t                 _pad[3];
	AeronSceneMeshProjection projections[AERON_SCENE_MESH_PROJECTIONS_MAX];
} OverlayProjectedUniforms;

typedef char OverlayProjectionSizeCheck[sizeof(AeronSceneMeshProjection) == 96 ? 1 : -1];
typedef char OverlayProjectedUniformsSizeCheck
	[sizeof(OverlayProjectedUniforms) == 16 + 96 * AERON_SCENE_MESH_PROJECTIONS_MAX ? 1 : -1];

void AeronScene_AddMeshProjectedOverlay(AeronScene3D* scene, const AeronSceneMeshProjectedOverlayDesc* overlay) {
	if (!scene || !overlay || !overlay->mesh || !overlay->mesh->vbo || !overlay->mesh->ibo ||
		overlay->mesh->index_count == 0 || !overlay->texture || !overlay->projections ||
		overlay->projection_count == 0 || overlay->projection_count > AERON_SCENE_MESH_PROJECTIONS_MAX) {
		return;
	}
	if (scene->overlay_count >= AERON_SCENE_MAX_MESH_OVERLAYS) {
		if (!scene->overlays_dropped) {
			Aeron_LogWarn("aeron.scene", "mesh-overlay cap hit; dropping");
		}
		scene->overlays_dropped++;
		return;
	}
	const uint32_t required = scene->overlay_projection_count + overlay->projection_count;
	if (required > scene->overlay_projection_cap) {
		uint32_t new_capacity = scene->overlay_projection_cap ? scene->overlay_projection_cap : 16u;
		while (new_capacity < required) {
			new_capacity *= 2u;
		}
		void* resized =
			realloc(scene->overlay_projections, (size_t)new_capacity * sizeof *scene->overlay_projections);
		if (!resized) {
			scene->overlays_dropped++;
			return;
		}
		scene->overlay_projections    = (AeronSceneMeshProjection*)resized;
		scene->overlay_projection_cap = new_capacity;
	}
	AeronSceneMeshOverlayEntry* entry = &scene->overlays[scene->overlay_count++];
	memset(entry, 0, sizeof *entry);
	entry->projected_mesh   = overlay->mesh;
	entry->texture          = overlay->texture;
	entry->mesh_table       = overlay->mesh_table;
	entry->cull_mode        = overlay->cull_mode <= AERON_CULL_BACK ? overlay->cull_mode : AERON_CULL_NONE;
	entry->depth_bias       = overlay->depth_bias_view;
	entry->projection_first = scene->overlay_projection_count;
	entry->projection_count = overlay->projection_count;
	memcpy(entry->transform, overlay->transform, sizeof entry->transform);
	memcpy(&scene->overlay_projections[scene->overlay_projection_count], overlay->projections,
		   (size_t)overlay->projection_count * sizeof *overlay->projections);
	scene->overlay_projection_count = required;
}

void AeronScene_AddMeshOverlay(AeronScene3D* scene, const AeronSceneMeshOverlayDesc* overlay) {
	if (!scene || !overlay || !overlay->vertices || overlay->vertex_count == 0 ||
		(!overlay->texture && !overlay->texture_array)) {
		return;
	}
	if (scene->overlay_count >= AERON_SCENE_MAX_MESH_OVERLAYS ||
		overlay->vertex_count > AERON_SCENE_MAX_OVERLAY_VERTS - scene->overlay_vertex_count) {
		if (!scene->overlays_dropped) {
			Aeron_LogWarn("aeron.scene", "mesh-overlay cap hit; dropping");
		}
		scene->overlays_dropped++;
		return;
	}
	const uint32_t required_vertex_count = scene->overlay_vertex_count + overlay->vertex_count;
	if (required_vertex_count > scene->overlay_vertex_cap) {
		uint32_t new_capacity = scene->overlay_vertex_cap ? scene->overlay_vertex_cap : 4096u;
		while (new_capacity < required_vertex_count) {
			new_capacity *= 2u;
		}
		if (new_capacity > AERON_SCENE_MAX_OVERLAY_VERTS) {
			new_capacity = AERON_SCENE_MAX_OVERLAY_VERTS;
		}
		void* resized_vertices =
			realloc(scene->overlay_vertices, (size_t)new_capacity * sizeof *scene->overlay_vertices);
		if (!resized_vertices) {
			scene->overlays_dropped++;
			return;
		}
		scene->overlay_vertices   = (AeronSceneMeshOverlayVertex*)resized_vertices;
		scene->overlay_vertex_cap = new_capacity;
	}
	AeronSceneMeshOverlayEntry* entry = &scene->overlays[scene->overlay_count++];
	memset(entry, 0, sizeof *entry);
	entry->texture      = overlay->texture_array ? overlay->texture_array : overlay->texture;
	entry->array        = overlay->texture_array != NULL;
	entry->layer        = overlay->texture_layer;
	entry->max_lod      = overlay->texture_max_lod;
	entry->clamp        = overlay->texture_clamp != 0;
	entry->mesh_table   = overlay->mesh_table;
	entry->first_vertex = scene->overlay_vertex_count;
	entry->vertex_count = overlay->vertex_count;
	entry->blend        = overlay->blend < 3 ? overlay->blend : AERON_SCENE_MESH_OVERLAY_BLEND_ALPHA;
	entry->cull_mode    = overlay->cull_mode <= AERON_CULL_BACK ? overlay->cull_mode : AERON_CULL_NONE;
	entry->depth_bias   = overlay->depth_bias_view;
	entry->lit          = overlay->lit != 0;
	memcpy(entry->transform, overlay->transform, sizeof entry->transform);
	memcpy(entry->uv_xform, overlay->uv_xform, sizeof entry->uv_xform);
	memcpy(entry->uv_rect, overlay->uv_rect, sizeof entry->uv_rect);
	memcpy(entry->color, overlay->color, sizeof entry->color);
	memcpy(&scene->overlay_vertices[scene->overlay_vertex_count], overlay->vertices,
		   (size_t)overlay->vertex_count * sizeof *overlay->vertices);
	scene->overlay_vertex_count = required_vertex_count;
}

static AeronGraphicsPipeline* create_overlay_pipeline(AeronScene3D* scene, AeronShader* fragment_shader,
													  int blend_mode, AeronCullMode cull_mode) {
	AeronVertexAttributeDesc vertex_attributes[4] = {
		{ .location    = 0,
		  .buffer_slot = 0,
		  .format      = AERON_VERTEX_FORMAT_FLOAT3,
		  .offset      = (uint32_t)offsetof(AeronSceneMeshOverlayVertex, pos) },
		{ .location    = 1,
		  .buffer_slot = 0,
		  .format      = AERON_VERTEX_FORMAT_FLOAT2,
		  .offset      = (uint32_t)offsetof(AeronSceneMeshOverlayVertex, uv) },
		{ .location    = 2,
		  .buffer_slot = 0,
		  .format      = AERON_VERTEX_FORMAT_FLOAT,
		  .offset      = (uint32_t)offsetof(AeronSceneMeshOverlayVertex, component) },
		{ .location    = 3,
		  .buffer_slot = 0,
		  .format      = AERON_VERTEX_FORMAT_FLOAT3,
		  .offset      = (uint32_t)offsetof(AeronSceneMeshOverlayVertex, normal) },
	};
	AeronVertexBufferLayoutDesc vertex_buffer_layout = { .slot = 0,
														 .stride =
															 (uint32_t)sizeof(AeronSceneMeshOverlayVertex) };
	AeronColorTargetStateDesc   color_targets[1]     = { 0 };
	color_targets[0].format                          = scene->color_format;
	if (blend_mode == AERON_SCENE_MESH_OVERLAY_BLEND_ADDITIVE) {
		color_targets[0].blend = (AeronBlendStateDesc) { .enabled   = 1,
														 .src_color = AERON_BLEND_ONE,
														 .dst_color = AERON_BLEND_ONE,
														 .color_op  = AERON_BLEND_OP_ADD,
														 .src_alpha = AERON_BLEND_ZERO,
														 .dst_alpha = AERON_BLEND_ONE,
														 .alpha_op  = AERON_BLEND_OP_ADD };
	} else if (blend_mode == AERON_SCENE_MESH_OVERLAY_BLEND_PMA) {
		color_targets[0].blend = (AeronBlendStateDesc) { .enabled   = 1,
														 .src_color = AERON_BLEND_ONE,
														 .dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
														 .color_op  = AERON_BLEND_OP_ADD,
														 .src_alpha = AERON_BLEND_ONE,
														 .dst_alpha = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
														 .alpha_op  = AERON_BLEND_OP_ADD };
	} else {
		color_targets[0].blend = (AeronBlendStateDesc) { .enabled   = 1,
														 .src_color = AERON_BLEND_SRC_ALPHA,
														 .dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
														 .color_op  = AERON_BLEND_OP_ADD,
														 .src_alpha = AERON_BLEND_ONE,
														 .dst_alpha = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
														 .alpha_op  = AERON_BLEND_OP_ADD };
	}
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader       = scene->overlay_vs,
		.fragment_shader     = fragment_shader,
		.primitive_type      = AERON_PRIMITIVE_TRIANGLES,
		.cull_mode           = cull_mode,
		.vertex_buffers      = &vertex_buffer_layout,
		.vertex_buffer_count = 1,
		.attributes          = vertex_attributes,
		.attribute_count     = 4,
		.depth_format        = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.depth               = { .depth_test = 1, .depth_write = 0, .compare = AERON_COMPARE_GREATER_EQUAL },
		.color_target_count  = 1,
		.color_targets       = color_targets,
		.sample_count        = scene->sample_count,
	});
}

/* Creates a projected overlay pipeline for one fragment shader and one cull
 * mode. Its vertex input is the position and component of AeronGltfVertex,
 * and it blends with premultiplied alpha. */
static AeronGraphicsPipeline* create_projected_pipeline(AeronScene3D* scene, AeronShader* fragment_shader,
														AeronCullMode cull_mode) {
	AeronVertexAttributeDesc vertex_attributes[2] = {
		{ .location    = 0,
		  .buffer_slot = 0,
		  .format      = AERON_VERTEX_FORMAT_FLOAT3,
		  .offset      = (uint32_t)offsetof(AeronGltfVertex, pos) },
		{ .location    = 1,
		  .buffer_slot = 0,
		  .format      = AERON_VERTEX_FORMAT_FLOAT,
		  .offset      = (uint32_t)offsetof(AeronGltfVertex, component) },
	};
	AeronVertexBufferLayoutDesc vertex_buffer_layout = { .slot = 0, .stride = (uint32_t)sizeof(AeronGltfVertex) };
	AeronColorTargetStateDesc   color_targets[1]     = { 0 };
	color_targets[0].format                          = scene->color_format;
	color_targets[0].blend = (AeronBlendStateDesc) { .enabled   = 1,
													 .src_color = AERON_BLEND_ONE,
													 .dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
													 .color_op  = AERON_BLEND_OP_ADD,
													 .src_alpha = AERON_BLEND_ONE,
													 .dst_alpha = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
													 .alpha_op  = AERON_BLEND_OP_ADD };
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader       = scene->overlay_projected_vs,
		.fragment_shader     = fragment_shader,
		.primitive_type      = AERON_PRIMITIVE_TRIANGLES,
		.cull_mode           = cull_mode,
		.vertex_buffers      = &vertex_buffer_layout,
		.vertex_buffer_count = 1,
		.attributes          = vertex_attributes,
		.attribute_count     = 2,
		.depth_format        = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.depth               = { .depth_test = 1, .depth_write = 0, .compare = AERON_COMPARE_GREATER_EQUAL },
		.color_target_count  = 1,
		.color_targets       = color_targets,
		.sample_count        = scene->sample_count,
	});
}

static int ensure_overlay_resources(AeronScene3D* scene) {
	if (scene->overlay_tried) {
		return scene->overlay_pipes[0][0] != NULL;
	}
	scene->overlay_tried = 1;
	scene->overlay_vs =
		AeronSceneInternal_CompileFogShader("scene_mesh_overlay.vert", AERON_SHADER_STAGE_VERTEX, 0, 1, 1, 1);
	scene->overlay_fs =
		AeronSceneInternal_CompileShader("scene_mesh_overlay.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	scene->overlay_array_fs = AeronSceneInternal_CompileShader("scene_mesh_overlay_array.frag",
															   AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	/* The lit shaders: the image, the visibility, the diffuse environment
	 * and the two shadow textures; the shadow, light, scene lighting and
	 * overlay blocks; the point lights and the cluster data. */
	scene->overlay_lit_fs =
		AeronSceneInternal_CompileShader("scene_mesh_overlay_lit.frag", AERON_SHADER_STAGE_FRAGMENT, 5, 4, 2);
	scene->overlay_lit_array_fs = AeronSceneInternal_CompileShader("scene_mesh_overlay_lit_array.frag",
																   AERON_SHADER_STAGE_FRAGMENT, 5, 4, 2);
	if (!scene->overlay_vs || !scene->overlay_fs) {
		return 0;
	}
	scene->overlay_projected_vs = AeronSceneInternal_CompileFogShader("scene_mesh_projection.vert",
																	  AERON_SHADER_STAGE_VERTEX, 0, 2, 1, 1);
	for (int images = 0; images < AERON_SCENE_MESH_PROJECTIONS_MAX && scene->overlay_projected_vs; images++) {
		char name[48];
		snprintf(name, sizeof name, "scene_mesh_projection_%d.frag", images + 1);
		scene->overlay_projected_fs[images] =
			AeronSceneInternal_CompileShader(name, AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
		for (int cull_mode = 0; cull_mode < 3 && scene->overlay_projected_fs[images]; cull_mode++) {
			scene->overlay_projected_pipes[images][cull_mode] = create_projected_pipeline(
				scene, scene->overlay_projected_fs[images], (AeronCullMode)cull_mode);
		}
	}
	for (int blend_mode = 0; blend_mode < 3; blend_mode++) {
		for (int cull_mode = 0; cull_mode < 3; cull_mode++) {
			scene->overlay_pipes[blend_mode][cull_mode] =
				create_overlay_pipeline(scene, scene->overlay_fs, blend_mode, (AeronCullMode)cull_mode);
			if (scene->overlay_array_fs)
				scene->overlay_array_pipes[blend_mode][cull_mode] = create_overlay_pipeline(
					scene, scene->overlay_array_fs, blend_mode, (AeronCullMode)cull_mode);
			if (scene->overlay_lit_fs)
				scene->overlay_lit_pipes[blend_mode][cull_mode] = create_overlay_pipeline(
					scene, scene->overlay_lit_fs, blend_mode, (AeronCullMode)cull_mode);
			if (scene->overlay_lit_array_fs)
				scene->overlay_lit_array_pipes[blend_mode][cull_mode] = create_overlay_pipeline(
					scene, scene->overlay_lit_array_fs, blend_mode, (AeronCullMode)cull_mode);
		}
	}
	return scene->overlay_pipes[0][0] != NULL;
}

int AeronScene_PrepareMeshOverlays(AeronScene3D* scene) { return scene && ensure_overlay_resources(scene); }

int AeronSceneMeshOverlay_Prepare(AeronScene3D* scene, AeronCommandBuffer* command_buffer) {
	if (!scene || scene->overlay_count == 0 || !ensure_overlay_resources(scene)) {
		return 0;
	}
	scene->overlay_frame_ready = 0;
	/* Nothing to upload: projected overlays draw their mesh's own
	 * vertices. */
	if (scene->overlay_vertex_count == 0) {
		scene->overlay_frame_ready = 1;
		return 1;
	}
	const uint32_t vertex_data_size = scene->overlay_vertex_count * (uint32_t)sizeof *scene->overlay_vertices;
	if (!scene->overlay_vb || scene->overlay_vb_cap < vertex_data_size) {
		if (scene->overlay_vb) {
			Aeron_DestroyBuffer(scene->overlay_vb);
		}
		uint32_t new_capacity = scene->overlay_vb_cap ? scene->overlay_vb_cap : 64u * 1024u;
		while (new_capacity < vertex_data_size) {
			new_capacity *= 2u;
		}
		scene->overlay_vb =
			Aeron_CreateBuffer(&(AeronBufferDesc) { .size         = new_capacity,
													.usage        = AERON_BUFFER_USAGE_VERTEX,
													.memory_usage = AERON_MEMORY_USAGE_DYNAMIC,
													.debug_name   = "scene.mesh_overlays.vertices" });
		scene->overlay_vb_cap = scene->overlay_vb ? new_capacity : 0;
	}
	scene->overlay_frame_ready =
		scene->overlay_vb && Aeron_UploadBufferDataCmd(command_buffer, scene->overlay_vb, 0,
													   scene->overlay_vertices, vertex_data_size);
	return scene->overlay_frame_ready;
}

/* Binds what the lit shaders read besides their own block and image: the
 * key light's shadow map, the light and scene lighting blocks, the
 * visibility pass's output, the diffuse environment, the point lights and
 * the cluster data. */
static void bind_lighting(AeronScene3D* scene, AeronRenderPass* render_pass, AeronTexture* visibility) {
	AeronSceneDirectionalShadow_BindAt(scene, render_pass, 3, 4);
	AeronSceneInternal_BindFrameUniforms(scene, render_pass);
	Aeron_BindUniformData(render_pass, AERON_SHADER_STAGE_FRAGMENT, 2, &scene->lighting_uniform,
						  sizeof scene->lighting_uniform);
	scene->lighting_bound = scene->lighting_uniform;
	Aeron_BindTextureSampler(render_pass, AERON_SHADER_STAGE_FRAGMENT, 1,
							 visibility ? visibility : AeronSceneInternal_WhiteTexture(),
							 visibility ? scene->post_linear_sampler : scene->pbr_sampler);
	Aeron_BindTextureSampler(
		render_pass, AERON_SHADER_STAGE_FRAGMENT, 2,
		scene->pbr_environment_set ? scene->pbr_environment.diffuse : AeronSceneInternal_WhiteCubeTexture(),
		scene->pbr_environment_set ? scene->pbr_environment.sampler : scene->pbr_sampler);
	Aeron_BindStorageBuffer(render_pass, AERON_SHADER_STAGE_FRAGMENT, 0, scene->point_light_buffer);
	Aeron_BindStorageBuffer(render_pass, AERON_SHADER_STAGE_FRAGMENT, 1, scene->cluster_data_buffer);
}

/* Draws a projected overlay. It draws the mesh's own triangles once, for
 * all the overlay's images. */
static void draw_projected_overlay(AeronScene3D* scene, AeronRenderPass* render_pass,
								   const AeronSceneMeshOverlayEntry* overlay) {
	AeronGraphicsPipeline* pipeline =
		scene->overlay_projected_pipes[overlay->projection_count - 1][overlay->cull_mode];
	const AeronSceneMesh*  mesh     = overlay->projected_mesh;
	if (!pipeline) {
		return;
	}
	Aeron_BindGraphicsPipeline(render_pass, pipeline);
	Aeron_BindVertexBuffer(render_pass, 0, mesh->vbo, 0);
	Aeron_BindIndexBuffer(render_pass, mesh->ibo, AERON_INDEX_FORMAT_UINT32, 0);
	OverlayVertexUniforms vertex_uniforms;
	memset(&vertex_uniforms, 0, sizeof vertex_uniforms);
	memcpy(vertex_uniforms.view_proj, scene->jittered_view_proj, sizeof vertex_uniforms.view_proj);
	memcpy(vertex_uniforms.transform, overlay->transform, sizeof vertex_uniforms.transform);
	vertex_uniforms.params[0]             = overlay->depth_bias;
	vertex_uniforms.mesh_table_base       = overlay->mesh_table_base;
	vertex_uniforms.table_component_count = overlay->table_component_count;
	AeronSceneInternal_FogGPU(scene, &vertex_uniforms.fog);
	Aeron_BindUniformData(render_pass, AERON_SHADER_STAGE_VERTEX, 0, &vertex_uniforms, sizeof vertex_uniforms);
	OverlayProjectedUniforms images;
	memset(&images, 0, sizeof images);
	images.count = overlay->projection_count;
	memcpy(images.projections, &scene->overlay_projections[overlay->projection_first],
		   (size_t)overlay->projection_count * sizeof *images.projections);
	/* The vertex shader computes the UVs from this block. The fragment
	 * shader reads the rectangles and colours from it. */
	Aeron_BindUniformData(render_pass, AERON_SHADER_STAGE_VERTEX, 1, &images,
						  sizeof images);
	Aeron_BindUniformData(render_pass, AERON_SHADER_STAGE_FRAGMENT, 0, &images,
						  sizeof images);
	Aeron_BindTextureSampler(render_pass, AERON_SHADER_STAGE_FRAGMENT, 0, overlay->texture, scene->pbr_sampler);
	Aeron_DrawIndexed(render_pass, mesh->index_count, 0, 0);
}

void AeronSceneMeshOverlay_Draw(AeronScene3D* scene, AeronRenderPass* render_pass, AeronTexture* visibility) {
	if (!scene || !render_pass || !scene->storage_ready || !scene->overlay_frame_ready ||
		scene->overlay_count == 0) {
		return;
	}
	/* Lit overlays read the lights as the opaque instances did: without
	 * them they are left out. */
	const int lighting_ready =
		scene->cluster_ready && scene->point_light_buffer && scene->cluster_data_buffer;
	/* As the opaque instances take the key light's shadow from the
	 * visibility pass. */
	const int screen_shadow =
		visibility && scene->shadow_stats.active && !scene->directional_shadow.debug_cascades;
	/* An unlit overlay's block replaces the shadow block at slot 0. */
	int lighting_bound = 0;
	/* Nonzero while the shared overlay vertex buffer is bound. A projected
	 * overlay binds its mesh's vertex buffer instead. */
	int own_vertices_bound = 0;
	Aeron_BindStorageBuffer(render_pass, AERON_SHADER_STAGE_VERTEX, 0, scene->mesh_table_buffer);
	AeronSceneFogVolume_Bind(scene, render_pass, AERON_SHADER_STAGE_VERTEX);
	for (uint32_t overlay_index = 0; overlay_index < scene->overlay_count; overlay_index++) {
		const AeronSceneMeshOverlayEntry* overlay = &scene->overlays[overlay_index];
		AeronGraphicsPipeline*            pipeline;
		if (overlay->projected_mesh) {
			draw_projected_overlay(scene, render_pass, overlay);
			own_vertices_bound = 0;
			lighting_bound     = 0;
			continue;
		}
		if (!scene->overlay_vb) {
			continue;
		}
		if (!own_vertices_bound) {
			Aeron_BindVertexBuffer(render_pass, 0, scene->overlay_vb, 0);
			own_vertices_bound = 1;
		}
		if (overlay->lit) {
			pipeline = !lighting_ready  ? NULL
					   : overlay->array ? scene->overlay_lit_array_pipes[overlay->blend][overlay->cull_mode]
										: scene->overlay_lit_pipes[overlay->blend][overlay->cull_mode];
		} else {
			pipeline = overlay->array ? scene->overlay_array_pipes[overlay->blend][overlay->cull_mode]
									  : scene->overlay_pipes[overlay->blend][overlay->cull_mode];
		}
		if (!pipeline) {
			continue;
		}
		Aeron_BindGraphicsPipeline(render_pass, pipeline);
		if (overlay->lit && !lighting_bound) {
			bind_lighting(scene, render_pass, visibility);
			lighting_bound = 1;
		}
		OverlayVertexUniforms vertex_uniforms;
		memset(&vertex_uniforms, 0, sizeof vertex_uniforms);
		memcpy(vertex_uniforms.view_proj, scene->jittered_view_proj, sizeof vertex_uniforms.view_proj);
		memcpy(vertex_uniforms.transform, overlay->transform, sizeof vertex_uniforms.transform);
		vertex_uniforms.params[0]             = overlay->depth_bias;
		vertex_uniforms.params[1] = overlay->blend != AERON_SCENE_MESH_OVERLAY_BLEND_ALPHA ? 1.0f : 0.0f;
		vertex_uniforms.mesh_table_base       = overlay->mesh_table_base;
		vertex_uniforms.table_component_count = overlay->table_component_count;
		AeronSceneInternal_FogGPU(scene, &vertex_uniforms.fog);
		Aeron_BindUniformData(render_pass, AERON_SHADER_STAGE_VERTEX, 0, &vertex_uniforms,
							  sizeof vertex_uniforms);
		OverlayFragmentUniforms fragment_uniforms;
		memcpy(fragment_uniforms.uv_xform, overlay->uv_xform, sizeof fragment_uniforms.uv_xform);
		memcpy(fragment_uniforms.uv_rect, overlay->uv_rect, sizeof fragment_uniforms.uv_rect);
		memcpy(fragment_uniforms.color, overlay->color, sizeof fragment_uniforms.color);
		fragment_uniforms.layer[0] = (float)overlay->layer;
		fragment_uniforms.layer[1] = (float)overlay->max_lod;
		fragment_uniforms.layer[2] = overlay->clamp ? 1.0f : 0.0f;
		fragment_uniforms.layer[3] = 0.0f;
		if (overlay->lit) {
			OverlayLitUniforms lit_uniforms;
			memset(&lit_uniforms, 0, sizeof lit_uniforms);
			lit_uniforms.base       = fragment_uniforms;
			lit_uniforms.shading[0] = screen_shadow ? 1.0f : 0.0f;
			lit_uniforms.shading[1] = overlay->blend == AERON_SCENE_MESH_OVERLAY_BLEND_PMA ? 1.0f : 0.0f;
			Aeron_BindUniformData(render_pass, AERON_SHADER_STAGE_FRAGMENT, 3, &lit_uniforms,
								  sizeof lit_uniforms);
		} else {
			Aeron_BindUniformData(render_pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fragment_uniforms,
								  sizeof fragment_uniforms);
			lighting_bound = 0;
		}
		Aeron_BindTextureSampler(render_pass, AERON_SHADER_STAGE_FRAGMENT, 0, overlay->texture,
								 scene->pbr_sampler);
		Aeron_Draw(render_pass, overlay->vertex_count, overlay->first_vertex);
	}
}

void AeronSceneMeshOverlay_Release(AeronScene3D* scene) {
	if (!scene) {
		return;
	}
	for (int blend_mode = 0; blend_mode < 3; blend_mode++) {
		for (int cull_mode = 0; cull_mode < 3; cull_mode++) {
			if (scene->overlay_pipes[blend_mode][cull_mode]) {
				Aeron_DestroyGraphicsPipeline(scene->overlay_pipes[blend_mode][cull_mode]);
			}
			if (scene->overlay_array_pipes[blend_mode][cull_mode]) {
				Aeron_DestroyGraphicsPipeline(scene->overlay_array_pipes[blend_mode][cull_mode]);
			}
			if (scene->overlay_lit_pipes[blend_mode][cull_mode]) {
				Aeron_DestroyGraphicsPipeline(scene->overlay_lit_pipes[blend_mode][cull_mode]);
			}
			if (scene->overlay_lit_array_pipes[blend_mode][cull_mode]) {
				Aeron_DestroyGraphicsPipeline(scene->overlay_lit_array_pipes[blend_mode][cull_mode]);
			}
		}
	}
	for (int images = 0; images < AERON_SCENE_MESH_PROJECTIONS_MAX; images++) {
		for (int cull_mode = 0; cull_mode < 3; cull_mode++) {
			if (scene->overlay_projected_pipes[images][cull_mode]) {
				Aeron_DestroyGraphicsPipeline(scene->overlay_projected_pipes[images][cull_mode]);
			}
		}
		if (scene->overlay_projected_fs[images]) {
			Aeron_DestroyShader(scene->overlay_projected_fs[images]);
		}
	}
	if (scene->overlay_projected_vs) {
		Aeron_DestroyShader(scene->overlay_projected_vs);
	}
	free(scene->overlay_projections);
	if (scene->overlay_vs) {
		Aeron_DestroyShader(scene->overlay_vs);
	}
	if (scene->overlay_fs) {
		Aeron_DestroyShader(scene->overlay_fs);
	}
	if (scene->overlay_array_fs) {
		Aeron_DestroyShader(scene->overlay_array_fs);
	}
	if (scene->overlay_lit_fs) {
		Aeron_DestroyShader(scene->overlay_lit_fs);
	}
	if (scene->overlay_lit_array_fs) {
		Aeron_DestroyShader(scene->overlay_lit_array_fs);
	}
	if (scene->overlay_vb) {
		Aeron_DestroyBuffer(scene->overlay_vb);
	}
	free(scene->overlay_vertices);
}
