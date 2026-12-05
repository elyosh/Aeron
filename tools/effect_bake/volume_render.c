/*
 * Draws an explosion volume alone (volume_render.h). The settings are those a test capture uses to look at a
 * volume alone: one sample per pixel, no motion blur, the volume's march at the full resolution, its frames
 * unpacked before each picture so that the pictures don't depend on timing, and the volume lighting's
 * defaults. The pictures are the scene's colour target, before the presentation's tone mapping.
 */
#include "volume_render.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "aeron/aeron.h"
#include "aeron/render.h"
#include "aeron/scene/scene3d.h"
#include "aeron/scene/volume_effect.h"
#include "aeron/vfs.h"

static int render_error(const char* message, const char* detail) {
	fprintf(stderr, "volume-flipbook: %s%s%s\n", message, detail ? ": " : "", detail ? detail : "");
	return 0;
}

static float half_to_float(uint16_t half) {
	const uint32_t sign     = (uint32_t)(half & 0x8000u) << 16;
	uint32_t       exponent = (half >> 10) & 31u, mantissa = half & 1023u, bits;
	if (exponent == 0) {
		if (mantissa == 0) {
			bits = sign;
		} else {
			exponent = 113;
			while (!(mantissa & 1024u)) {
				mantissa <<= 1;
				--exponent;
			}
			bits = sign | (exponent << 23) | ((mantissa & 1023u) << 13);
		}
	} else {
		bits = sign | (exponent == 31 ? 0x7f800000u : (exponent + 112u) << 23) | (mantissa << 13);
	}
	float result;
	memcpy(&result, &bits, sizeof result);
	return result;
}

/* Reads the scene's colour target into `rgb`, the top row first. */
static int read_picture(AeronScene3D* scene, int pixels, uint16_t* staging, float* rgb) {
	AeronRenderTarget* target  = AeronScene_SceneRt(scene);
	AeronTexture*      texture = target ? Aeron_RenderTargetGetTexture(target) : NULL;
	const size_t       count   = (size_t)pixels * pixels;
	if (!texture || Aeron_TextureGetWidth(texture) != pixels || Aeron_TextureGetHeight(texture) != pixels ||
		Aeron_TextureGetFormat(texture) != AERON_TEXTURE_FORMAT_RGBA16_FLOAT ||
		!Aeron_ReadRenderTargetRawPixels(target, staging, count * 8, (size_t)pixels * 8))
		return render_error("a picture can't be read back", NULL);
	for (size_t i = 0; i < count; ++i)
		for (int c = 0; c < 3; ++c) {
			const float value = half_to_float(staging[i * 4 + c]);
			if (!isfinite(value))
				return render_error("a picture has a pixel that isn't a number", NULL);
			rgb[i * 3 + c] = value;
		}
	return 1;
}

/* A uniform light from all around, as the scene's diffuse environment: a white cube. */
static int make_ambient(AeronTexture** cube, AeronSampler** sampler) {
	*cube = Aeron_CreateTexture(
		&(AeronTextureDesc) { .width      = 1,
							  .height     = 1,
							  .format     = AERON_TEXTURE_FORMAT_RGBA8_UNORM,
							  .usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
							  .cube       = 1,
							  .debug_name = "volume-flipbook ambient" });
	*sampler = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
														 .mag_filter = AERON_FILTER_LINEAR,
														 .mip_filter = AERON_FILTER_NEAREST,
														 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
														 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
														 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	static const uint8_t white[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
	int                  ok       = *cube && *sampler;
	for (int face = 0; ok && face < 6; ++face)
		ok = Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture  = *cube,
																 .width    = 1,
																 .height   = 1,
																 .raw_data = white,
																 .raw_size = sizeof white,
																 .layer    = face });
	return ok ? 1 : render_error("the ambient light's cube can't be made", NULL);
}

/* Draws the volume at `time` seconds on `scene`, and reads the picture back. */
static int draw_picture(const VolumeRender* r, AeronScene3D* scene, const AeronVolumeEffectAsset* asset,
						const AeronSceneCamera* camera, const float previous_view_proj[16],
						AeronTexture* ambient, AeronSampler* ambient_sampler, double time, uint16_t* staging,
						float* rgb) {
	Aeron_PumpEvents();
	if (Aeron_QuitRequested() || Aeron_FatalErrorRequested())
		return render_error("the renderer stopped", NULL);
	AeronCommandBuffer* cmd = Aeron_AcquireCommandBuffer();
	if (!cmd || !AeronScene_Begin(scene, camera)) {
		if (cmd)
			Aeron_CancelCommandBuffer(cmd);
		return render_error("a picture can't be started", NULL);
	}
	AeronScene_SetAnimationTime(scene, time);
	const float to_sun[3]    = { (float)r->sun[0], (float)r->sun[1], (float)r->sun[2] },
				sun_color[3] = { 1, 1, 1 };
	AeronScene_SetVolumeEffectSun(scene, to_sun, sun_color);
	AeronScene_SetVolumeEffectResolution(scene, 1.0f);
	AeronVolumeEffect_SetStreaming(
		&(AeronVolumeEffectStreaming) { .synchronous = 1, .display_seconds = (float)(1.0 / r->rate) });
	const AeronSceneVolumeEffectLighting lighting = {
		.fitted_illuminance = 1, .point_lights = 1, .ambient = 1, .shadowed_lights = 4, .weak_light = 0.01f
	};
	AeronScene_SetVolumeEffectLighting(scene, &lighting);
	if (ambient)
		AeronScene_SetPbrEnvironment(
			scene, &(AeronScenePbrEnvironment) { .diffuse          = ambient,
												 .sampler          = ambient_sampler,
												 .diffuse_strength = (float)r->ambient,
												 .world_to_local   = { 1, 0, 0, 0, 1, 0, 0, 0, 1 } });
	/* the volume plays from its start at the pack's rate */
	const int                  frames        = AeronVolumeEffect_FrameCount(asset);
	const float                frame_seconds = AeronVolumeEffect_FrameSeconds(asset);
	AeronSceneVolumeEffectDesc volume        = {
		.asset = asset,
		.time  = fmodf((float)(time / (frame_seconds > 0.0f ? frame_seconds : 1.0f / 24.0f)), (float)frames),
		.position       = { 0, 0, (float)r->distance },
		.rotation       = { 1, 0, 0, 0 },
		.scale          = 1,
		.smoke_lighting = 1,
		.id             = 1,
	};
	AeronScene_AddVolumeEffect(scene, &volume);
	AeronScene_SetPost(scene, &(AeronScenePostDesc) { .mb_camera_blur = 1 });
	AeronScene_SetMotionContext(scene, previous_view_proj, NULL, 1);
	AeronScene_SetBackfaceFill(scene, 1);
	if (!AeronScene_Render(scene, cmd)) {
		Aeron_CancelCommandBuffer(cmd);
		return render_error("a picture can't be drawn", NULL);
	}
	if (!Aeron_SubmitCommandBuffer(cmd))
		return render_error("a picture can't be drawn", NULL);
	return read_picture(scene, r->pixels, staging, rgb);
}

int volume_render(const VolumeRender* r, float** black, float** white) {
	const AeronConfig startup = { .org_name          = "Aeron",
								  .app_name          = "EffectBake",
								  .window_title      = "effect_bake volume-flipbook",
								  .window_width      = 800,
								  .window_height     = 450,
								  .window_hidden     = 1,
								  .logical_width     = r->pixels,
								  .logical_height    = r->pixels,
								  .shader_path       = EFFECT_BAKE_SHADER_DIR,
								  .presentation_mode = AERON_PRESENTATION_ASPECT_FIT };
	/* no Dock icon or focus change on macOS */
	SDL_SetHint(SDL_HINT_MAC_BACKGROUND_APP, "1");
	if (!Aeron_Init(&startup))
		return render_error("the renderer can't start", SDL_GetError());
	const AeronScene3DDesc  desc            = { .rt_width             = r->pixels,
												.rt_height            = r->pixels,
												.color_format         = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
												.with_normal_rt       = 1,
												.sample_count         = AERON_SAMPLE_COUNT_1,
												.view_space_to_meters = 1 };
	AeronScene3D*           over[2]         = { AeronScene_Create(&desc), AeronScene_Create(&desc) };
	AeronVolumeEffectAsset* asset           = NULL;
	AeronTexture*           ambient         = NULL;
	AeronSampler*           ambient_sampler = NULL;
	uint16_t*               staging         = malloc((size_t)r->pixels * r->pixels * 8);
	int                     ok              = over[0] && over[1] && staging;
	if (ok) {
		AeronVfs* vfs = AeronVfs_Create(&(AeronVfsConfig) {
			.asset_root = r->folder, .resource_root = r->folder, .user_root = ".", .temp_root = "." });
		char      yaml[300], volume[300];
		snprintf(yaml, sizeof yaml, "%s.yaml", r->name);
		snprintf(volume, sizeof volume, "%s.volume", r->name);
		asset = vfs ? AeronVolumeEffect_Load(vfs, AERON_VFS_ROOT_ASSET, yaml, volume) : NULL;
		AeronVfs_Destroy(vfs);
		ok = asset ? 1 : render_error("the volume can't be loaded", r->name);
	}
	if (ok && r->ambient > 0)
		ok = make_ambient(&ambient, &ambient_sampler);
	const double     rad    = 3.14159265358979323846 / 180;
	AeronSceneCamera camera = { .ori        = { 1, 0, 0, 0 },
								.v_half_rad = (float)(r->fov_degrees * 0.5 * rad),
								.near_z     = 0.1f,
								.viewport   = { 0, 0, r->pixels, r->pixels } };
	camera.h_half_rad       = camera.v_half_rad;
	float view_proj[16];
	AeronScene_ComputeViewProj(&camera, view_proj);
	for (int b = 0; ok && b < 2; ++b) {
		const float clear[4] = { (float)b, (float)b, (float)b, 1 };
		AeronScene_SetClearColor(over[b], clear);
	}
	for (int i = 0; ok && i < r->frames; ++i) {
		const double time = i / r->rate;
		black[i]          = malloc(sizeof(float) * 3 * (size_t)r->pixels * r->pixels);
		white[i]          = malloc(sizeof(float) * 3 * (size_t)r->pixels * r->pixels);
		ok = black[i] && white[i] &&
			 draw_picture(r, over[0], asset, &camera, view_proj, ambient, ambient_sampler, time, staging,
						  black[i]) &&
			 draw_picture(r, over[1], asset, &camera, view_proj, ambient, ambient_sampler, time, staging,
						  white[i]);
	}
	free(staging);
	AeronVolumeEffect_Release(asset);
	if (ambient)
		Aeron_DestroyTexture(ambient);
	if (ambient_sampler)
		Aeron_DestroySampler(ambient_sampler);
	AeronScene_Destroy(over[0]);
	AeronScene_Destroy(over[1]);
	Aeron_Shutdown();
	return ok;
}
