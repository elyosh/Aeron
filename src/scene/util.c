/*
 * Small shared helpers for the aeron_scene translation units.
 */

#include "internal.h"

#include "aeron/aeron.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

AeronShader* AeronSceneInternal_CompileShader(const char* name, AeronShaderStage stage, uint32_t samplers,
											  uint32_t ubs, uint32_t sbs) {
	return AeronSceneInternal_CompileFogShader(name, stage, samplers, ubs, sbs, 0);
}

AeronShader* AeronSceneInternal_CompileFogShader(const char* name, AeronShaderStage stage, uint32_t samplers,
												 uint32_t ubs, uint32_t sbs, int storage_textures) {
	AeronShader* sh = Aeron_CreateShader(&(AeronShaderDesc) {
		.name = name,
		.stage = stage,
		.sampler_count = samplers,
		.uniform_buffer_count = ubs,
		.storage_buffer_count = sbs,
		.storage_texture_count = storage_textures > 0 ? (uint32_t)storage_textures : 0u });
	if (!sh) {
		Aeron_LogError("aeron.scene", "shader load failed: %s", name);
	}
	return sh;
}

AeronRenderTarget* AeronSceneInternal_CreateColorRt(AeronTextureFormat fmt, int w, int h,
													const char* debug_name) {
	return Aeron_CreateRenderTarget(
		&(AeronRenderTargetDesc) { .width = w, .height = h, .format = fmt, .debug_name = debug_name });
}

AeronBlendStateDesc AeronSceneInternal_BlendOpaque(void) {
	AeronBlendStateDesc b = { 0 };
	b.color_write_mask_enable = 1;
	b.color_write_mask = 0xF;
	return b;
}

void AeronSceneInternal_QuatToMat3(const float q[4], float m[9]) {
	const float w = q[0], x = q[1], y = q[2], z = q[3];
	const float xx = x * x, yy = y * y, zz = z * z;
	const float xy = x * y, xz = x * z, yz = y * z;
	const float wx = w * x, wy = w * y, wz = w * z;
	m[0] = 1.0f - 2.0f * (yy + zz);
	m[1] = 2.0f * (xy - wz);
	m[2] = 2.0f * (xz + wy);
	m[3] = 2.0f * (xy + wz);
	m[4] = 1.0f - 2.0f * (xx + zz);
	m[5] = 2.0f * (yz - wx);
	m[6] = 2.0f * (xz - wy);
	m[7] = 2.0f * (yz + wx);
	m[8] = 1.0f - 2.0f * (xx + yy);
}

/* The placeholder textures that every scene shares. They are created on
 * first use and destroyed when the render backend shuts down. */
static AeronTexture* s_whiteTexture;
static AeronTexture* s_whiteArrayTexture;
static AeronTexture* s_whiteCubeTexture;
static AeronTexture* s_brdfLutTexture;
static AeronTexture* s_zeroTexture;

static void AeronSceneInternal_ReleaseSharedTextures(void) {
	Aeron_DestroyTexture(s_whiteTexture);
	Aeron_DestroyTexture(s_whiteArrayTexture);
	Aeron_DestroyTexture(s_whiteCubeTexture);
	Aeron_DestroyTexture(s_brdfLutTexture);
	Aeron_DestroyTexture(s_zeroTexture);
	s_zeroTexture = NULL;
	s_whiteTexture = NULL;
	s_whiteArrayTexture = NULL;
	s_whiteCubeTexture = NULL;
	s_brdfLutTexture = NULL;
}

/* Process-shared 1x1 white texture (AO placeholder etc.). */
AeronTexture* AeronSceneInternal_WhiteTexture(void) {
	if (s_whiteTexture) {
		return s_whiteTexture;
	}
	Aeron_AddRenderShutdownHook(AeronSceneInternal_ReleaseSharedTextures);
	s_whiteTexture = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width = 1,
		.height = 1,
		.format = AERON_TEXTURE_FORMAT_RGBA8_UNORM,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.debug_name = "scene.white_1x1",
	});
	if (!s_whiteTexture) {
		Aeron_RequestFatalRendererError("shared scene texture creation");
		return NULL;
	}
	static const uint8_t white[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
	if (!Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = s_whiteTexture,
															 .width = 1,
															 .height = 1,
															 .raw_data = white,
															 .raw_size = sizeof white })) {
		Aeron_DestroyTexture(s_whiteTexture);
		s_whiteTexture = NULL;
		Aeron_RequestFatalRendererError("shared scene texture upload");
	}
	return s_whiteTexture;
}

AeronTexture* AeronSceneInternal_ZeroTexture(void) {
	if (s_zeroTexture) {
		return s_zeroTexture;
	}
	Aeron_AddRenderShutdownHook(AeronSceneInternal_ReleaseSharedTextures);
	s_zeroTexture = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width = 1,
		.height = 1,
		.format = AERON_TEXTURE_FORMAT_RGBA8_UNORM,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.debug_name = "scene.zero_1x1",
	});
	if (!s_zeroTexture) {
		Aeron_RequestFatalRendererError("shared scene texture creation");
		return NULL;
	}
	static const uint8_t zero[4] = { 0 };
	if (!Aeron_UploadTextureData(&(AeronTextureUploadDesc) {
			.texture = s_zeroTexture, .width = 1, .height = 1, .raw_data = zero, .raw_size = sizeof zero })) {
		Aeron_DestroyTexture(s_zeroTexture);
		s_zeroTexture = NULL;
		Aeron_RequestFatalRendererError("shared scene texture upload");
	}
	return s_zeroTexture;
}

/* Process-shared 1-layer array placeholder for the model atlas slots, which
 * the shaders declare as Texture2DArray: binding a 2D texture there is
 * undefined on Vulkan and Metal. */
AeronTexture* AeronSceneInternal_WhiteArrayTexture(void) {
	if (s_whiteArrayTexture) {
		return s_whiteArrayTexture;
	}
	Aeron_AddRenderShutdownHook(AeronSceneInternal_ReleaseSharedTextures);
	s_whiteArrayTexture = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width = 1,
		.height = 1,
		.format = AERON_TEXTURE_FORMAT_RGBA8_UNORM,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.layer_count = 1,
		.debug_name = "scene.white_array_1x1",
	});
	if (!s_whiteArrayTexture) {
		Aeron_RequestFatalRendererError("shared scene texture creation");
		return NULL;
	}
	static const uint8_t white[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
	if (!Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = s_whiteArrayTexture,
															 .width = 1,
															 .height = 1,
															 .raw_data = white,
															 .raw_size = sizeof white })) {
		Aeron_DestroyTexture(s_whiteArrayTexture);
		s_whiteArrayTexture = NULL;
		Aeron_RequestFatalRendererError("shared scene texture upload");
	}
	return s_whiteArrayTexture;
}

/* Process-shared cube placeholder for optional PBR environment bindings. */
AeronTexture* AeronSceneInternal_WhiteCubeTexture(void) {
	if (s_whiteCubeTexture) {
		return s_whiteCubeTexture;
	}
	Aeron_AddRenderShutdownHook(AeronSceneInternal_ReleaseSharedTextures);
	s_whiteCubeTexture = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width = 1,
		.height = 1,
		.format = AERON_TEXTURE_FORMAT_RGBA8_UNORM,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.cube = 1,
		.debug_name = "scene.white_cube_1x1",
	});
	if (!s_whiteCubeTexture) {
		Aeron_RequestFatalRendererError("shared scene cube texture creation");
		return NULL;
	}
	static const uint8_t white[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
	for (int face = 0; face < 6; face++) {
		if (!Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = s_whiteCubeTexture,
																 .width = 1,
																 .height = 1,
																 .raw_data = white,
																 .raw_size = sizeof white,
																 .layer = face })) {
			Aeron_DestroyTexture(s_whiteCubeTexture);
			s_whiteCubeTexture = NULL;
			Aeron_RequestFatalRendererError("shared scene cube texture upload");
			break;
		}
	}
	return s_whiteCubeTexture;
}

/* ---- split-sum BRDF table ---------------------------------------------- */

/* Generated by tools/brdf_lut_gen; regenerate it after changing the table. */
#include "brdf_lut.inc"

/* The table is a read-only storage texture, which the shader reads with Load
 * and no filter (brdf_table in scene_pbr_mesh_impl.hlsli). That leaves its
 * sampler slot free. Each texel is one R32_UINT holding the two halves
 * A (low 16 bits) and B (high 16 bits). That format is supported
 * everywhere, and at 4 bytes a texel the shader runs faster than with
 * RGBA16F (docs/static_lightmap_mips_plan.md, section 3.4). */
AeronTexture* AeronSceneInternal_BrdfLutTexture(void) {
	if (s_brdfLutTexture) {
		return s_brdfLutTexture;
	}
	Aeron_AddRenderShutdownHook(AeronSceneInternal_ReleaseSharedTextures);
	const AeronTextureDesc desc = {
		.width = AERON_BRDF_LUT_SIZE,
		.height = AERON_BRDF_LUT_SIZE,
		.format = AERON_TEXTURE_FORMAT_R32_UINT,
		.usage = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.debug_name = "scene.brdf_lut",
	};
	if (!Aeron_TextureDescSupported(&desc)) {
		Aeron_RequestFatalRendererError("BRDF table format");
		return NULL;
	}
	enum { TEXELS = AERON_BRDF_LUT_SIZE * AERON_BRDF_LUT_SIZE };
	uint16_t* texels = calloc((size_t)TEXELS * 2u, sizeof *texels);
	if (!texels) {
		Aeron_RequestFatalRendererError("BRDF table memory");
		return NULL;
	}
	for (size_t k = 0; k < TEXELS; ++k) {
		texels[2 * k + 0] = aeron_brdf_lut[2 * k + 0];
		texels[2 * k + 1] = aeron_brdf_lut[2 * k + 1];
	}
	s_brdfLutTexture = Aeron_CreateTexture(&desc);
	if (!s_brdfLutTexture) {
		free(texels);
		Aeron_RequestFatalRendererError("BRDF table creation");
		return NULL;
	}
	if (!Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = s_brdfLutTexture,
															 .width = AERON_BRDF_LUT_SIZE,
															 .height = AERON_BRDF_LUT_SIZE,
															 .raw_data = texels,
															 .raw_size = (uint32_t)(TEXELS * 2u * sizeof *texels) })) {
		Aeron_DestroyTexture(s_brdfLutTexture);
		s_brdfLutTexture = NULL;
		Aeron_RequestFatalRendererError("BRDF table upload");
	}
	free(texels);
	return s_brdfLutTexture;
}

static const float instance_box_identity_row[3][4] = {
	{ 1.0f, 0.0f, 0.0f, 0.0f },
	{ 0.0f, 1.0f, 0.0f, 0.0f },
	{ 0.0f, 0.0f, 1.0f, 0.0f },
};

/* model = transform * row. */
static void instance_box_model(const float* transform, const float row[3][4], float model[3][4]) {
	for (int r = 0; r < 3; r++) {
		for (int c = 0; c < 4; c++) {
			float value = c == 3 ? transform[r * 4 + 3] : 0.0f;
			for (int k = 0; k < 3; k++) {
				value += transform[r * 4 + k] * row[k][c];
			}
			model[r][c] = value;
		}
	}
}

/* |axis . model column k|: how far one unit along the component's local
 * axis k reaches along each axis. */
static void instance_box_reach(const float model[3][4], const float* const axes[3], float reach[3][3]) {
	for (int axis = 0; axis < 3; axis++) {
		const float* a = axes[axis];
		for (int k = 0; k < 3; k++) {
			reach[axis][k] = fabsf(a[0] * model[0][k] + a[1] * model[1][k] + a[2] * model[2][k]);
		}
	}
}

int AeronSceneInternal_InstanceBox(const AeronSceneMeshInstance* instance, const float x_axis[3],
								   const float y_axis[3], const float z_axis[3], AeronSceneInstanceBox* out) {
	const AeronSceneMesh* mesh = instance ? instance->mesh : NULL;
	if (!mesh || !out) {
		return 0;
	}
	const AeronSceneMeshTable* table = instance->mesh_table;
	const uint32_t table_components =
		table && table->component_count && table->component_count < AERON_MAX_MESH_COMPONENTS
			? table->component_count
			: AERON_MAX_MESH_COMPONENTS;
	const float* const axes[3] = { x_axis, y_axis, z_axis };
	float lo[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
	float hi[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
	/* Most components have no row of their own (no table) or an identity
	 * row: they share one model matrix, computed once. */
	float shared_model[3][4];
	float shared_reach[3][3];
	instance_box_model(instance->transform, instance_box_identity_row, shared_model);
	instance_box_reach(shared_model, axes, shared_reach);
	for (uint32_t component = 0; component < mesh->row_count; component++) {
		const uint32_t row = component < table_components ? component : table_components - 1u;
		if (table && table->visibility_packed[row >> 2][row & 3] < 0.5f) {
			continue;
		}
		const float (*model)[4] = shared_model;
		const float (*reach)[3] = shared_reach;
		float own_model[3][4];
		float own_reach[3][3];
		if (table &&
			memcmp(table->rows[row], instance_box_identity_row, sizeof instance_box_identity_row) != 0) {
			instance_box_model(instance->transform, (const float (*)[4])table->rows[row], own_model);
			instance_box_reach(own_model, axes, own_reach);
			model = own_model;
			reach = own_reach;
		}
		const float* local_center = mesh->component_bound_center[component];
		const float* local_half = mesh->component_bound_half[component];
		float world_center[3];
		for (int r = 0; r < 3; r++) {
			world_center[r] = model[r][0] * local_center[0] + model[r][1] * local_center[1] +
							  model[r][2] * local_center[2] + model[r][3];
		}
		for (int axis = 0; axis < 3; axis++) {
			const float* a = axes[axis];
			const float center = world_center[0] * a[0] + world_center[1] * a[1] + world_center[2] * a[2];
			float half = 0.0f;
			for (int k = 0; k < 3; k++) {
				half += reach[axis][k] * local_half[k];
			}
			lo[axis] = fminf(lo[axis], center - half);
			hi[axis] = fmaxf(hi[axis], center + half);
		}
	}
	if (!(lo[0] <= hi[0] && lo[1] <= hi[1] && lo[2] <= hi[2])) {
		return 0;
	}
	float radius_sq = 0.0f;
	for (int axis = 0; axis < 3; axis++) {
		out->half[axis] = 0.5f * (hi[axis] - lo[axis]);
		radius_sq += out->half[axis] * out->half[axis];
	}
	for (int r = 0; r < 3; r++) {
		out->center[r] = 0.0f;
		for (int axis = 0; axis < 3; axis++) {
			out->center[r] += axes[axis][r] * 0.5f * (lo[axis] + hi[axis]);
		}
	}
	out->radius = sqrtf(radius_sq);
	return isfinite(out->radius) && isfinite(out->center[0]) && isfinite(out->center[1]) &&
		   isfinite(out->center[2]);
}

int AeronSceneInternal_Mat4Invert(float out[16], const float m[16]) {
	float inv[16];
	inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] +
			 m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
	inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] -
			 m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
	inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] +
			 m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
	inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] -
			  m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
	inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] -
			 m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
	inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] +
			 m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
	inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] -
			 m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
	inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] +
			  m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
	inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] +
			 m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
	inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] -
			 m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
	inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] +
			  m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
	inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] -
			  m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
	inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] -
			 m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
	inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] +
			 m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
	inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] -
			  m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
	inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] +
			  m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
	const float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
	if (det == 0.0f || !isfinite(det)) {
		return 0;
	}
	for (int k = 0; k < 16; ++k) {
		out[k] = inv[k] / det;
	}
	return 1;
}
