#include "gpu_debug.h"
#include "internal.h"

#include <limits.h>
#include <stdarg.h>
#include <string.h>

#if defined(AERON_HAS_VULKAN_FP16_DEVICE_OPTIONS)
#include <vulkan/vulkan.h>
#endif

typedef struct AeronShaderFormatInfo {
	SDL_GPUShaderFormat format;
	const char*         extension;
	const char*         name;
	const char*         entrypoint;
} AeronShaderFormatInfo;

static const AeronShaderFormatInfo g_shaderFormats[] = {
#if defined(AERON_SHADER_FORMAT_MSL)
	{ SDL_GPU_SHADERFORMAT_MSL, "msl", "MSL", "main0" },
#endif
#if defined(AERON_SHADER_FORMAT_SPIRV)
	{ SDL_GPU_SHADERFORMAT_SPIRV, "spv", "SPIR-V", "main" },
#endif
#if defined(AERON_SHADER_FORMAT_DXIL)
	{ SDL_GPU_SHADERFORMAT_DXIL, "dxil", "DXIL", "main" },
#endif
};

static void Aeron_SetRenderError(const char* fmt, ...) {
	va_list args;

	va_start(args, fmt);
	SDL_vsnprintf(g_aeron.render_error, sizeof(g_aeron.render_error), fmt, args);
	va_end(args);
	Aeron_LogError("aeron", "%s", g_aeron.render_error);
}

const char* Aeron_RenderLastError(void) {
	return g_aeron.render_error[0] ? g_aeron.render_error : "No renderer diagnostic was recorded.";
}

void Aeron_RequestFatalRendererError(const char* operation) {
	char message[1024];

	SDL_snprintf(message, sizeof(message),
				 "An unexpected rendering error occurred during %s.\n\n"
				 "GPU backend: %s\n"
				 "Error: %s\n\n"
				 "The application cannot continue safely.",
				 operation && operation[0] ? operation : "GPU work", Aeron_RenderDriverName(),
				 Aeron_RenderLastError());
	Aeron_RequestFatalError("Renderer Error", message);
}

static void Aeron_RecordUniformPush(uint32_t size) {
	g_aeron.render_data_stats.total_uniform_bytes += size;
	if (size > g_aeron.render_data_stats.max_uniform_bytes) {
		g_aeron.render_data_stats.max_uniform_bytes = size;
	}
}

static void Aeron_RecordStorageUpload(const AeronBuffer* buffer, uint32_t size) {
	if (buffer && (buffer->usage & AERON_BUFFER_USAGE_STORAGE) != 0) {
		g_aeron.render_data_stats.storage_upload_bytes += size;
	}
}

static SDL_GPUShaderFormat Aeron_CompiledShaderFormats(void) {
	SDL_GPUShaderFormat formats = 0;

#if defined(AERON_SHADER_FORMAT_MSL)
	formats |= SDL_GPU_SHADERFORMAT_MSL;
#endif
#if defined(AERON_SHADER_FORMAT_SPIRV)
	formats |= SDL_GPU_SHADERFORMAT_SPIRV;
#endif
#if defined(AERON_SHADER_FORMAT_DXIL)
	formats |= SDL_GPU_SHADERFORMAT_DXIL;
#endif
	return formats;
}

static int Aeron_BuildShaderPath(char* dst, size_t dst_size, const char* shader_name, const char* extension) {
	int length;

	if (!dst || !dst_size || !shader_name || !extension) {
		return 0;
	}

	length = SDL_snprintf(dst, dst_size, "%s/%s.%s", g_aeron.shader_root, shader_name, extension);
	return length >= 0 && (size_t)length < dst_size;
}

/* Resolves a shader artifact against the configured application shader root.
 * Returns the loaded bytes (SDL_free) or NULL. */
static Uint8* Aeron_LoadShaderFile(const char* shader_name, const char* extension, size_t* out_size,
								   char* path_out, size_t path_out_size) {
	if (!Aeron_BuildShaderPath(path_out, path_out_size, shader_name, extension)) {
		SDL_SetError("shader path is too long");
		return NULL;
	}
	return (Uint8*)SDL_LoadFile(path_out, out_size);
}

static void Aeron_ReleaseXrComposite(void);

static const AeronShaderFormatInfo* Aeron_SelectShaderFormat(void) {
	SDL_GPUShaderFormat supported_formats;
	size_t              i;

	supported_formats = SDL_GetGPUShaderFormats(g_aeron.gpu_device);
	for (i = 0; i < sizeof(g_shaderFormats) / sizeof(g_shaderFormats[0]); i++) {
		if ((supported_formats & g_shaderFormats[i].format) != 0) {
			return &g_shaderFormats[i];
		}
	}

	return NULL;
}

static SDL_GPUShader* Aeron_LoadShader(const char* shader_name, SDL_GPUShaderStage stage,
									   const AeronShaderFormatInfo* format_info, uint32_t num_samplers,
									   uint32_t num_uniform_buffers, uint32_t num_storage_buffers,
									   uint32_t num_storage_textures) {
	char                    path[AERON_MAX_PATH];
	size_t                  code_size;
	Uint8*                  code;
	SDL_GPUShaderCreateInfo create_info;
	SDL_GPUShader*          shader;

	if (!format_info) {
		return NULL;
	}

	code = Aeron_LoadShaderFile(shader_name, format_info->extension, &code_size, path, sizeof(path));
	if (!code) {
		Aeron_SetRenderError("Failed to load %s shader '%s': %s", format_info->name, path, SDL_GetError());
		return NULL;
	}

	SDL_zero(create_info);
	create_info.code_size           = code_size;
	create_info.code                = code;
	create_info.entrypoint          = format_info->entrypoint;
	create_info.format              = format_info->format;
	create_info.stage               = stage;
	create_info.num_samplers         = num_samplers;
	create_info.num_uniform_buffers  = num_uniform_buffers;
	create_info.num_storage_buffers  = num_storage_buffers;
	create_info.num_storage_textures = num_storage_textures;

	shader = SDL_CreateGPUShader(g_aeron.gpu_device, &create_info);
	if (!shader) {
		Aeron_SetRenderError("SDL_CreateGPUShader failed for '%s': %s", path, SDL_GetError());
	}

	SDL_free(code);
	return shader;
}

static int Aeron_LoadBuiltinShaders(void) {
	const AeronShaderFormatInfo* format_info;

	format_info = Aeron_SelectShaderFormat();
	if (!format_info) {
		Aeron_LogError("aeron", "GPU backend does not support Aeron compiled shader formats");
		return 0;
	}

	Aeron_LogInfo("aeron", "Loading %s shaders for SDL GPU driver '%s'", format_info->name,
				  SDL_GetGPUDeviceDriver(g_aeron.gpu_device));

	g_aeron.fullscreen_vertex_shader =
		Aeron_LoadShader("fullscreen.vert", SDL_GPU_SHADERSTAGE_VERTEX, format_info, 0, 0, 0, 0);
	g_aeron.fullscreen_fragment_shader =
		Aeron_LoadShader("fullscreen.frag", SDL_GPU_SHADERSTAGE_FRAGMENT, format_info, 1, 1, 0, 0);

	return g_aeron.fullscreen_vertex_shader && g_aeron.fullscreen_fragment_shader;
}

/* The fence of one submitted command buffer, shared by its readbacks and
 * latency pacing. */
struct AeronSharedFence {
	SDL_GPUFence* fence;
	uint32_t      refs;
};

static AeronTextureFormat Aeron_FromSdlTextureFormat(SDL_GPUTextureFormat format);
static void               Aeron_ReleaseUploadChunkPool(void);
static AeronSharedFence*  Aeron_ShareFence(SDL_GPUFence* fence);
static void               Aeron_ReleaseSharedFence(AeronSharedFence* fence);
static void               Aeron_NoteXrSubmitFence(AeronSharedFence* fence);
static void               Aeron_ReleaseXrFrameFences(void);
static void               Aeron_ReleaseRetiredFences(int wait);
static void               Aeron_TrackLiveTexture(AeronTexture* texture, const char* debug_name);
static void               Aeron_UntrackLiveTexture(AeronTexture* texture);
static int Aeron_SubmitSdlCommandBuffer(AeronCommandBuffer* command_buffer, int ok, SDL_GPUFence** fence);

/* Applies the best available swapchain composition for the requested output
 * mode: HDR extended-linear when hdr is nonzero (no silent SDR fallback — the
 * caller keeps its previous mode on failure), otherwise SDR-linear with a
 * plain-SDR fallback. */
static int Aeron_ConfigureSwapchain(int hdr) {
	SDL_GPUSwapchainComposition composition;

	if (hdr) {
		composition = SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR;
		if (!SDL_WindowSupportsGPUSwapchainComposition(g_aeron.gpu_device, g_aeron.window, composition)) {
			Aeron_SetRenderError("HDR extended-linear swapchain composition is unavailable");
			return 0;
		}
		SDL_ClearError();
		if (!SDL_SetGPUSwapchainParameters(g_aeron.gpu_device, g_aeron.window, composition,
										   g_aeron.present_mode)) {
			const char* error = SDL_GetError();
			Aeron_SetRenderError("SDL_SetGPUSwapchainParameters failed for HDR output: %s",
								 error && error[0] ? error : "<no SDL error provided>");
			return 0;
		}
	} else {
		composition = SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
		if (SDL_WindowSupportsGPUSwapchainComposition(g_aeron.gpu_device, g_aeron.window,
													  SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR)) {
			composition = SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR;
		}

		if (!SDL_SetGPUSwapchainParameters(g_aeron.gpu_device, g_aeron.window, composition,
										   g_aeron.present_mode)) {
			if (composition == SDL_GPU_SWAPCHAINCOMPOSITION_SDR ||
				!SDL_SetGPUSwapchainParameters(g_aeron.gpu_device, g_aeron.window,
											   SDL_GPU_SWAPCHAINCOMPOSITION_SDR, g_aeron.present_mode)) {
				const char* error = SDL_GetError();
				Aeron_SetRenderError("SDL_SetGPUSwapchainParameters failed for SDR output: %s",
									 error && error[0] ? error : "<no SDL error provided>");
				return 0;
			}
			composition = SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
		}
	}

	g_aeron.swapchain_composition = composition;
	g_aeron.swapchain_format      = SDL_GetGPUSwapchainTextureFormat(g_aeron.gpu_device, g_aeron.window);
	if (g_aeron.swapchain_format == SDL_GPU_TEXTUREFORMAT_INVALID) {
		Aeron_SetRenderError("SDL returned an invalid swapchain texture format");
		return 0;
	}
	g_aeron.hdr_output_enabled = hdr;
	/* The debug overlay's ImGui pipeline is keyed on the swapchain
	 * format; rebuild it on composition flips (no-op before its init). */
	Aeron_DebugUiOnSwapchainFormatChanged(g_aeron.swapchain_format);
	Aeron_ResetPacing();
	return 1;
}

void Aeron_OnXrSessionRunningChanged(int running) {
	SDL_GPUPresentMode mode = SDL_GPU_PRESENTMODE_VSYNC;

	/* The frame fences are only used while a session runs. */
	Aeron_ReleaseXrFrameFences();
	if (!g_aeron.gpu_device || !g_aeron.window) {
		return;
	}
	/* While the session runs, the headset paces the frames, and a present
	 * that waits for the window's display would hold them back. */
	if (running) {
		if (SDL_WindowSupportsGPUPresentMode(g_aeron.gpu_device, g_aeron.window,
											 SDL_GPU_PRESENTMODE_IMMEDIATE)) {
			mode = SDL_GPU_PRESENTMODE_IMMEDIATE;
		} else if (SDL_WindowSupportsGPUPresentMode(g_aeron.gpu_device, g_aeron.window,
													SDL_GPU_PRESENTMODE_MAILBOX)) {
			mode = SDL_GPU_PRESENTMODE_MAILBOX;
		}
	}
	/* The keyboard and the mouse still go to the window, which the user
	 * can't see with the headset on. */
	if (running) {
		Aeron_RaiseWindow();
	}
	g_aeron.window_draw_disabled = running && mode == SDL_GPU_PRESENTMODE_VSYNC;
	g_aeron.xr_window_next_us    = 0;
	if (g_aeron.window_draw_disabled) {
		Aeron_LogWarn("aeron.xr", "the window can only present with vsync, so it is not drawn in VR");
	}
	if (mode != g_aeron.present_mode) {
		const SDL_GPUPresentMode previous = g_aeron.present_mode;
		g_aeron.present_mode              = mode;
		if (!Aeron_ConfigureSwapchain(g_aeron.hdr_output_enabled)) {
			g_aeron.present_mode         = previous;
			g_aeron.window_draw_disabled = running;
			Aeron_LogWarn("aeron.xr", "could not change the window's present mode: %s",
						  Aeron_RenderLastError());
		} else {
			Aeron_LogInfo("aeron.xr", "the window presents %s",
						  mode == SDL_GPU_PRESENTMODE_VSYNC       ? "with vsync"
						  : mode == SDL_GPU_PRESENTMODE_IMMEDIATE ? "without waiting (immediate)"
																  : "without waiting (mailbox)");
		}
	}
	Aeron_ResetPacing();
}

int Aeron_OutputSupportsHdr(void) {
	if (!g_aeron.gpu_device || !g_aeron.window) {
		Aeron_SetRenderError("Cannot reconfigure output without a GPU device and window");
		return 0;
	}

	return SDL_WindowSupportsGPUSwapchainComposition(g_aeron.gpu_device, g_aeron.window,
													 SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR)
			   ? 1
			   : 0;
}

/* Caches the window's HDR display properties. SDL keeps them current and
 * signals SDL_EVENT_WINDOW_HDR_STATE_CHANGED, so the render path reads the
 * cache instead of doing a property lookup per draw. */
static void Aeron_RefreshOutputHdrProperties(void) {
	SDL_PropertiesID props;

	g_aeron.hdr_headroom        = 1.0f;
	g_aeron.hdr_sdr_white_level = 1.0f;
	if (!g_aeron.window) {
		return;
	}

	props = SDL_GetWindowProperties(g_aeron.window);
	if (!props) {
		return;
	}

	/* Both properties are SDR-relative, so 1.0 is the neutral value a display
	 * without HDR reports and the floor for a nonsensical driver value. */
	g_aeron.hdr_headroom = SDL_GetFloatProperty(props, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 1.0f);
	if (g_aeron.hdr_headroom < 1.0f) {
		g_aeron.hdr_headroom = 1.0f;
	}
	g_aeron.hdr_sdr_white_level = SDL_GetFloatProperty(props, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1.0f);
	if (g_aeron.hdr_sdr_white_level <= 0.0f) {
		g_aeron.hdr_sdr_white_level = 1.0f;
	}
}

/* Applies the desired mode, downgrading to SDR when HDR is unavailable. Logs
 * every effective transition with the reason so an unavailable HDR display or
 * a backend that refuses the composition is visible in the log. */
static int Aeron_ApplyOutputHdr(void) {
	const int previous = g_aeron.hdr_output_enabled;
	/* With VR, the layers go to the headset's virtual screen, which is SDR. */
	const int wanted = g_aeron.hdr_output_desired && !Aeron_XrEnabled() && Aeron_OutputSupportsHdr();

	if (wanted != previous) {
		/* Layer-composition pipelines are keyed on target format; the new
		 * format's pipelines are created lazily on the next present. */
		if (!Aeron_ConfigureSwapchain(wanted)) {
			return 0;
		}
		Aeron_LogInfo("aeron", "HDR output %s (%s, headroom %.2f)", wanted ? "enabled" : "disabled",
					  Aeron_OutputHdrStatusName(Aeron_OutputHdrStatus()), (double)g_aeron.hdr_headroom);
	}
	return 1;
}

int Aeron_SetOutputHdr(int enabled) {
	if (!g_aeron.gpu_device || !g_aeron.window) {
		return 0;
	}
	g_aeron.hdr_output_desired  = enabled != 0;
	g_aeron.hdr_reapply_pending = 0;
	return Aeron_ApplyOutputHdr();
}

void Aeron_OnOutputHdrStateChanged(void) {
	Aeron_RefreshOutputHdrProperties();
	g_aeron.hdr_reapply_pending = 1;
}

void Aeron_ApplyPendingOutputHdr(void) {
	if (!g_aeron.hdr_reapply_pending) {
		return;
	}
	g_aeron.hdr_reapply_pending = 0;
	if (!g_aeron.gpu_device || !g_aeron.window) {
		return;
	}
	/* A failed re-evaluation keeps the previous composition, which stays
	 * presentable; the display simply does not follow its new HDR state.
	 * Aeron_SetRenderError already logged the cause. */
	(void)Aeron_ApplyOutputHdr();
}

int Aeron_OutputHdrEnabled(void) { return g_aeron.hdr_output_enabled; }

AeronHdrOutputStatus Aeron_OutputHdrStatus(void) {
	if (g_aeron.hdr_output_enabled) {
		return AERON_HDR_OUTPUT_ACTIVE;
	}
	if (!g_aeron.hdr_output_desired) {
		return AERON_HDR_OUTPUT_DISABLED;
	}
	/* Headroom above SDR white means the display is in HDR mode, so a refusal
	 * at this point comes from the GPU backend rather than the display. */
	return g_aeron.hdr_headroom > 1.0f ? AERON_HDR_OUTPUT_UNSUPPORTED : AERON_HDR_OUTPUT_DISPLAY_SDR;
}

const char* Aeron_OutputHdrStatusName(AeronHdrOutputStatus status) {
	switch (status) {
		case AERON_HDR_OUTPUT_ACTIVE:
			return "active";
		case AERON_HDR_OUTPUT_DISABLED:
			return "disabled";
		case AERON_HDR_OUTPUT_DISPLAY_SDR:
			return "display not in HDR mode";
		case AERON_HDR_OUTPUT_UNSUPPORTED:
			return "unsupported by the render backend";
	}
	return "unknown";
}

float Aeron_OutputHdrHeadroom(void) {
	float headroom;

	if (g_aeron.swapchain_composition != SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR ||
		g_aeron.hdr_paper_white_nits <= 0.0f) {
		return g_aeron.hdr_headroom;
	}
	/* SDL's headroom is relative to the OS SDR white. A paper-white override
	 * moves the game's reference white while the display peak stays fixed,
	 * so re-express that peak relative to the game's white. */
	headroom = g_aeron.hdr_headroom * g_aeron.hdr_sdr_white_level * 80.0f / g_aeron.hdr_paper_white_nits;
	return headroom < 1.0f ? 1.0f : headroom;
}

float Aeron_OutputSdrWhiteLevel(void) {
	if (g_aeron.swapchain_composition != SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR) {
		return 1.0f;
	}
	if (g_aeron.hdr_paper_white_nits > 0.0f) {
		return g_aeron.hdr_paper_white_nits / 80.0f;
	}
	return g_aeron.hdr_sdr_white_level;
}

void Aeron_SetOutputPaperWhiteNits(float nits) {
	if (nits <= 0.0f) {
		g_aeron.hdr_paper_white_nits = 0.0f;
		return;
	}
	g_aeron.hdr_paper_white_nits = SDL_clamp(nits, 80.0f, 1000.0f);
}

float Aeron_OutputPaperWhiteNits(void) { return g_aeron.hdr_paper_white_nits; }

void Aeron_SetOutputSdrContentGamma(float gamma) {
	if (gamma <= 0.0f) {
		g_aeron.hdr_sdr_content_gamma = 0.0f;
		return;
	}
	g_aeron.hdr_sdr_content_gamma = SDL_clamp(gamma, 1.0f, 3.0f);
}

float Aeron_OutputSdrContentGamma(void) { return g_aeron.hdr_sdr_content_gamma; }

/* Effective decode gamma for display-referred layers in the current
 * composition. Only the HDR swapchain sees the decoded linear light directly;
 * SDR compositions round-trip through the sRGB hardware encode and must keep
 * the exact piecewise inverse. */
static float Aeron_OutputSdrDecodeGamma(void) {
	if (g_aeron.swapchain_composition != SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR) {
		return 0.0f;
	}
	return g_aeron.hdr_sdr_content_gamma;
}

float Aeron_RenderPassOutputRgbScale(const AeronRenderPass* pass) {
	return pass && pass->output_rgb_scale > 0.0f ? pass->output_rgb_scale : 1.0f;
}

AeronTextureFormat Aeron_SwapchainFormat(void) {
	return Aeron_FromSdlTextureFormat(g_aeron.swapchain_format);
}

static int Aeron_CreatePixelFrameSampler(void) {
	SDL_GPUSamplerCreateInfo sampler_info;

	SDL_zero(sampler_info);
	sampler_info.min_filter     = SDL_GPU_FILTER_LINEAR;
	sampler_info.mag_filter     = SDL_GPU_FILTER_LINEAR;
	sampler_info.mipmap_mode    = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
	sampler_info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
	sampler_info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
	sampler_info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;

	g_aeron.pixel_frame_sampler = SDL_CreateGPUSampler(g_aeron.gpu_device, &sampler_info);
	if (!g_aeron.pixel_frame_sampler) {
		Aeron_LogError("aeron", "SDL_CreateGPUSampler failed: %s", SDL_GetError());
		return 0;
	}
	sampler_info.min_filter             = SDL_GPU_FILTER_NEAREST;
	sampler_info.mag_filter             = SDL_GPU_FILTER_NEAREST;
	g_aeron.pixel_frame_nearest_sampler = SDL_CreateGPUSampler(g_aeron.gpu_device, &sampler_info);
	if (!g_aeron.pixel_frame_nearest_sampler) {
		Aeron_LogError("aeron", "SDL_CreateGPUSampler failed: %s", SDL_GetError());
		SDL_ReleaseGPUSampler(g_aeron.gpu_device, g_aeron.pixel_frame_sampler);
		g_aeron.pixel_frame_sampler = NULL;
		return 0;
	}

	return 1;
}

static int Aeron_CreateFullscreenPipeline(SDL_GPUGraphicsPipeline** out_pipeline,
										  SDL_GPUTextureFormat      target_format,
										  AeronLayerBlendMode       blend_mode) {
	SDL_GPUColorTargetDescription     color_target;
	SDL_GPUGraphicsPipelineCreateInfo pipeline_info;

	if (!out_pipeline) {
		return 0;
	}

	SDL_zero(color_target);
	color_target.format = target_format;
	if (blend_mode == AERON_LAYER_BLEND_ALPHA || blend_mode == AERON_LAYER_BLEND_PREMULTIPLIED) {
		color_target.blend_state.src_color_blendfactor = blend_mode == AERON_LAYER_BLEND_PREMULTIPLIED
															 ? SDL_GPU_BLENDFACTOR_ONE
															 : SDL_GPU_BLENDFACTOR_SRC_ALPHA;
		color_target.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
		color_target.blend_state.color_blend_op        = SDL_GPU_BLENDOP_ADD;
		color_target.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
		color_target.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
		color_target.blend_state.alpha_blend_op        = SDL_GPU_BLENDOP_ADD;
		color_target.blend_state.enable_blend          = true;
	}

	SDL_zero(pipeline_info);
	pipeline_info.vertex_shader                         = g_aeron.fullscreen_vertex_shader;
	pipeline_info.fragment_shader                       = g_aeron.fullscreen_fragment_shader;
	pipeline_info.primitive_type                        = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
	pipeline_info.rasterizer_state.fill_mode            = SDL_GPU_FILLMODE_FILL;
	pipeline_info.rasterizer_state.cull_mode            = SDL_GPU_CULLMODE_NONE;
	pipeline_info.rasterizer_state.front_face           = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
	pipeline_info.rasterizer_state.enable_depth_clip    = true;
	pipeline_info.multisample_state.sample_count        = SDL_GPU_SAMPLECOUNT_1;
	pipeline_info.target_info.color_target_descriptions = &color_target;
	pipeline_info.target_info.num_color_targets         = 1;

	*out_pipeline = SDL_CreateGPUGraphicsPipeline(g_aeron.gpu_device, &pipeline_info);
	if (!*out_pipeline) {
		Aeron_SetRenderError("SDL_CreateGPUGraphicsPipeline failed for fullscreen target format %d: %s",
							 (int)target_format, SDL_GetError());
		return 0;
	}

	return 1;
}

static SDL_GPUTextureFormat Aeron_TextureFormatForPixelLayer(const AeronPixelLayerDesc* desc) {
	const AeronPixelFrameView* view;

	view = &desc->frame;
	if (desc->preserve_encoded_values) {
		return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	}
	if (view->color_space == AERON_COLOR_SPACE_LINEAR_SRGB) {
		return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	}

	return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
}

static SDL_GPUTextureFormat Aeron_ToSdlTextureFormat(AeronTextureFormat format) {
	switch (format) {
		case AERON_TEXTURE_FORMAT_RGBA8_UNORM:
			return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
		case AERON_TEXTURE_FORMAT_RGBA8_SRGB:
			return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
		case AERON_TEXTURE_FORMAT_BGRA8_UNORM:
			return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
		case AERON_TEXTURE_FORMAT_BGRA8_SRGB:
			return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
		case AERON_TEXTURE_FORMAT_D16_UNORM:
			return SDL_GPU_TEXTUREFORMAT_D16_UNORM;
		case AERON_TEXTURE_FORMAT_D24_UNORM:
			return SDL_GPU_TEXTUREFORMAT_D24_UNORM;
		case AERON_TEXTURE_FORMAT_D32_FLOAT:
			return SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
		case AERON_TEXTURE_FORMAT_R8_UNORM:
			return SDL_GPU_TEXTUREFORMAT_R8_UNORM;
		case AERON_TEXTURE_FORMAT_R8G8_UNORM:
			return SDL_GPU_TEXTUREFORMAT_R8G8_UNORM;
		case AERON_TEXTURE_FORMAT_R16_SNORM:
			return SDL_GPU_TEXTUREFORMAT_R16_SNORM;
		case AERON_TEXTURE_FORMAT_R16_FLOAT:
			return SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
		case AERON_TEXTURE_FORMAT_R32_FLOAT:
			return SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
		case AERON_TEXTURE_FORMAT_R32_UINT:
			return SDL_GPU_TEXTUREFORMAT_R32_UINT;
		case AERON_TEXTURE_FORMAT_R16G16_FLOAT:
			return SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
		case AERON_TEXTURE_FORMAT_R16G16_SNORM:
			return SDL_GPU_TEXTUREFORMAT_R16G16_SNORM;
		case AERON_TEXTURE_FORMAT_R32G32_FLOAT:
			return SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT;
		case AERON_TEXTURE_FORMAT_R11G11B10_UFLOAT:
			return SDL_GPU_TEXTUREFORMAT_R11G11B10_UFLOAT;
		case AERON_TEXTURE_FORMAT_RGBA16_FLOAT:
			return SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
		case AERON_TEXTURE_FORMAT_RGBA16_UNORM:
			return SDL_GPU_TEXTUREFORMAT_R16G16B16A16_UNORM;
		case AERON_TEXTURE_FORMAT_RGBA32_FLOAT:
			return SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
		case AERON_TEXTURE_FORMAT_R10G10B10A2_UNORM:
			return SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM;
		case AERON_TEXTURE_FORMAT_BC1_RGBA_UNORM:
			return SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM;
		case AERON_TEXTURE_FORMAT_BC1_RGBA_SRGB:
			return SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM_SRGB;
		case AERON_TEXTURE_FORMAT_BC3_RGBA_UNORM:
			return SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
		case AERON_TEXTURE_FORMAT_BC3_RGBA_SRGB:
			return SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM_SRGB;
		case AERON_TEXTURE_FORMAT_BC4_R_UNORM:
			return SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM;
		case AERON_TEXTURE_FORMAT_BC5_RG_UNORM:
			return SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM;
		case AERON_TEXTURE_FORMAT_BC6H_RGB_FLOAT:
			return SDL_GPU_TEXTUREFORMAT_BC6H_RGB_FLOAT;
		case AERON_TEXTURE_FORMAT_BC6H_RGB_UFLOAT:
			return SDL_GPU_TEXTUREFORMAT_BC6H_RGB_UFLOAT;
		case AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM:
			return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM;
		case AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB:
			return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB;
		default:
			return SDL_GPU_TEXTUREFORMAT_INVALID;
	}
}

/* Reverse mapping for the formats a swapchain can take. */
static AeronTextureFormat Aeron_FromSdlTextureFormat(SDL_GPUTextureFormat format) {
	switch (format) {
		case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM:
			return AERON_TEXTURE_FORMAT_RGBA8_UNORM;
		case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB:
			return AERON_TEXTURE_FORMAT_RGBA8_SRGB;
		case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM:
			return AERON_TEXTURE_FORMAT_BGRA8_UNORM;
		case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB:
			return AERON_TEXTURE_FORMAT_BGRA8_SRGB;
		case SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT:
			return AERON_TEXTURE_FORMAT_RGBA16_FLOAT;
		case SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM:
			return AERON_TEXTURE_FORMAT_R10G10B10A2_UNORM;
		default:
			return AERON_TEXTURE_FORMAT_UNKNOWN;
	}
}

static SDL_GPUBufferUsageFlags Aeron_ToSdlBufferUsage(uint32_t usage) {
	SDL_GPUBufferUsageFlags sdl_usage;

	sdl_usage = 0;
	if ((usage & AERON_BUFFER_USAGE_VERTEX) != 0) {
		sdl_usage |= SDL_GPU_BUFFERUSAGE_VERTEX;
	}
	if ((usage & AERON_BUFFER_USAGE_INDEX) != 0) {
		sdl_usage |= SDL_GPU_BUFFERUSAGE_INDEX;
	}
	if ((usage & AERON_BUFFER_USAGE_STORAGE) != 0) {
		sdl_usage |= SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
	}
	if ((usage & AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ) != 0) {
		sdl_usage |= SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
	}
	if ((usage & AERON_BUFFER_USAGE_COMPUTE_STORAGE_WRITE) != 0) {
		sdl_usage |= SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
	}

	return sdl_usage;
}

static SDL_GPUTextureUsageFlags Aeron_ToSdlTextureUsage(uint32_t usage) {
	SDL_GPUTextureUsageFlags sdl_usage;

	sdl_usage = 0;
	if ((usage & AERON_TEXTURE_USAGE_SAMPLED) != 0) {
		sdl_usage |= SDL_GPU_TEXTUREUSAGE_SAMPLER;
	}
	if ((usage & AERON_TEXTURE_USAGE_COLOR_TARGET) != 0) {
		sdl_usage |= SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
	}
	if ((usage & AERON_TEXTURE_USAGE_DEPTH_TARGET) != 0) {
		sdl_usage |= SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
	}
	if ((usage & AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ) != 0) {
		sdl_usage |= SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ;
	}
	if ((usage & AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE) != 0) {
		sdl_usage |= SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
	}
	if ((usage & AERON_TEXTURE_USAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE) != 0) {
		sdl_usage |= SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE;
	}
	if ((usage & AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ) != 0) {
		sdl_usage |= SDL_GPU_TEXTUREUSAGE_GRAPHICS_STORAGE_READ;
	}

	return sdl_usage;
}

static SDL_GPUFilter Aeron_ToSdlFilter(AeronFilter filter) {
	if (filter == AERON_FILTER_LINEAR) {
		return SDL_GPU_FILTER_LINEAR;
	}

	return SDL_GPU_FILTER_NEAREST;
}

static SDL_GPUSamplerMipmapMode Aeron_ToSdlMipFilter(AeronFilter filter) {
	if (filter == AERON_FILTER_LINEAR) {
		return SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
	}

	return SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
}

static SDL_GPUSamplerAddressMode Aeron_ToSdlAddressMode(AeronAddressMode mode) {
	switch (mode) {
		case AERON_ADDRESS_REPEAT:
			return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
		case AERON_ADDRESS_MIRRORED_REPEAT:
			return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT;
		case AERON_ADDRESS_CLAMP_TO_EDGE:
		default:
			return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
	}
}

static SDL_GPUShaderStage Aeron_ToSdlShaderStage(AeronShaderStage stage) {
	if (stage == AERON_SHADER_STAGE_FRAGMENT) {
		return SDL_GPU_SHADERSTAGE_FRAGMENT;
	}

	return SDL_GPU_SHADERSTAGE_VERTEX;
}

static SDL_GPUVertexElementFormat Aeron_ToSdlVertexFormat(AeronVertexFormat format) {
	switch (format) {
		case AERON_VERTEX_FORMAT_FLOAT:
			return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT;
		case AERON_VERTEX_FORMAT_FLOAT2:
			return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
		case AERON_VERTEX_FORMAT_FLOAT3:
			return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
		case AERON_VERTEX_FORMAT_FLOAT4:
			return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
		case AERON_VERTEX_FORMAT_UBYTE4_NORM:
			return SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
		case AERON_VERTEX_FORMAT_SHORT2_NORM:
			return SDL_GPU_VERTEXELEMENTFORMAT_SHORT2_NORM;
		case AERON_VERTEX_FORMAT_SHORT4_NORM:
			return SDL_GPU_VERTEXELEMENTFORMAT_SHORT4_NORM;
		case AERON_VERTEX_FORMAT_UINT:
			return SDL_GPU_VERTEXELEMENTFORMAT_UINT;
		default:
			return SDL_GPU_VERTEXELEMENTFORMAT_INVALID;
	}
}

static SDL_GPUPrimitiveType Aeron_ToSdlPrimitiveType(AeronPrimitiveType type) {
	switch (type) {
		case AERON_PRIMITIVE_LINES:
			return SDL_GPU_PRIMITIVETYPE_LINELIST;
		case AERON_PRIMITIVE_POINTS:
			return SDL_GPU_PRIMITIVETYPE_POINTLIST;
		case AERON_PRIMITIVE_TRIANGLE_STRIP:
			return SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP;
		case AERON_PRIMITIVE_TRIANGLES:
		default:
			return SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
	}
}

static int Aeron_IsValidSampleCount(AeronSampleCount sample_count) {
	return sample_count == AERON_SAMPLE_COUNT_1 || sample_count == AERON_SAMPLE_COUNT_2 ||
		   sample_count == AERON_SAMPLE_COUNT_4 || sample_count == AERON_SAMPLE_COUNT_8;
}

static AeronSampleCount Aeron_DescSampleCount(AeronSampleCount sample_count) {
	return sample_count == 0 ? AERON_SAMPLE_COUNT_1 : sample_count;
}

static SDL_GPUSampleCount Aeron_ToSdlSampleCount(AeronSampleCount sample_count) {
	switch (sample_count) {
		case AERON_SAMPLE_COUNT_2:
			return SDL_GPU_SAMPLECOUNT_2;
		case AERON_SAMPLE_COUNT_4:
			return SDL_GPU_SAMPLECOUNT_4;
		case AERON_SAMPLE_COUNT_8:
			return SDL_GPU_SAMPLECOUNT_8;
		case AERON_SAMPLE_COUNT_1:
		default:
			return SDL_GPU_SAMPLECOUNT_1;
	}
}

static SDL_GPUCullMode Aeron_ToSdlCullMode(AeronCullMode mode) {
	switch (mode) {
		case AERON_CULL_FRONT:
			return SDL_GPU_CULLMODE_FRONT;
		case AERON_CULL_BACK:
			return SDL_GPU_CULLMODE_BACK;
		case AERON_CULL_NONE:
		default:
			return SDL_GPU_CULLMODE_NONE;
	}
}

static SDL_GPUCompareOp Aeron_ToSdlCompareOp(AeronCompareOp op) {
	switch (op) {
		case AERON_COMPARE_LESS:
			return SDL_GPU_COMPAREOP_LESS;
		case AERON_COMPARE_LESS_EQUAL:
			return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
		case AERON_COMPARE_EQUAL:
			return SDL_GPU_COMPAREOP_EQUAL;
		case AERON_COMPARE_GREATER:
			return SDL_GPU_COMPAREOP_GREATER;
		case AERON_COMPARE_GREATER_EQUAL:
			return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
		case AERON_COMPARE_ALWAYS:
		default:
			return SDL_GPU_COMPAREOP_ALWAYS;
	}
}

static SDL_GPUBlendFactor Aeron_ToSdlBlendFactor(AeronBlendFactor factor) {
	switch (factor) {
		case AERON_BLEND_ZERO:
			return SDL_GPU_BLENDFACTOR_ZERO;
		case AERON_BLEND_ONE:
			return SDL_GPU_BLENDFACTOR_ONE;
		case AERON_BLEND_SRC_COLOR:
			return SDL_GPU_BLENDFACTOR_SRC_COLOR;
		case AERON_BLEND_ONE_MINUS_SRC_COLOR:
			return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
		case AERON_BLEND_DST_COLOR:
			return SDL_GPU_BLENDFACTOR_DST_COLOR;
		case AERON_BLEND_ONE_MINUS_DST_COLOR:
			return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
		case AERON_BLEND_SRC_ALPHA:
			return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
		case AERON_BLEND_ONE_MINUS_SRC_ALPHA:
			return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
		case AERON_BLEND_DST_ALPHA:
			return SDL_GPU_BLENDFACTOR_DST_ALPHA;
		case AERON_BLEND_ONE_MINUS_DST_ALPHA:
			return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
		default:
			return SDL_GPU_BLENDFACTOR_ONE;
	}
}

static SDL_GPUBlendOp Aeron_ToSdlBlendOp(AeronBlendOp op) {
	switch (op) {
		case AERON_BLEND_OP_SUBTRACT:
			return SDL_GPU_BLENDOP_SUBTRACT;
		case AERON_BLEND_OP_REVERSE_SUBTRACT:
			return SDL_GPU_BLENDOP_REVERSE_SUBTRACT;
		case AERON_BLEND_OP_MIN:
			return SDL_GPU_BLENDOP_MIN;
		case AERON_BLEND_OP_MAX:
			return SDL_GPU_BLENDOP_MAX;
		case AERON_BLEND_OP_ADD:
		default:
			return SDL_GPU_BLENDOP_ADD;
	}
}

static int Aeron_IsDepthTextureFormat(AeronTextureFormat format) {
	return format == AERON_TEXTURE_FORMAT_D16_UNORM || format == AERON_TEXTURE_FORMAT_D24_UNORM ||
		   format == AERON_TEXTURE_FORMAT_D32_FLOAT;
}

static int Aeron_IsCompressedTextureFormat(AeronTextureFormat format) {
	return format >= AERON_TEXTURE_FORMAT_BC1_RGBA_UNORM && format <= AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB;
}

/* Renderable color formats: anything that is not depth, compressed, or unknown.
 * Actual driver support is a separate question (Aeron_TextureFormatSupported). */
static int Aeron_IsColorTextureFormat(AeronTextureFormat format) {
	return format != AERON_TEXTURE_FORMAT_UNKNOWN && !Aeron_IsDepthTextureFormat(format) &&
		   !Aeron_IsCompressedTextureFormat(format);
}

static int Aeron_PixelFormatBytesPerPixel(AeronPixelFormat format) {
	switch (format) {
		case AERON_PIXEL_FORMAT_INDEX8:
			return 1;
		case AERON_PIXEL_FORMAT_RGB555:
		case AERON_PIXEL_FORMAT_RGB565:
			return 2;
		case AERON_PIXEL_FORMAT_XRGB8888:
		case AERON_PIXEL_FORMAT_ARGB8888:
		case AERON_PIXEL_FORMAT_RGBA8888:
		case AERON_PIXEL_FORMAT_BGRA8888:
			return 4;
		default:
			return 0;
	}
}

static SDL_PixelFormat Aeron_SdlPixelFormatForPixelFrame(AeronPixelFormat format) {
	switch (format) {
		case AERON_PIXEL_FORMAT_RGB555:
			return SDL_PIXELFORMAT_XRGB1555;
		case AERON_PIXEL_FORMAT_RGB565:
			return SDL_PIXELFORMAT_RGB565;
		case AERON_PIXEL_FORMAT_XRGB8888:
			return SDL_PIXELFORMAT_XRGB32;
		case AERON_PIXEL_FORMAT_ARGB8888:
			return SDL_PIXELFORMAT_ARGB32;
		case AERON_PIXEL_FORMAT_RGBA8888:
			return SDL_PIXELFORMAT_RGBA32;
		case AERON_PIXEL_FORMAT_BGRA8888:
			return SDL_PIXELFORMAT_BGRA32;
		default:
			return SDL_PIXELFORMAT_UNKNOWN;
	}
}

static SDL_Colorspace Aeron_SdlColorspaceForPixelFrame(AeronColorSpace color_space) {
	if (color_space == AERON_COLOR_SPACE_LINEAR_SRGB) {
		return SDL_COLORSPACE_SRGB_LINEAR;
	}

	return SDL_COLORSPACE_SRGB;
}

static void Aeron_ReleasePixelLayerUpload(AeronPixelLayerUpload* upload) {
	if (!upload) {
		return;
	}

	if (upload->transfer) {
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, upload->transfer);
		upload->transfer = NULL;
	}

	if (upload->texture) {
		SDL_ReleaseGPUTexture(g_aeron.gpu_device, upload->texture);
		upload->texture = NULL;
	}

	upload->width                      = 0;
	upload->height                     = 0;
	upload->transfer_size              = 0;
	upload->texture_format             = SDL_GPU_TEXTUREFORMAT_INVALID;
	upload->uploaded_generation        = 0;
	upload->uploaded_pixels            = NULL;
	upload->uploaded_color_key_enabled = 0;
	upload->uploaded_color_key         = 0;
}

static void Aeron_ReleasePixelLayerUploads(void) {
	int i;

	for (i = 0; i < AERON_MAX_PIXEL_LAYER_UPLOADS; ++i) {
		Aeron_ReleasePixelLayerUpload(&g_aeron.pixel_layer_uploads[i]);
	}
	Aeron_ReleasePixelLayerUpload(&g_aeron.composition_pixel_upload);
}

static int Aeron_EnsurePixelLayerUpload(AeronPixelLayerUpload* upload, const AeronPixelLayerDesc* desc) {
	const AeronPixelFrameView*      view;
	SDL_GPUTextureCreateInfo        texture_info;
	SDL_GPUTransferBufferCreateInfo transfer_info;
	SDL_GPUTextureFormat            texture_format;
	uint64_t                        transfer_size;

	if (!upload || !desc) {
		return 0;
	}

	view           = &desc->frame;
	texture_format = Aeron_TextureFormatForPixelLayer(desc);
	transfer_size  = (uint64_t)view->width * (uint64_t)view->height * 4u;
	if (transfer_size > UINT32_MAX) {
		return 0;
	}

	if (upload->texture && upload->width == view->width && upload->height == view->height &&
		upload->texture_format == texture_format && upload->transfer_size >= (uint32_t)transfer_size) {
		return 1;
	}

	Aeron_ReleasePixelLayerUpload(upload);

	SDL_zero(texture_info);
	texture_info.type                 = SDL_GPU_TEXTURETYPE_2D;
	texture_info.format               = texture_format;
	texture_info.usage                = SDL_GPU_TEXTUREUSAGE_SAMPLER;
	texture_info.width                = (uint32_t)view->width;
	texture_info.height               = (uint32_t)view->height;
	texture_info.layer_count_or_depth = 1;
	texture_info.num_levels           = 1;
	texture_info.sample_count         = SDL_GPU_SAMPLECOUNT_1;

	upload->texture = SDL_CreateGPUTexture(g_aeron.gpu_device, &texture_info);
	if (!upload->texture) {
		Aeron_SetRenderError("SDL_CreateGPUTexture failed for pixel frame: %s", SDL_GetError());
		return 0;
	}
	AeronGpuDebug_NameTexture(g_aeron.gpu_device, upload->texture, "aeron.pixel_layer");

	SDL_zero(transfer_info);
	transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
	transfer_info.size  = (uint32_t)transfer_size;

	upload->transfer = SDL_CreateGPUTransferBuffer(g_aeron.gpu_device, &transfer_info);
	if (!upload->transfer) {
		Aeron_SetRenderError("SDL_CreateGPUTransferBuffer failed for pixel frame: %s", SDL_GetError());
		Aeron_ReleasePixelLayerUpload(upload);
		return 0;
	}

	upload->width          = view->width;
	upload->height         = view->height;
	upload->transfer_size  = (uint32_t)transfer_size;
	upload->texture_format = texture_format;
	return 1;
}

static void Aeron_WriteRgba8(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
	dst[0] = r;
	dst[1] = g;
	dst[2] = b;
	dst[3] = a;
}

static int Aeron_ConvertIndexed8PixelFrameToRgba8(uint8_t* dst, const AeronPixelLayerDesc* desc) {
	const AeronPixelFrameView* view;
	int                        y;

	view = &desc->frame;
	if (!dst || !view || !view->pixels || !view->palette || view->width <= 0 || view->height <= 0) {
		return 0;
	}

	for (y = 0; y < view->height; ++y) {
		const uint8_t* src_row = (const uint8_t*)view->pixels + (size_t)y * (size_t)view->pitch;
		uint8_t*       dst_row = dst + (size_t)y * (size_t)view->width * 4u;
		int            x;

		for (x = 0; x < view->width; ++x) {
			uint8_t* out = dst_row + (size_t)x * 4u;

			const AeronPaletteEntry* entry = &view->palette[src_row[x]];
			Aeron_WriteRgba8(out, entry->r, entry->g, entry->b,
							 desc->color_key_enabled && src_row[x] == (uint8_t)desc->color_key ? 0
																							   : entry->a);
		}
	}

	return 1;
}

static uint32_t Aeron_ReadRawPixelValue(const uint8_t* src, AeronPixelFormat format) {
	switch (format) {
		case AERON_PIXEL_FORMAT_INDEX8:
			return src[0];
		case AERON_PIXEL_FORMAT_RGB555:
		case AERON_PIXEL_FORMAT_RGB565:
			return (uint32_t)src[0] | ((uint32_t)src[1] << 8);
		case AERON_PIXEL_FORMAT_XRGB8888:
		case AERON_PIXEL_FORMAT_ARGB8888:
		case AERON_PIXEL_FORMAT_RGBA8888:
		case AERON_PIXEL_FORMAT_BGRA8888:
			return (uint32_t)src[0] | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) |
				   ((uint32_t)src[3] << 24);
		default:
			return 0;
	}
}

static void Aeron_ApplyPixelLayerColorKey(uint8_t* dst, const AeronPixelLayerDesc* desc) {
	const AeronPixelFrameView* view;
	int                        bytes_per_pixel;
	int                        y;

	if (!dst || !desc || !desc->color_key_enabled) {
		return;
	}

	view            = &desc->frame;
	bytes_per_pixel = Aeron_PixelFormatBytesPerPixel(view->format);
	if (bytes_per_pixel == 0) {
		return;
	}

	for (y = 0; y < view->height; ++y) {
		const uint8_t* src_row = (const uint8_t*)view->pixels + (size_t)y * (size_t)view->pitch;
		uint8_t*       dst_row = dst + (size_t)y * (size_t)view->width * 4u;
		int            x;

		for (x = 0; x < view->width; ++x) {
			if (Aeron_ReadRawPixelValue(src_row + (size_t)x * (size_t)bytes_per_pixel, view->format) ==
				desc->color_key) {
				dst_row[(size_t)x * 4u + 3u] = 0;
			}
		}
	}
}

static void Aeron_ApplyPixelLayerCoverage(uint8_t* dst, const AeronPixelLayerDesc* desc) {
	const AeronPixelFrameView* view;
	int                        pitch;
	int                        y;

	if (!dst || !desc || !desc->coverage) {
		return;
	}

	view  = &desc->frame;
	pitch = desc->coverage_pitch > 0 ? desc->coverage_pitch : view->width;
	for (y = 0; y < view->height; ++y) {
		const uint8_t* coverage_row = desc->coverage + (size_t)y * (size_t)pitch;
		uint8_t*       dst_row      = dst + (size_t)y * (size_t)view->width * 4u;
		int            x;

		for (x = 0; x < view->width; ++x) {
			const uint8_t coverage = coverage_row[x];
			uint8_t*      alpha    = &dst_row[(size_t)x * 4u + 3u];
			if (coverage == 0) {
				*alpha = 0;
			} else if (coverage != 255) {
				*alpha = (uint8_t)(((unsigned)*alpha * (unsigned)coverage + 127u) / 255u);
			}
		}
	}
}

static int Aeron_ConvertPixelLayerToRgba8(uint8_t* dst, const AeronPixelLayerDesc* desc) {
	const AeronPixelFrameView* view;
	SDL_PixelFormat            src_format;
	SDL_Colorspace             colorspace;
	int                        result;

	if (!dst || !desc) {
		return 0;
	}

	view = &desc->frame;
	if (!view->pixels || view->width <= 0 || view->height <= 0) {
		return 0;
	}

	if (view->format == AERON_PIXEL_FORMAT_INDEX8) {
		if (!Aeron_ConvertIndexed8PixelFrameToRgba8(dst, desc)) {
			return 0;
		}
		Aeron_ApplyPixelLayerCoverage(dst, desc);
		return 1;
	}

	if (view->format == AERON_PIXEL_FORMAT_RGBA8888 && !desc->color_key_enabled) {
		const size_t row_bytes = (size_t)view->width * 4u;
		for (int y = 0; y < view->height; ++y) {
			memcpy(dst + (size_t)y * row_bytes,
				   (const uint8_t*)view->pixels + (size_t)y * (size_t)view->pitch, row_bytes);
		}
		Aeron_ApplyPixelLayerCoverage(dst, desc);
		return 1;
	}

	src_format = Aeron_SdlPixelFormatForPixelFrame(view->format);
	if (src_format == SDL_PIXELFORMAT_UNKNOWN) {
		return 0;
	}

	colorspace = Aeron_SdlColorspaceForPixelFrame(desc->preserve_encoded_values ? AERON_COLOR_SPACE_SRGB
																				: view->color_space);
	result = SDL_ConvertPixelsAndColorspace(view->width, view->height, src_format, colorspace, 0,
											view->pixels, view->pitch, SDL_PIXELFORMAT_RGBA32, colorspace, 0,
											dst, view->width * 4);
	if (result) {
		Aeron_ApplyPixelLayerColorKey(dst, desc);
		Aeron_ApplyPixelLayerCoverage(dst, desc);
	}
	return result;
}

static SDL_PixelFormat Aeron_SdlPixelFormatForTextureUpload(AeronTextureFormat format) {
	switch (format) {
		case AERON_TEXTURE_FORMAT_RGBA8_UNORM:
		case AERON_TEXTURE_FORMAT_RGBA8_SRGB:
			return SDL_PIXELFORMAT_RGBA32;
		case AERON_TEXTURE_FORMAT_BGRA8_UNORM:
		case AERON_TEXTURE_FORMAT_BGRA8_SRGB:
			return SDL_PIXELFORMAT_BGRA32;
		default:
			return SDL_PIXELFORMAT_UNKNOWN;
	}
}

static int Aeron_ConvertIndexed8ToTextureUpload(uint8_t* dst, const AeronTextureUploadDesc* desc,
												SDL_PixelFormat dst_format) {
	uint32_t packed_palette[256];
	int      y;
	int      palette_index;

	if (!dst || !desc || !desc->pixels || !desc->palette || desc->width <= 0 || desc->height <= 0) {
		return 0;
	}

	for (palette_index = 0; palette_index < 256; ++palette_index) {
		const AeronPaletteEntry* entry = &desc->palette[palette_index];
		uint8_t*                 out   = (uint8_t*)&packed_palette[palette_index];

		if (dst_format == SDL_PIXELFORMAT_BGRA32) {
			out[0] = entry->b;
			out[1] = entry->g;
			out[2] = entry->r;
			out[3] = entry->a;
		} else {
			out[0] = entry->r;
			out[1] = entry->g;
			out[2] = entry->b;
			out[3] = entry->a;
		}
	}

	for (y = 0; y < desc->height; ++y) {
		const uint8_t* src_row = (const uint8_t*)desc->pixels + (size_t)y * (size_t)desc->pitch;
		uint32_t*      dst_row = (uint32_t*)(dst + (size_t)y * (size_t)desc->width * 4u);
		int            x;

		for (x = 0; x < desc->width; ++x) {
			dst_row[x] = packed_palette[src_row[x]];
		}
	}

	return 1;
}

static int Aeron_ConvertTextureUploadToGpuPixels(uint8_t* dst, const AeronTextureUploadDesc* desc,
												 SDL_PixelFormat dst_format) {
	SDL_PixelFormat src_format;
	SDL_Colorspace  colorspace;

	if (!dst || !desc || !desc->texture || !desc->pixels || desc->width <= 0 || desc->height <= 0) {
		return 0;
	}

	if (desc->pixel_format == AERON_PIXEL_FORMAT_INDEX8) {
		return Aeron_ConvertIndexed8ToTextureUpload(dst, desc, dst_format);
	}

	src_format = Aeron_SdlPixelFormatForPixelFrame(desc->pixel_format);
	if (src_format == SDL_PIXELFORMAT_UNKNOWN || dst_format == SDL_PIXELFORMAT_UNKNOWN) {
		return 0;
	}

	colorspace = Aeron_SdlColorspaceForPixelFrame(desc->color_space);
	return SDL_ConvertPixelsAndColorspace(desc->width, desc->height, src_format, colorspace, 0, desc->pixels,
										  desc->pitch, dst_format, colorspace, 0, dst, desc->width * 4);
}

static int Aeron_UploadPixelLayer(SDL_GPUCommandBuffer* command_buffer, AeronPixelLayerUpload* upload,
								  const AeronPixelLayerDesc* desc) {
	const AeronPixelFrameView* view;
	void*                      mapped;
	SDL_GPUCopyPass*           copy_pass;
	SDL_GPUTextureTransferInfo source;
	SDL_GPUTextureRegion       destination;

	if (!desc) {
		return 0;
	}

	view = &desc->frame;
	if (!Aeron_EnsurePixelLayerUpload(upload, desc)) {
		return 0;
	}

	/* A coverage plane may be rewritten in place; its address does not
	 * identify its contents. */
	if (upload->uploaded_generation == view->generation && upload->uploaded_pixels == view->pixels &&
		upload->uploaded_preserve_encoded_values == desc->preserve_encoded_values &&
		upload->uploaded_color_key_enabled == desc->color_key_enabled &&
		upload->uploaded_color_key == desc->color_key && desc->coverage == NULL &&
		upload->uploaded_coverage == NULL) {
		return 1;
	}

	mapped = SDL_MapGPUTransferBuffer(g_aeron.gpu_device, upload->transfer, true);
	if (!mapped) {
		Aeron_SetRenderError("SDL_MapGPUTransferBuffer failed for pixel frame: %s", SDL_GetError());
		return 0;
	}

	if (!Aeron_ConvertPixelLayerToRgba8((uint8_t*)mapped, desc)) {
		SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, upload->transfer);
		Aeron_SetRenderError("Unsupported or invalid Aeron pixel frame format");
		return 0;
	}

	SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, upload->transfer);

	SDL_zero(source);
	source.transfer_buffer = upload->transfer;
	source.pixels_per_row  = (uint32_t)view->width;
	source.rows_per_layer  = (uint32_t)view->height;

	SDL_zero(destination);
	destination.texture = upload->texture;
	destination.w       = (uint32_t)view->width;
	destination.h       = (uint32_t)view->height;
	destination.d       = 1;

	AeronGpuDebug_Push(command_buffer, "Pixel layer upload");
	SDL_ClearError();
	copy_pass = SDL_BeginGPUCopyPass(command_buffer);
	if (!copy_pass) {
		Aeron_SetRenderError("SDL_BeginGPUCopyPass failed for pixel frame: %s", SDL_GetError());
		AeronGpuDebug_Pop(command_buffer);
		return 0;
	}

	SDL_UploadToGPUTexture(copy_pass, &source, &destination, true);
	SDL_EndGPUCopyPass(copy_pass);
	AeronGpuDebug_Pop(command_buffer);

	upload->uploaded_generation              = view->generation;
	upload->uploaded_pixels                  = view->pixels;
	upload->uploaded_preserve_encoded_values = desc->preserve_encoded_values;
	upload->uploaded_color_key_enabled       = desc->color_key_enabled;
	upload->uploaded_color_key               = desc->color_key;
	upload->uploaded_coverage                = desc->coverage;
	return 1;
}

static void Aeron_ProjectLogicalRect(const SDL_Rect* content_rect, const AeronRectI* logical_rect,
									 SDL_Rect* out_rect) {
	if (!content_rect || !logical_rect || !out_rect || g_aeron.logical_width <= 0 ||
		g_aeron.logical_height <= 0) {
		return;
	}

	out_rect->x = content_rect->x + (logical_rect->x * content_rect->w) / g_aeron.logical_width;
	out_rect->y = content_rect->y + (logical_rect->y * content_rect->h) / g_aeron.logical_height;
	out_rect->w = (logical_rect->width * content_rect->w) / g_aeron.logical_width;
	out_rect->h = (logical_rect->height * content_rect->h) / g_aeron.logical_height;
}

static SDL_GPUGraphicsPipeline* Aeron_PipelineForTarget(SDL_GPUTextureFormat target_format,
														AeronLayerBlendMode  blend_mode) {
	int i;

	for (i = 0; i < g_aeron.fullscreen_pipeline_count; ++i) {
		AeronFullscreenPipeline* cached = &g_aeron.fullscreen_pipelines[i];
		if (cached->format == target_format && cached->blend_mode == blend_mode) {
			return cached->pipeline;
		}
	}

	if (g_aeron.fullscreen_pipeline_count >=
		(int)(sizeof(g_aeron.fullscreen_pipelines) / sizeof(g_aeron.fullscreen_pipelines[0]))) {
		return NULL;
	}

	i                                          = g_aeron.fullscreen_pipeline_count++;
	g_aeron.fullscreen_pipelines[i].format     = target_format;
	g_aeron.fullscreen_pipelines[i].blend_mode = blend_mode;
	if (!Aeron_CreateFullscreenPipeline(&g_aeron.fullscreen_pipelines[i].pipeline, target_format,
										blend_mode)) {
		--g_aeron.fullscreen_pipeline_count;
		SDL_zero(g_aeron.fullscreen_pipelines[i]);
		return NULL;
	}

	return g_aeron.fullscreen_pipelines[i].pipeline;
}

static int Aeron_IsSrgbSdlTextureFormat(SDL_GPUTextureFormat format) {
	return format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB ||
		   format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
}

static int Aeron_IsValidPixelSamplingMode(AeronPixelSamplingMode sampling) {
	return sampling >= AERON_PIXEL_SAMPLING_LINEAR && sampling <= AERON_PIXEL_SAMPLING_SHARP_BILINEAR;
}

static SDL_GPUSampler* Aeron_PixelSampler(AeronPixelSamplingMode sampling) {
	return sampling == AERON_PIXEL_SAMPLING_NEAREST ? g_aeron.pixel_frame_nearest_sampler
													: g_aeron.pixel_frame_sampler;
}

static int Aeron_DrawTexture(SDL_GPUCommandBuffer* command_buffer, SDL_GPURenderPass* render_pass,
							 SDL_GPUTexture* texture, SDL_GPUSampler* sampler,
							 SDL_GPUTextureFormat target_format, int target_w, int target_h,
							 int texture_is_srgb, AeronColorSpace color_space, int sharp_bilinear,
							 float output_rgb_scale, float decode_gamma, const SDL_Rect* dst_rect,
							 AeronLayerBlendMode blend_mode, const float tint_rgba[4],
							 const float bias_rgba[4], const SDL_Rect* scissor_rect) {
	SDL_GPUViewport              viewport;
	SDL_GPUTextureSamplerBinding binding;
	SDL_GPUGraphicsPipeline*     pipeline;
	SDL_Rect                     scissor;
	float                        fragment_uniform[16];

	pipeline = Aeron_PipelineForTarget(target_format, blend_mode);
	if (!command_buffer || !texture || !sampler || !pipeline || !dst_rect || dst_rect->w <= 0 ||
		dst_rect->h <= 0) {
		return 0;
	}

	binding.texture = texture;
	binding.sampler = sampler;
	/* params.x decode mode: 1 = shader-decode an sRGB-encoded source; 2 =
	 * display-gamma remap of display-referred content that reaches the shader
	 * already linear (through a hardware-decoding _SRGB view). Mode 2 only
	 * acts under a positive decode gamma, so SDR compositions keep their
	 * exact piecewise round trip without a special case here. */
	fragment_uniform[0] = 0.0f;
	if (color_space == AERON_COLOR_SPACE_SRGB) {
		fragment_uniform[0] = texture_is_srgb ? 2.0f : 1.0f;
	} else if (color_space == AERON_COLOR_SPACE_LINEAR_DISPLAY) {
		fragment_uniform[0] = 2.0f;
	}
	fragment_uniform[1]  = sharp_bilinear ? 1.0f : 0.0f;
	fragment_uniform[2]  = output_rgb_scale > 0.0f ? output_rgb_scale : 1.0f;
	fragment_uniform[3]  = decode_gamma > 0.0f ? decode_gamma : 0.0f;
	fragment_uniform[4]  = tint_rgba ? tint_rgba[0] : 1.0f;
	fragment_uniform[5]  = tint_rgba ? tint_rgba[1] : 1.0f;
	fragment_uniform[6]  = tint_rgba ? tint_rgba[2] : 1.0f;
	fragment_uniform[7]  = tint_rgba ? tint_rgba[3] : 1.0f;
	fragment_uniform[8]  = bias_rgba ? bias_rgba[0] : 0.0f;
	fragment_uniform[9]  = bias_rgba ? bias_rgba[1] : 0.0f;
	fragment_uniform[10] = bias_rgba ? bias_rgba[2] : 0.0f;
	/* Tells the decode that the colours are premultiplied by alpha. */
	fragment_uniform[11] = blend_mode == AERON_LAYER_BLEND_PREMULTIPLIED ? 1.0f : 0.0f;
	/* The layer's whole rect: the shader maps it to the texture, so the
	 * viewport can stop at the target's edges. */
	fragment_uniform[12] = (float)dst_rect->x;
	fragment_uniform[13] = (float)dst_rect->y;
	fragment_uniform[14] = 1.0f / (float)dst_rect->w;
	fragment_uniform[15] = 1.0f / (float)dst_rect->h;

	scissor = *dst_rect;
	if (scissor_rect && !SDL_GetRectIntersection(scissor_rect, dst_rect, &scissor)) {
		return 1; /* fully clipped away */
	}

	/* The viewport and the scissor must lie within the render target, and
	 * a dst rect can hang past an edge (a cursor layer near the window's
	 * border). Both take the part inside the target; the shader still maps
	 * the whole dst rect to the texture, so the layer is cropped, not
	 * squeezed. */
	if (target_w > 0 && target_h > 0) {
		SDL_Rect target_rect = { 0, 0, target_w, target_h };
		if (!SDL_GetRectIntersection(&scissor, &target_rect, &scissor)) {
			return 1; /* fully off-target */
		}
	}

	SDL_BindGPUGraphicsPipeline(render_pass, pipeline);
	SDL_BindGPUFragmentSamplers(render_pass, 0, &binding, 1);
	SDL_PushGPUFragmentUniformData(command_buffer, 0, fragment_uniform, sizeof(fragment_uniform));
	Aeron_RecordUniformPush(sizeof(fragment_uniform));
	viewport.x         = (float)scissor.x;
	viewport.y         = (float)scissor.y;
	viewport.w         = (float)scissor.w;
	viewport.h         = (float)scissor.h;
	viewport.min_depth = 0.0f;
	viewport.max_depth = 1.0f;
	SDL_SetGPUViewport(render_pass, &viewport);
	SDL_SetGPUScissor(render_pass, &scissor);
	SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
	return 1;
}

/* Creates a device with the common feature contract used by both the optional
 * Vulkan FP16 attempt and the baseline retry. With `xr`, SDL creates the
 * device together with an OpenXR instance. */
static SDL_GPUDevice* Aeron_CreateGPUDeviceWithOptions(SDL_GPUShaderFormat   shader_formats,
													   SDL_GPUVulkanOptions* vulkan_options, int xr) {
	SDL_PropertiesID properties = SDL_CreateProperties();
	SDL_GPUDevice*   device;
	bool             properties_set;

	if (!properties) {
		return NULL;
	}

	/* Debug builds enable backend validation and resource naming. Aeron always
	 * clips depth, does not use shader clip distances, and keeps indirect
	 * first_instance at zero, so avoid requiring those Vulkan features. */
	properties_set =
		SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN,
							   AERON_GPU_DEBUG_LABELS != 0) &&
		SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN,
							   (shader_formats & SDL_GPU_SHADERFORMAT_MSL) != 0) &&
		SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN,
							   (shader_formats & SDL_GPU_SHADERFORMAT_SPIRV) != 0) &&
		SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXIL_BOOLEAN,
							   (shader_formats & SDL_GPU_SHADERFORMAT_DXIL) != 0) &&
		SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false) &&
		SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN,
							   false) &&
		SDL_SetBooleanProperty(
			properties, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN, false);
	if (properties_set && vulkan_options) {
		properties_set = SDL_SetPointerProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER,
												vulkan_options);
	}
	if (properties_set && xr) {
		properties_set = AeronXr_SetDeviceProperties(properties) != 0;
	}
	if (!properties_set) {
		SDL_DestroyProperties(properties);
		return NULL;
	}

	device = SDL_CreateGPUDeviceWithProperties(properties);
	SDL_DestroyProperties(properties);
	return device;
}

/* Creates the device with 16-bit float and integer shader types on Vulkan,
 * which the FP16 FSR shaders need, and without them when the driver has
 * none. SDL only reads the Vulkan 1.0 feature struct and the
 * VkPhysicalDeviceVulkan1xFeatures structs, and only from Vulkan 1.2: it
 * skips the older per-extension feature structs without an error. */
static SDL_GPUDevice* Aeron_CreateGPUDeviceWithOptionalFp16(SDL_GPUShaderFormat shader_formats, int xr) {
	g_aeron.vulkan_shader_fp16 = 0;
#if defined(AERON_HAS_VULKAN_FP16_DEVICE_OPTIONS)
	VkPhysicalDeviceFeatures         features;
	VkPhysicalDeviceVulkan12Features features12;
	SDL_GPUVulkanOptions             vulkan_options;
	SDL_GPUDevice*                   device;

	memset(&features, 0, sizeof(features));
	features.shaderInt16 = VK_TRUE;
	memset(&features12, 0, sizeof(features12));
	features12.sType         = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
	features12.shaderFloat16 = VK_TRUE;
	memset(&vulkan_options, 0, sizeof(vulkan_options));
	vulkan_options.vulkan_api_version                 = VK_API_VERSION_1_2;
	vulkan_options.feature_list                       = &features12;
	vulkan_options.vulkan_10_physical_device_features = &features;

	device = Aeron_CreateGPUDeviceWithOptions(shader_formats, &vulkan_options, xr);
	if (device) {
		g_aeron.vulkan_shader_fp16 = 1;
		return device;
	}
	/* With `xr`, the usual reason is that there is no headset, and the
	 * caller reports it. */
	if (!xr) {
		Aeron_LogWarn("aeron", "GPU creation with optional Vulkan FP16 failed: %s; retrying baseline device",
					  SDL_GetError());
	}
#endif
	return Aeron_CreateGPUDeviceWithOptions(shader_formats, NULL, xr);
}

/* Creates the device with an OpenXR session, for VR. Returns NULL, with the
 * reason in `reason`, when the OpenXR loader, the runtime or the headset is
 * missing, or when the session can't be created. */
static SDL_GPUDevice* Aeron_CreateXrGPUDevice(SDL_GPUShaderFormat shader_formats, char* reason,
											  size_t reason_size) {
	SDL_GPUDevice* device;

	if (!AeronXr_PrepareDevice(reason, reason_size)) {
		return NULL;
	}
	device = Aeron_CreateGPUDeviceWithOptionalFp16(shader_formats, 1);
	if (!device) {
		SDL_snprintf(reason, reason_size, "no headset is ready (%s)", SDL_GetError());
		AeronXr_DeviceCreateFailed();
		AeronXr_DestroyInstance();
		return NULL;
	}
	if (!AeronXr_DeviceCreated(device, reason, reason_size)) {
		AeronXr_DestroySession(device);
		SDL_DestroyGPUDevice(device);
		AeronXr_DestroyInstance();
		return NULL;
	}
	return device;
}

/* Destroys the device. With VR, the session goes first and the OpenXR
 * instance last: the runtime took part in creating the device, and SDL
 * leaves the instance to its owner. */
static void Aeron_DestroyGPUDevice(void) {
	SDL_WaitForGPUIdle(g_aeron.gpu_device);
	AeronXr_DestroySession(g_aeron.gpu_device);
	SDL_DestroyGPUDevice(g_aeron.gpu_device);
	g_aeron.gpu_device = NULL;
	AeronXr_DestroyInstance();
}

/* Creates the device for the startup VR mode. When VR can't start, a device
 * without VR is created, and the reason is kept for Aeron_XrStartError. */
static SDL_GPUDevice* Aeron_CreateGPUDeviceForXrMode(SDL_GPUShaderFormat shader_formats) {
	g_aeron.xr_start_error[0] = '\0';
	if (g_aeron.xr_mode != AERON_XR_OFF) {
		SDL_GPUDevice* device =
			Aeron_CreateXrGPUDevice(shader_formats, g_aeron.xr_start_error, sizeof g_aeron.xr_start_error);
		if (device) {
			g_aeron.xr_start_error[0] = '\0';
			return device;
		}
		Aeron_LogWarn("aeron.xr", "VR could not start: %s", g_aeron.xr_start_error);
	}
	SDL_GPUDevice* device = Aeron_CreateGPUDeviceWithOptionalFp16(shader_formats, 0);
	if (!device) {
		Aeron_LogError("aeron", "SDL_CreateGPUDevice failed: %s", SDL_GetError());
	}
	return device;
}

/* The pointer that the headset shows on the virtual screen: an arrow with
 * its tip at the top left. 'X' is black, '.' is white. */
#define AERON_XR_POINTER_WIDTH 12
#define AERON_XR_POINTER_HEIGHT 18
static const char* const g_xr_pointer_rows[AERON_XR_POINTER_HEIGHT] = {
	"X           ", "XX          ", "X.X         ", "X..X        ", "X...X       ", "X....X      ",
	"X.....X     ", "X......X    ", "X.......X   ", "X........X  ", "X.........X ", "X......XXXXX",
	"X...X..X    ", "X..X X..X   ", "X.X  X..X   ", "XX    X..X  ", "X     X..X  ", "       XX   ",
};

static int Aeron_CreateXrPointerTexture(void) {
	const uint32_t                  size = AERON_XR_POINTER_WIDTH * AERON_XR_POINTER_HEIGHT * 4;
	SDL_GPUTextureCreateInfo        info;
	SDL_GPUTransferBufferCreateInfo transfer_info;
	SDL_GPUTransferBuffer*          transfer;
	SDL_GPUCommandBuffer*           command_buffer;
	SDL_GPUCopyPass*                copy_pass;
	SDL_GPUTextureTransferInfo      source;
	SDL_GPUTextureRegion            destination;
	uint8_t*                        pixels;

	SDL_zero(info);
	info.type                  = SDL_GPU_TEXTURETYPE_2D;
	info.format                = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
	info.usage                 = SDL_GPU_TEXTUREUSAGE_SAMPLER;
	info.width                 = AERON_XR_POINTER_WIDTH;
	info.height                = AERON_XR_POINTER_HEIGHT;
	info.layer_count_or_depth  = 1;
	info.num_levels            = 1;
	g_aeron.xr_pointer_texture = SDL_CreateGPUTexture(g_aeron.gpu_device, &info);
	SDL_zero(transfer_info);
	transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
	transfer_info.size  = size;
	transfer            = SDL_CreateGPUTransferBuffer(g_aeron.gpu_device, &transfer_info);
	pixels   = transfer ? (uint8_t*)SDL_MapGPUTransferBuffer(g_aeron.gpu_device, transfer, false) : NULL;
	command_buffer = pixels ? SDL_AcquireGPUCommandBuffer(g_aeron.gpu_device) : NULL;
	if (!g_aeron.xr_pointer_texture || !command_buffer) {
		Aeron_SetRenderError("could not create the pointer of the virtual screen: %s", SDL_GetError());
		if (pixels) {
			SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, transfer);
		}
		if (transfer) {
			SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
		}
		return 0;
	}
	for (int y = 0; y < AERON_XR_POINTER_HEIGHT; y++) {
		for (int x = 0; x < AERON_XR_POINTER_WIDTH; x++) {
			const char    c     = g_xr_pointer_rows[y][x];
			const uint8_t value = c == '.' ? 255 : 0;
			Aeron_WriteRgba8(pixels + 4 * (y * AERON_XR_POINTER_WIDTH + x), value, value, value,
							 c == ' ' ? 0 : 255);
		}
	}
	SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, transfer);

	SDL_zero(source);
	source.transfer_buffer = transfer;
	source.pixels_per_row  = AERON_XR_POINTER_WIDTH;
	source.rows_per_layer  = AERON_XR_POINTER_HEIGHT;
	SDL_zero(destination);
	destination.texture = g_aeron.xr_pointer_texture;
	destination.w       = AERON_XR_POINTER_WIDTH;
	destination.h       = AERON_XR_POINTER_HEIGHT;
	destination.d       = 1;
	copy_pass           = SDL_BeginGPUCopyPass(command_buffer);
	SDL_UploadToGPUTexture(copy_pass, &source, &destination, false);
	SDL_EndGPUCopyPass(copy_pass);
	SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
	if (!SDL_SubmitGPUCommandBuffer(command_buffer)) {
		Aeron_SetRenderError("could not upload the pointer of the virtual screen: %s", SDL_GetError());
		return 0;
	}
	return 1;
}

/* Creates the virtual screen: the texture that the layers are composed
 * into when the device has a VR session. It has the window's format, so
 * everything that draws into the window can draw into it. */
static int Aeron_CreateXrScreen(void) {
	const AeronStartupOptions* options = &g_aeron.xr_options;
	SDL_GPUTextureCreateInfo   info;

	SDL_zero(info);
	info.type   = SDL_GPU_TEXTURETYPE_2D;
	info.format = g_aeron.swapchain_format;
	info.usage  = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
	info.width  = (Uint32)(options->xr_screen_width > 0 ? options->xr_screen_width : AERON_XR_SCREEN_DEFAULT_WIDTH);
	info.height =
		(Uint32)(options->xr_screen_height > 0 ? options->xr_screen_height : AERON_XR_SCREEN_DEFAULT_HEIGHT);
	info.layer_count_or_depth = 1;
	info.num_levels           = 1;
	g_aeron.xr_screen_texture = SDL_CreateGPUTexture(g_aeron.gpu_device, &info);
	if (!g_aeron.xr_screen_texture) {
		Aeron_SetRenderError("could not create the virtual screen: %s", SDL_GetError());
		return 0;
	}
	SDL_SetGPUTextureName(g_aeron.gpu_device, g_aeron.xr_screen_texture, "xr virtual screen");
	g_aeron.xr_screen_format = info.format;
	g_aeron.xr_screen_width  = (int)info.width;
	g_aeron.xr_screen_height = (int)info.height;
	Aeron_UpdatePresentationPixelSize();
	return Aeron_CreateXrPointerTexture();
}

int Aeron_ShaderFp16Supported(void) {
	const char* driver = g_aeron.gpu_device ? SDL_GetGPUDeviceDriver(g_aeron.gpu_device) : NULL;

	if (!driver) {
		return 0;
	}
	return SDL_strcmp(driver, "vulkan") != 0 || g_aeron.vulkan_shader_fp16;
}

int Aeron_GpuRemovesHiddenSurfaces(void) {
	if (!g_aeron.gpu_device || SDL_strcmp(SDL_GetGPUDeviceDriver(g_aeron.gpu_device), "metal") != 0) {
		return 0;
	}
	/* Intel Macs run Metal on AMD and Intel GPUs, which don't. */
	SDL_PropertiesID props = SDL_GetGPUDeviceProperties(g_aeron.gpu_device);
	const char*      name  = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_NAME_STRING, NULL);
	return name && SDL_strncmp(name, "Apple", 5) == 0;
}

/* Logs the GPU and its driver. Vulkan also names the driver and gives
 * details, and Metal gives no driver version. */
static void Aeron_LogGpuDevice(const char* backend) {
	SDL_PropertiesID props       = SDL_GetGPUDeviceProperties(g_aeron.gpu_device);
	const char*      name        = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_NAME_STRING, NULL);
	const char*      driver_name = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, NULL);
	const char*      driver_version =
		SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, NULL);
	const char* driver_info = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, NULL);
	char        driver[256] = "";
	size_t      length      = 0;
	const char* parts[]     = { driver_name, driver_version, driver_info };

	for (size_t index = 0; index < SDL_arraysize(parts) && length < sizeof driver; ++index) {
		if (parts[index] && parts[index][0]) {
			int written = SDL_snprintf(driver + length, sizeof driver - length, "%s%s", length ? " " : "",
									   parts[index]);
			if (written < 0) {
				break;
			}
			length += (size_t)written;
		}
	}
	/* Some drivers give details on several lines. */
	for (char* end = driver; *end; ++end) {
		if (*end == '\n' || *end == '\r') {
			*end = ' ';
		}
	}
	Aeron_LogInfo("aeron", "GPU %s, driver %s (%s)", name ? name : "unknown", driver[0] ? driver : "unknown",
				  backend ? backend : "unknown");
}

int Aeron_RenderBackendInit(void) {
	const SDL_GPUShaderFormat shader_formats = Aeron_CompiledShaderFormats();

	/* Classic/frontend art targets ~2.2-power SDR displays, so decoding it
	 * with the piecewise sRGB curve for HDR composition lifts its darks.
	 * Apple's compositor presents SDR content with the piecewise curve
	 * itself, so matching it there keeps SDR and HDR output identical. */
#if defined(SDL_PLATFORM_APPLE)
	g_aeron.hdr_sdr_content_gamma = 0.0f;
#else
	g_aeron.hdr_sdr_content_gamma = 2.2f;
#endif

	g_aeron.gpu_device = Aeron_CreateGPUDeviceForXrMode(shader_formats);
	if (!g_aeron.gpu_device) {
		return 0;
	}

	/* Two frames in flight let the next frame start while the GPU still
	 * draws the last one. The swapchain image only frees at a vsync, so a
	 * finished frame never waits in a queue; latency pacing makes up for
	 * reading input earlier. */
	if (!SDL_SetGPUAllowedFramesInFlight(g_aeron.gpu_device, 2)) {
		Aeron_LogError("aeron", "SDL_SetGPUAllowedFramesInFlight failed: %s", SDL_GetError());
		Aeron_DestroyGPUDevice();
		return 0;
	}
	g_aeron.frames_in_flight = 2;

	/* SDL_QueryGPUFence gives the opposite answer on Metal before SDL 3.4.16.
	 * The library can be older than the headers the build used. */
	const char* driver = SDL_GetGPUDeviceDriver(g_aeron.gpu_device);
	g_aeron.fence_query_reliable =
		!driver || SDL_strcmp(driver, "metal") != 0 || SDL_GetVersion() >= SDL_VERSIONNUM(3, 4, 16);
	if (!g_aeron.fence_query_reliable) {
		Aeron_LogWarn("aeron", "SDL %d.%d.%d can't query GPU fences on Metal; latency pacing is off",
					  SDL_VERSIONNUM_MAJOR(SDL_GetVersion()), SDL_VERSIONNUM_MINOR(SDL_GetVersion()),
					  SDL_VERSIONNUM_MICRO(SDL_GetVersion()));
	}
	/* D3D12 rejects a block-compressed upload whose region isn't a whole
	 * number of blocks, and SDL doesn't round it up
	 * (https://github.com/libsdl-org/SDL/issues/15348). Vulkan rejects a
	 * rounded region. */
	g_aeron.upload_whole_blocks = driver && SDL_strcmp(driver, "direct3d12") == 0;
	Aeron_LogGpuDevice(driver);

	if (!SDL_ClaimWindowForGPUDevice(g_aeron.gpu_device, g_aeron.window)) {
		Aeron_LogError("aeron", "SDL_ClaimWindowForGPUDevice failed: %s", SDL_GetError());
		Aeron_DestroyGPUDevice();
		return 0;
	}

	/* Seed the HDR cache before the first swapchain so the SDR white level and
	 * headroom are valid from frame zero; events keep it current afterwards. */
	Aeron_RefreshOutputHdrProperties();

	if (!Aeron_ConfigureSwapchain(0)) {
		SDL_ReleaseWindowFromGPUDevice(g_aeron.gpu_device, g_aeron.window);
		Aeron_DestroyGPUDevice();
		return 0;
	}

	if (!Aeron_LoadBuiltinShaders()) {
		Aeron_RenderBackendShutdown();
		return 0;
	}

	if (!Aeron_CreatePixelFrameSampler() ||
		!Aeron_PipelineForTarget(g_aeron.swapchain_format, AERON_LAYER_BLEND_OPAQUE) ||
		!Aeron_PipelineForTarget(g_aeron.swapchain_format, AERON_LAYER_BLEND_ALPHA)) {
		Aeron_RenderBackendShutdown();
		return 0;
	}
	if (Aeron_XrEnabled() && !Aeron_CreateXrScreen()) {
		Aeron_LogError("aeron.xr", "%s", Aeron_RenderLastError());
		Aeron_RenderBackendShutdown();
		return 0;
	}

	return 1;
}

void Aeron_AddRenderShutdownHook(void (*hook)(void)) {
	for (int i = 0; i < g_aeron.render_shutdown_hook_count; ++i) {
		if (g_aeron.render_shutdown_hooks[i] == hook) {
			return;
		}
	}
	if (g_aeron.render_shutdown_hook_count == AERON_MAX_RENDER_SHUTDOWN_HOOKS) {
		Aeron_LogError("aeron", "Too many render shutdown hooks");
		return;
	}
	g_aeron.render_shutdown_hooks[g_aeron.render_shutdown_hook_count++] = hook;
}

/* Adds a new texture to the list of textures that are not destroyed yet. */
static void Aeron_TrackLiveTexture(AeronTexture* texture, const char* debug_name) {
	SDL_strlcpy(texture->debug_name, debug_name ? debug_name : "", sizeof texture->debug_name);
	SDL_LockSpinlock(&g_aeron.live_textures_lock);
	texture->live_prev = NULL;
	texture->live_next = g_aeron.live_textures;
	if (g_aeron.live_textures) {
		g_aeron.live_textures->live_prev = texture;
	}
	g_aeron.live_textures = texture;
	SDL_UnlockSpinlock(&g_aeron.live_textures_lock);
}

static void Aeron_UntrackLiveTexture(AeronTexture* texture) {
	SDL_LockSpinlock(&g_aeron.live_textures_lock);
	if (texture->live_prev) {
		texture->live_prev->live_next = texture->live_next;
	} else if (g_aeron.live_textures == texture) {
		g_aeron.live_textures = texture->live_next;
	}
	if (texture->live_next) {
		texture->live_next->live_prev = texture->live_prev;
	}
	texture->live_prev = NULL;
	texture->live_next = NULL;
	SDL_UnlockSpinlock(&g_aeron.live_textures_lock);
}

/* Logs the textures that the application did not destroy. The GPU device
 * frees their memory, but Vulkan's validation reports each of them without
 * a name once SDL has moved or cycled the texture. */
static void Aeron_LogLiveTextures(void) {
	int count = 0;

	for (const AeronTexture* texture = g_aeron.live_textures; texture; texture = texture->live_next) {
		++count;
	}
	if (!count) {
		return;
	}
	Aeron_LogWarn("aeron", "%d texture(s) were not destroyed before shutdown:", count);
	for (const AeronTexture* texture = g_aeron.live_textures; texture; texture = texture->live_next) {
		Aeron_LogWarn("aeron", "  '%s' %dx%d, %d mip(s), format %d, usage 0x%x",
					  texture->debug_name[0] ? texture->debug_name : "(no name)", texture->width,
					  texture->height, texture->mip_count, (int)texture->format, texture->usage);
	}
}

void Aeron_RenderBackendShutdown(void) {
	if (g_aeron.gpu_device) {
		for (int i = 0; i < g_aeron.render_shutdown_hook_count; ++i) {
			g_aeron.render_shutdown_hooks[i]();
		}
		g_aeron.render_shutdown_hook_count = 0;
		Aeron_LogLiveTextures();
		Aeron_ReleaseSharedFence(g_aeron.pacing_fence);
		g_aeron.pacing_fence = NULL;
		Aeron_ReleaseXrFrameFences();
		Aeron_ReleaseRetiredFences(1);
		Aeron_ReleasePixelLayerUploads();
		Aeron_ReleaseUploadChunkPool();

		for (int i = 0; i < g_aeron.fullscreen_pipeline_count; ++i) {
			if (g_aeron.fullscreen_pipelines[i].pipeline) {
				SDL_ReleaseGPUGraphicsPipeline(g_aeron.gpu_device, g_aeron.fullscreen_pipelines[i].pipeline);
				g_aeron.fullscreen_pipelines[i].pipeline = NULL;
			}
		}
		SDL_zeroa(g_aeron.fullscreen_pipelines);
		g_aeron.fullscreen_pipeline_count = 0;

		if (g_aeron.xr_screen_texture) {
			SDL_ReleaseGPUTexture(g_aeron.gpu_device, g_aeron.xr_screen_texture);
			g_aeron.xr_screen_texture = NULL;
		}
		Aeron_ReleaseXrComposite();
		if (g_aeron.xr_pointer_texture) {
			SDL_ReleaseGPUTexture(g_aeron.gpu_device, g_aeron.xr_pointer_texture);
			g_aeron.xr_pointer_texture = NULL;
		}
		if (g_aeron.pixel_frame_sampler) {
			SDL_ReleaseGPUSampler(g_aeron.gpu_device, g_aeron.pixel_frame_sampler);
			g_aeron.pixel_frame_sampler = NULL;
		}
		if (g_aeron.pixel_frame_nearest_sampler) {
			SDL_ReleaseGPUSampler(g_aeron.gpu_device, g_aeron.pixel_frame_nearest_sampler);
			g_aeron.pixel_frame_nearest_sampler = NULL;
		}

		if (g_aeron.fullscreen_fragment_shader) {
			SDL_ReleaseGPUShader(g_aeron.gpu_device, g_aeron.fullscreen_fragment_shader);
			g_aeron.fullscreen_fragment_shader = NULL;
		}

		if (g_aeron.fullscreen_vertex_shader) {
			SDL_ReleaseGPUShader(g_aeron.gpu_device, g_aeron.fullscreen_vertex_shader);
			g_aeron.fullscreen_vertex_shader = NULL;
		}

		if (g_aeron.window) {
			SDL_ReleaseWindowFromGPUDevice(g_aeron.gpu_device, g_aeron.window);
		}

		Aeron_DestroyGPUDevice();
	}
}

static int Aeron_PresentFrame(void);

int Aeron_Present(void) {
	const uint64_t presented_before = g_aeron.presented_frames;
	const int      xr_frame         = Aeron_XrSessionRunning();
	int            ok               = Aeron_PresentFrame();

	/* The headset's frame ends whatever happened to the window's frame. */
	if (xr_frame) {
		if (!AeronXr_EndFrame()) {
			ok = 0;
		}
		/* Count the frame when the window didn't. */
		if (g_aeron.presented_frames == presented_before) {
			g_aeron.presented_frames++;
		}
	}
	return ok;
}

/* Where a pass of Aeron_Present draws: the window, the virtual screen or
 * the headset's image of the virtual screen. */
typedef struct AeronComposeTarget {
	SDL_GPUTexture*      texture;
	SDL_GPUTextureFormat format;
	int                  width;
	int                  height;
	/* The part of the target that shows the logical frame. */
	SDL_Rect   content_rect;
	float      output_rgb_scale;
	float      sdr_decode_gamma;
	SDL_FColor clear_color;
} AeronComposeTarget;

/* An open render pass on a compose target, with the Aeron objects that a
 * layer callback draws through. */
typedef struct AeronComposePass {
	AeronComposeTarget    target;
	SDL_GPUCommandBuffer* command_buffer;
	SDL_GPURenderPass*    render_pass;
	AeronCommandBuffer    borrowed_command_buffer;
	AeronRenderPass       borrowed_render_pass;
	AeronRenderTarget     borrowed_render_target;
} AeronComposePass;

/* Begins a pass that clears the target. */
static int Aeron_BeginComposePass(AeronComposePass* pass, SDL_GPUCommandBuffer* command_buffer,
								  const AeronComposeTarget* target, const char* label) {
	SDL_GPUColorTargetInfo color_target;

	SDL_zerop(pass);
	pass->target         = *target;
	pass->command_buffer = command_buffer;

	SDL_zero(color_target);
	color_target.texture     = target->texture;
	color_target.clear_color = target->clear_color;
	color_target.load_op     = SDL_GPU_LOADOP_CLEAR;
	color_target.store_op    = SDL_GPU_STOREOP_STORE;
	/* Render targets are never cycled. SDL's cycling gives a texture a new copy when the GPU may still be using it, so
	 * the next frame can write it before the last frame's reads are done. Without it, the passes still run in order on
	 * SDL's one queue, and its Metal, Vulkan and Direct3D 12 backends put a barrier before each write. Measured on an
	 * XWA flight frame (M4 Pro, 3108 x 1748, 4x MSAA): cycling every render target kept 700 MB of copies (the MSAA
	 * targets 254 MB, the shadow atlases 193 MB) and saved under 0.02 ms of the 5.7 ms frame. Compute passes can still
	 * ask for it per texture: the fog volumes do (fog.c). */
	color_target.cycle = false;

	AeronGpuDebug_Push(command_buffer, label);
	SDL_ClearError();
	pass->render_pass = SDL_BeginGPURenderPass(command_buffer, &color_target, 1, NULL);
	if (!pass->render_pass) {
		const char* error = SDL_GetError();
		Aeron_SetRenderError("SDL_BeginGPURenderPass failed for presentation: %s",
							 error && error[0] ? error : "<no SDL error provided>");
		AeronGpuDebug_Pop(command_buffer);
		return 0;
	}

	pass->borrowed_command_buffer.command_buffer     = command_buffer;
	pass->borrowed_command_buffer.render_pass_active = 1;
	pass->borrowed_render_pass.command_buffer        = command_buffer;
	pass->borrowed_render_pass.render_pass           = pass->render_pass;
	pass->borrowed_render_pass.owner                 = &pass->borrowed_command_buffer;
	pass->borrowed_render_pass.output_rgb_scale      = target->output_rgb_scale;
	pass->borrowed_render_pass.width                 = target->width;
	pass->borrowed_render_pass.height                = target->height;
	pass->borrowed_render_target.color.texture       = target->texture;
	pass->borrowed_render_target.color.width         = target->width;
	pass->borrowed_render_target.color.height        = target->height;
	pass->borrowed_render_target.color.mip_count     = 1;
	pass->borrowed_render_target.color.format        = Aeron_FromSdlTextureFormat(target->format);
	pass->borrowed_render_target.color.usage         = AERON_TEXTURE_USAGE_COLOR_TARGET;
	return 1;
}

static void Aeron_EndComposePass(AeronComposePass* pass) {
	SDL_EndGPURenderPass(pass->render_pass);
	AeronGpuDebug_Pop(pass->command_buffer);
	pass->render_pass = NULL;
}

/* Runs an application callback that draws into the whole target. Returns 0
 * when the callback failed. */
static int Aeron_RunComposeCallback(AeronComposePass* pass, const AeronSwapchainRenderLayerDesc* direct) {
	const AeronComposeTarget* target = &pass->target;
	/* Earlier texture layers leave their projected rect as the pass viewport
	 * and scissor (a pillarboxed or cursor-sized rect). The callback gets a
	 * clean pass on the full target. */
	const SDL_GPUViewport full_viewport = {
		0.0f, 0.0f, (float)target->width, (float)target->height, 0.0f, 1.0f
	};
	const SDL_Rect full_scissor = { 0, 0, target->width, target->height };

	SDL_SetGPUViewport(pass->render_pass, &full_viewport);
	SDL_SetGPUScissor(pass->render_pass, &full_scissor);
	if (direct->debug_label) {
		AeronGpuDebug_Push(pass->command_buffer, direct->debug_label);
	}
	direct->callback(&pass->borrowed_command_buffer, &pass->borrowed_render_pass,
					 &pass->borrowed_render_target, target->width, target->height, direct->userdata);
	if (direct->debug_label) {
		AeronGpuDebug_Pop(pass->command_buffer);
	}
	if (pass->borrowed_command_buffer.failed) {
		if (pass->borrowed_command_buffer.failure_message[0]) {
			Aeron_SetRenderError("%s", pass->borrowed_command_buffer.failure_message);
		}
		return 0;
	}
	return 1;
}

/* Draws the submitted layers, in order, into the target of an open pass:
 * the window, or with VR the virtual screen. */
static int Aeron_ComposeLayers(AeronComposePass* pass) {
	const AeronComposeTarget* target         = &pass->target;
	SDL_GPUCommandBuffer*     command_buffer = pass->command_buffer;
	SDL_GPURenderPass*        render_pass    = pass->render_pass;
	const SDL_Rect*           content_rect   = &target->content_rect;
	int                       i;

	for (i = 0; i < g_aeron.render_layer_count; ++i) {
		AeronRenderLayer* layer = &g_aeron.render_layers[i];
		SDL_Rect          dst_rect;
		SDL_Rect          scissor_rect;
		const SDL_Rect*   scissor;

		if (layer->kind == AERON_RENDER_LAYER_PIXEL) {
			AeronPixelLayerUpload* upload = &g_aeron.pixel_layer_uploads[layer->pixel_upload_index];
			AeronGpuDebug_Marker(command_buffer, "Pixel layer");

			Aeron_ProjectLogicalRect(content_rect, &layer->u.pixel.logical_rect, &dst_rect);
			scissor = NULL;
			if (layer->u.pixel.scissor.width > 0 && layer->u.pixel.scissor.height > 0) {
				Aeron_ProjectLogicalRect(content_rect, &layer->u.pixel.scissor, &scissor_rect);
				scissor = &scissor_rect;
			}
			if (!Aeron_DrawTexture(
					command_buffer, render_pass, upload->texture, Aeron_PixelSampler(layer->u.pixel.sampling),
					target->format, target->width, target->height,
					Aeron_IsSrgbSdlTextureFormat(upload->texture_format),
					layer->u.pixel.preserve_encoded_values ? AERON_COLOR_SPACE_LINEAR_SRGB
														   : layer->u.pixel.frame.color_space,
					layer->u.pixel.sampling == AERON_PIXEL_SAMPLING_SHARP_BILINEAR, target->output_rgb_scale,
					target->sdr_decode_gamma, &dst_rect, layer->u.pixel.blend_mode,
					layer->u.pixel.tint_enabled ? layer->u.pixel.tint_rgba : NULL, NULL, scissor)) {
				Aeron_SetRenderError("Failed to record pixel layer %d for presentation", i);
				return 0;
			}
		} else if (layer->kind == AERON_RENDER_LAYER_TEXTURE) {
			AeronGpuDebug_Marker(command_buffer, "Texture layer");
			Aeron_ProjectLogicalRect(content_rect, &layer->u.texture.logical_rect, &dst_rect);
			scissor = NULL;
			if (layer->u.texture.scissor.width > 0 && layer->u.texture.scissor.height > 0) {
				Aeron_ProjectLogicalRect(content_rect, &layer->u.texture.scissor, &scissor_rect);
				scissor = &scissor_rect;
			}
			if (!Aeron_DrawTexture(command_buffer, render_pass, layer->u.texture.texture->texture,
								   g_aeron.pixel_frame_sampler, target->format, target->width, target->height,
								   Aeron_TextureFormatIsSrgb(layer->u.texture.texture->format),
								   layer->u.texture.color_space, 1, target->output_rgb_scale,
								   target->sdr_decode_gamma, &dst_rect, layer->u.texture.blend_mode,
								   layer->u.texture.tint_enabled ? layer->u.texture.tint_rgba : NULL,
								   layer->u.texture.tint_enabled ? layer->u.texture.bias_rgba : NULL,
								   scissor)) {
				Aeron_SetRenderError("Failed to record texture layer %d for presentation", i);
				return 0;
			}
		} else if (layer->kind == AERON_RENDER_LAYER_SWAPCHAIN_RENDER) {
			const AeronSwapchainRenderLayerDesc* direct = &layer->u.swapchain_render;
			const int full_target = content_rect->x == 0 && content_rect->y == 0 &&
									content_rect->w == target->width && content_rect->h == target->height;
			if (!direct->callback) {
				continue;
			}
			if (!full_target || direct->required_width != target->width ||
				direct->required_height != target->height) {
				Aeron_LogWarn("aeron", "skipping direct swapchain layer: required %dx%d, acquired %dx%d",
							  direct->required_width, direct->required_height, target->width,
							  target->height);
				continue;
			}
			if (!Aeron_RunComposeCallback(pass, direct)) {
				return 0;
			}
		}
	}
	return 1;
}

/* Draws the virtual screen into `rect` of an open pass. The screen's
 * colours are premultiplied by alpha, and its empty parts are transparent
 * when the eye images show behind it. */
static int Aeron_DrawXrScreen(AeronComposePass* pass, const SDL_Rect* rect) {
	const AeronComposeTarget* target = &pass->target;
	/* Both textures normally have an sRGB format, and the values pass
	 * through. A screen that holds sRGB values in a plain format is decoded
	 * for an sRGB target. */
	const int screen_srgb = Aeron_IsSrgbSdlTextureFormat(g_aeron.xr_screen_format);
	const int target_srgb = Aeron_IsSrgbSdlTextureFormat(target->format);
	const AeronColorSpace color_space =
		!screen_srgb && target_srgb ? AERON_COLOR_SPACE_SRGB : AERON_COLOR_SPACE_LINEAR_SRGB;

	AeronGpuDebug_Marker(pass->command_buffer, "Virtual screen");
	return Aeron_DrawTexture(pass->command_buffer, pass->render_pass, g_aeron.xr_screen_texture,
							 g_aeron.pixel_frame_sampler, target->format, target->width, target->height,
							 screen_srgb, color_space, 0, 1.0f, 0.0f, rect, AERON_LAYER_BLEND_PREMULTIPLIED,
							 NULL, NULL, NULL);
}

/* ---- The screen and the panel drawn into the eye images -------------
 *
 * On a runtime that draws flat layers over the eye images whatever their
 * order (AeronXr_CompositeWanted), the headset's picture of the virtual
 * screen is drawn into a texture of Aeron's own and not into the screen's
 * swapchain image. That texture and the panel's are then drawn into each
 * eye image as rectangles in 3D, under what the application drew there: the
 * blend adds the new colour where the image is still transparent. */

static SDL_GPUShader*           s_xr_quad_vertex_shader;
static SDL_GPUShader*           s_xr_quad_fragment_shader;
static SDL_GPUGraphicsPipeline* s_xr_quad_pipeline;
static SDL_GPUTextureFormat     s_xr_quad_format;
static SDL_GPUTexture*          s_xr_composite_screen;
static SDL_GPUTextureFormat     s_xr_composite_format;
static int                      s_xr_composite_width, s_xr_composite_height;

static void Aeron_ReleaseXrComposite(void) {
	if (s_xr_quad_pipeline)
		SDL_ReleaseGPUGraphicsPipeline(g_aeron.gpu_device, s_xr_quad_pipeline);
	if (s_xr_quad_vertex_shader)
		SDL_ReleaseGPUShader(g_aeron.gpu_device, s_xr_quad_vertex_shader);
	if (s_xr_quad_fragment_shader)
		SDL_ReleaseGPUShader(g_aeron.gpu_device, s_xr_quad_fragment_shader);
	if (s_xr_composite_screen)
		SDL_ReleaseGPUTexture(g_aeron.gpu_device, s_xr_composite_screen);
	s_xr_quad_pipeline        = NULL;
	s_xr_quad_vertex_shader   = NULL;
	s_xr_quad_fragment_shader = NULL;
	s_xr_composite_screen     = NULL;
}

/* The texture that stands for the screen's swapchain image, with its size
 * and format. NULL when it can't be created. */
static SDL_GPUTexture* Aeron_XrCompositeScreen(SDL_GPUTextureFormat* format, int* width, int* height) {
	if (!AeronXr_ScreenImageInfo(format, width, height))
		return NULL;
	if (s_xr_composite_screen && (s_xr_composite_format != *format || s_xr_composite_width != *width ||
								  s_xr_composite_height != *height)) {
		SDL_ReleaseGPUTexture(g_aeron.gpu_device, s_xr_composite_screen);
		s_xr_composite_screen = NULL;
	}
	if (!s_xr_composite_screen) {
		SDL_GPUTextureCreateInfo info;
		SDL_zero(info);
		info.type                 = SDL_GPU_TEXTURETYPE_2D;
		info.format               = *format;
		info.usage                = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
		info.width                = (Uint32)*width;
		info.height               = (Uint32)*height;
		info.layer_count_or_depth = 1;
		info.num_levels           = 1;
		s_xr_composite_screen     = SDL_CreateGPUTexture(g_aeron.gpu_device, &info);
		if (!s_xr_composite_screen) {
			Aeron_SetRenderError("SDL_CreateGPUTexture failed for the headset's screen picture: %s",
								 SDL_GetError());
			return NULL;
		}
		SDL_SetGPUTextureName(g_aeron.gpu_device, s_xr_composite_screen, "xr screen for the eye images");
		s_xr_composite_format = *format;
		s_xr_composite_width  = *width;
		s_xr_composite_height = *height;
	}
	return s_xr_composite_screen;
}

static SDL_GPUGraphicsPipeline* Aeron_XrQuadPipeline(SDL_GPUTextureFormat format) {
	if (s_xr_quad_pipeline && s_xr_quad_format == format)
		return s_xr_quad_pipeline;
	if (s_xr_quad_pipeline) {
		SDL_ReleaseGPUGraphicsPipeline(g_aeron.gpu_device, s_xr_quad_pipeline);
		s_xr_quad_pipeline = NULL;
	}
	const AeronShaderFormatInfo* format_info = Aeron_SelectShaderFormat();
	if (!s_xr_quad_vertex_shader)
		s_xr_quad_vertex_shader =
			Aeron_LoadShader("xr_quad.vert", SDL_GPU_SHADERSTAGE_VERTEX, format_info, 0, 1, 0, 0);
	if (!s_xr_quad_fragment_shader)
		s_xr_quad_fragment_shader =
			Aeron_LoadShader("xr_quad.frag", SDL_GPU_SHADERSTAGE_FRAGMENT, format_info, 1, 0, 0, 0);
	if (!s_xr_quad_vertex_shader || !s_xr_quad_fragment_shader)
		return NULL;

	SDL_GPUColorTargetDescription     color_target;
	SDL_GPUGraphicsPipelineCreateInfo pipeline_info;
	SDL_zero(color_target);
	color_target.format = format;
	/* "Under": what is already in the image stays in front. Both colours
	 * are premultiplied by alpha. */
	color_target.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
	color_target.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
	color_target.blend_state.color_blend_op        = SDL_GPU_BLENDOP_ADD;
	color_target.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
	color_target.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
	color_target.blend_state.alpha_blend_op        = SDL_GPU_BLENDOP_ADD;
	color_target.blend_state.enable_blend          = true;
	SDL_zero(pipeline_info);
	pipeline_info.vertex_shader                         = s_xr_quad_vertex_shader;
	pipeline_info.fragment_shader                       = s_xr_quad_fragment_shader;
	pipeline_info.primitive_type                        = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP;
	pipeline_info.rasterizer_state.fill_mode            = SDL_GPU_FILLMODE_FILL;
	pipeline_info.rasterizer_state.cull_mode            = SDL_GPU_CULLMODE_NONE;
	pipeline_info.rasterizer_state.front_face           = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
	pipeline_info.rasterizer_state.enable_depth_clip    = true;
	pipeline_info.multisample_state.sample_count        = SDL_GPU_SAMPLECOUNT_1;
	pipeline_info.target_info.color_target_descriptions = &color_target;
	pipeline_info.target_info.num_color_targets         = 1;
	s_xr_quad_pipeline = SDL_CreateGPUGraphicsPipeline(g_aeron.gpu_device, &pipeline_info);
	if (!s_xr_quad_pipeline) {
		Aeron_SetRenderError("SDL_CreateGPUGraphicsPipeline failed for the eye image rectangles: %s",
							 SDL_GetError());
		return NULL;
	}
	s_xr_quad_format = format;
	return s_xr_quad_pipeline;
}

/* A point of the rig's space in an eye's clip space. */
static void Aeron_XrClipPoint(const AeronXrCompositeView* view, const float point[3], float out[4]) {
	const float d[3] = { point[0] - view->position[0], point[1] - view->position[1],
						 point[2] - view->position[2] };
	/* Into the eye's space: the inverse of its rotation. */
	const float q[4] = { -view->orientation[0], -view->orientation[1], -view->orientation[2],
						 view->orientation[3] };
	const float tx   = q[1] * d[2] - q[2] * d[1] + q[3] * d[0];
	const float ty   = q[2] * d[0] - q[0] * d[2] + q[3] * d[1];
	const float tz   = q[0] * d[1] - q[1] * d[0] + q[3] * d[2];
	const float ex   = d[0] + 2.0f * (q[1] * tz - q[2] * ty);
	const float ey   = d[1] + 2.0f * (q[2] * tx - q[0] * tz);
	const float ez   = d[2] + 2.0f * (q[0] * ty - q[1] * tx);
	/* The eye looks along -Z. */
	const float w = -ez;
	out[0]        = (2.0f * ex - (view->tan_right + view->tan_left) * w) / (view->tan_right - view->tan_left);
	out[1]        = (2.0f * ey - (view->tan_up + view->tan_down) * w) / (view->tan_up - view->tan_down);
	out[2]        = 0.5f * w;
	out[3]        = w;
}

/* Draws the panel, then the screen, into both eye images, under what they
 * hold. `screen` is the screen's picture, or NULL when it isn't shown. */
static int Aeron_XrCompositeUnder(SDL_GPUCommandBuffer* command_buffer, SDL_GPUTexture* screen) {
	for (int eye = 0; eye < 2; eye++) {
		AeronXrCompositeView view;
		if (!AeronXr_CompositeView(eye, &view))
			return 0;
		SDL_GPUGraphicsPipeline* pipeline = Aeron_XrQuadPipeline(view.format);
		if (!pipeline)
			return 0;
		SDL_GPUColorTargetInfo color_target;
		SDL_zero(color_target);
		color_target.texture  = view.texture;
		color_target.load_op  = SDL_GPU_LOADOP_LOAD;
		color_target.store_op = SDL_GPU_STOREOP_STORE;
		AeronGpuDebug_Push(command_buffer, "Screen and panel in an eye image");
		SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(command_buffer, &color_target, 1, NULL);
		if (!pass) {
			Aeron_SetRenderError("SDL_BeginGPURenderPass failed for an eye image: %s", SDL_GetError());
			AeronGpuDebug_Pop(command_buffer);
			return 0;
		}
		SDL_BindGPUGraphicsPipeline(pass, pipeline);
		/* The nearest surface first: the panel is in front of the screen. */
		for (int which = 0; which < 2; which++) {
			float           center[3], right[3], up[3], corners[4][4];
			SDL_GPUTexture* texture = NULL;
			if (!AeronXr_CompositeSurface(which, center, right, up, &texture))
				continue;
			if (which == 1)
				texture = screen;
			if (!texture)
				continue;
			/* Top left, top right, bottom left, bottom right. */
			for (int corner = 0; corner < 4; corner++) {
				const float sx       = (corner & 1) ? 1.0f : -1.0f;
				const float sy       = (corner & 2) ? -1.0f : 1.0f;
				const float point[3] = { center[0] + sx * right[0] + sy * up[0],
										 center[1] + sx * right[1] + sy * up[1],
										 center[2] + sx * right[2] + sy * up[2] };
				Aeron_XrClipPoint(&view, point, corners[corner]);
			}
			SDL_GPUTextureSamplerBinding binding;
			binding.texture = texture;
			binding.sampler = g_aeron.pixel_frame_sampler;
			SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
			SDL_PushGPUVertexUniformData(command_buffer, 0, corners, sizeof corners);
			SDL_DrawGPUPrimitives(pass, 4, 1, 0, 0);
		}
		SDL_EndGPURenderPass(pass);
		AeronGpuDebug_Pop(command_buffer);
	}
	return 1;
}

/* Draws the pointer on the headset's image of the virtual screen. The
 * window shows the system's pointer, which the headset doesn't show. */
static void Aeron_DrawXrPointer(AeronComposePass* pass) {
	const AeronComposeTarget* target = &pass->target;
	const AeronInputSnapshot* input  = &g_aeron.input;
	SDL_Rect                  rect;
	int                       scale;

	if (!g_aeron.xr_pointer_texture || g_aeron.relative_mouse_enabled || !SDL_CursorVisible() ||
		!input->has_focus || !input->mouse.inside_content || g_aeron.logical_width <= 0 ||
		g_aeron.logical_height <= 0) {
		return;
	}
	scale  = SDL_max(1, (target->height + 270) / 540);
	rect.x = (int)(((int64_t)input->mouse.x * target->width) / g_aeron.logical_width);
	rect.y = (int)(((int64_t)input->mouse.y * target->height) / g_aeron.logical_height);
	rect.w = AERON_XR_POINTER_WIDTH * scale;
	rect.h = AERON_XR_POINTER_HEIGHT * scale;
	AeronGpuDebug_Marker(pass->command_buffer, "Pointer");
	Aeron_DrawTexture(pass->command_buffer, pass->render_pass, g_aeron.xr_pointer_texture,
					  g_aeron.pixel_frame_sampler, target->format, target->width, target->height, 0,
					  Aeron_IsSrgbSdlTextureFormat(target->format) ? AERON_COLOR_SPACE_SRGB
																   : AERON_COLOR_SPACE_LINEAR_SRGB,
					  0, 1.0f, 0.0f, &rect, AERON_LAYER_BLEND_ALPHA, NULL, NULL, NULL);
}

/* Composes the frame's layers and presents them.
 *
 * Without VR, the layers go into the window.
 *
 * With VR, the layers go into the virtual screen. The headset shows the
 * screen as a flat surface, over the eye images when the application
 * submitted them. The window shows the eye mirror, when the application
 * submitted one, and a copy of the virtual screen. The debug overlay is
 * drawn in the window only. */
static int Aeron_PresentFrame(void) {
	const int             xr_running = Aeron_XrSessionRunning();
	const int             xr_screen  = g_aeron.xr_screen_texture != NULL;
	const int             has_layers = g_aeron.render_layer_count > 0;
	const int             xr_views   = xr_running && AeronXr_ViewsSubmitted();
	const int             xr_mirror  = xr_running && g_aeron.xr_mirror_submitted;
	SDL_GPUCommandBuffer* command_buffer;
	SDL_GPUTexture*       swapchain_texture = NULL;
	Uint32                swapchain_width   = 0;
	Uint32                swapchain_height  = 0;
	AeronComposeTarget    target;
	AeronComposePass      pass;
	uint64_t              acquire_wait_us = 0;
	int                   gpu_done        = 1;
	int                   draw_window;
	int                   draw_headset_screen;
	int                   image_acquired = 0;
	int                   present_ok     = 1;
	int                   i;

	if (!g_aeron.initialized || !g_aeron.gpu_device) {
		Aeron_SetRenderError("Aeron_Present called without an initialized GPU device");
		return 0;
	}

	/* The virtual screen keeps its picture on a frame without layers, such
	 * as a paused frame. It becomes empty when the frame has eye images and
	 * no layer: the application then only shows the 3D views. */
	if (xr_screen) {
		if (has_layers) {
			g_aeron.xr_screen_has_content = 1;
			g_aeron.xr_screen_transparent = xr_views;
		} else if (xr_views) {
			g_aeron.xr_screen_has_content = 0;
		}
	}
	draw_headset_screen = xr_running && xr_screen && g_aeron.xr_screen_has_content;
	AeronXr_SetScreenLayer(draw_headset_screen, g_aeron.xr_screen_transparent);

	/* Nothing was submitted this host frame: keep the previously presented
	 * swapchain image on screen instead of acquiring and clearing a fresh one.
	 * This is the keep-last-frame-alive path for ticks that composed no new frame
	 * (app paused / unfocused, quit tick), which the shim present model relies on
	 * in place of a port-side per-tick re-submit. A visible debug overlay still
	 * forces a present so its windows keep rendering over an idle frame. */
	draw_window =
		!g_aeron.window_draw_disabled && (has_layers || Aeron_DebugUiVisible() || xr_views || xr_mirror);
	/* In VR the window draws no more frames than its display shows. */
	if (draw_window && xr_running && !Aeron_XrWindowFrameDue()) {
		draw_window = 0;
	}
	if (!has_layers && !draw_window && !draw_headset_screen) {
		return 1;
	}

	/* Build the debug overlay's ImGui frame (menu bar + registered tool
	 * windows). Must precede the command-buffer work below: the draw-data
	 * upload runs a copy pass before the swapchain render pass opens. */
	if (draw_window) {
		Aeron_DebugUiBuildFrame();
	}

	SDL_ClearError();
	command_buffer = SDL_AcquireGPUCommandBuffer(g_aeron.gpu_device);
	if (!command_buffer) {
		const char* error = SDL_GetError();
		Aeron_SetRenderError("SDL_AcquireGPUCommandBuffer failed for presentation: %s",
							 error && error[0] ? error : "<no SDL error provided>");
		return 0;
	}
	AeronGpuDebug_Push(command_buffer, "Aeron frame");

	for (i = 0; i < g_aeron.render_layer_count; ++i) {
		AeronRenderLayer* layer = &g_aeron.render_layers[i];

		if (layer->kind != AERON_RENDER_LAYER_PIXEL) {
			continue;
		}

		if (layer->pixel_upload_index < 0 || layer->pixel_upload_index >= AERON_MAX_PIXEL_LAYER_UPLOADS ||
			!Aeron_UploadPixelLayer(command_buffer, &g_aeron.pixel_layer_uploads[layer->pixel_upload_index],
									&layer->u.pixel)) {
			Aeron_SetRenderError("Failed to upload pixel layer %d for presentation", i);
			AeronGpuDebug_Pop(command_buffer);
			SDL_CancelGPUCommandBuffer(command_buffer);
			return 0;
		}
	}

	if (draw_window) {
		Aeron_DebugUiPrepareRender(command_buffer);
	}

	/* With VR, the layers go into the virtual screen. */
	if (xr_screen && has_layers) {
		SDL_zero(target);
		target.texture          = g_aeron.xr_screen_texture;
		target.format           = g_aeron.xr_screen_format;
		target.width            = g_aeron.xr_screen_width;
		target.height           = g_aeron.xr_screen_height;
		target.content_rect     = (SDL_Rect) { 0, 0, target.width, target.height };
		target.output_rgb_scale = 1.0f;
		if (!g_aeron.xr_screen_transparent) {
			target.clear_color = (SDL_FColor) { g_aeron.clear_color_rgba[0], g_aeron.clear_color_rgba[1],
												g_aeron.clear_color_rgba[2], 1.0f };
		}
		if (!Aeron_BeginComposePass(&pass, command_buffer, &target, "Virtual screen composition")) {
			present_ok = 0;
		} else {
			present_ok = Aeron_ComposeLayers(&pass);
			Aeron_EndComposePass(&pass);
		}
	}

	/* The headset's copy of the virtual screen, with the pointer. */
	const int       xr_composite        = xr_running && AeronXr_CompositeWanted();
	SDL_GPUTexture* xr_composite_screen = NULL;
	if (present_ok && draw_headset_screen) {
		SDL_zero(target);
		/* With the screen drawn into the eye images, its picture goes into a
		 * texture of Aeron's and not into the screen's own layer. */
		target.texture = xr_composite
							 ? Aeron_XrCompositeScreen(&target.format, &target.width, &target.height)
							 : AeronXr_AcquireScreenImage(&target.format, &target.width, &target.height);
		if (target.texture) {
			xr_composite_screen     = xr_composite ? target.texture : NULL;
			image_acquired          = 1;
			target.content_rect     = (SDL_Rect) { 0, 0, target.width, target.height };
			target.output_rgb_scale = 1.0f;
			if (!Aeron_BeginComposePass(&pass, command_buffer, &target, "Headset screen")) {
				present_ok = 0;
			} else {
				if (!Aeron_DrawXrScreen(&pass, &target.content_rect)) {
					Aeron_SetRenderError("Failed to draw the virtual screen for the headset");
					present_ok = 0;
				}
				Aeron_DrawXrPointer(&pass);
				Aeron_EndComposePass(&pass);
			}
		}
	}

	if (present_ok && xr_composite) {
		if (Aeron_XrCompositeUnder(command_buffer, xr_composite_screen))
			AeronXr_SetComposited();
	} else if (present_ok && xr_running) {
		AeronXr_PresentPanel(command_buffer);
	}

	if (present_ok && draw_window) {
		SDL_ClearError();
		const uint64_t acquire_start_us = Aeron_NowUs();
		/* In VR the window must not hold the headset's frame back: it takes an
		 * image when one is free and skips this frame otherwise. */
		const int acquired =
			xr_running ? SDL_AcquireGPUSwapchainTexture(command_buffer, g_aeron.window, &swapchain_texture,
														&swapchain_width, &swapchain_height)
					   : SDL_WaitAndAcquireGPUSwapchainTexture(command_buffer, g_aeron.window, &swapchain_texture,
															   &swapchain_width, &swapchain_height);
		acquire_wait_us = Aeron_NowUs() - acquire_start_us;
		/* Whether the work submitted since the last present was done when the
		 * image arrived, which is close to the vsync. */
		gpu_done = !g_aeron.pacing_fence || SDL_QueryGPUFence(g_aeron.gpu_device, g_aeron.pacing_fence->fence);
		Aeron_ReleaseSharedFence(g_aeron.pacing_fence);
		g_aeron.pacing_fence = NULL;
		if (!acquired) {
			const char* error = SDL_GetError();
			Aeron_SetRenderError("acquiring the window's swapchain image failed: %s",
								 error && error[0] ? error : "<no SDL error provided>");
			swapchain_texture = NULL;
			present_ok        = 0;
		}
	}

	if (present_ok && swapchain_texture) {
		const float output_rgb_scale = Aeron_OutputSdrWhiteLevel();

		image_acquired = 1;
		SDL_zero(target);
		target.texture = swapchain_texture;
		target.format  = g_aeron.swapchain_format;
		target.width   = (int)swapchain_width;
		target.height  = (int)swapchain_height;
		Aeron_ComputePresentationRect(target.width, target.height, &target.content_rect);
		target.output_rgb_scale = output_rgb_scale;
		target.sdr_decode_gamma = Aeron_OutputSdrDecodeGamma();
		target.clear_color =
			(SDL_FColor) { g_aeron.clear_color_rgba[0] * output_rgb_scale,
						   g_aeron.clear_color_rgba[1] * output_rgb_scale,
						   g_aeron.clear_color_rgba[2] * output_rgb_scale, g_aeron.clear_color_rgba[3] };
		if (!Aeron_BeginComposePass(&pass, command_buffer, &target, "Swapchain composition")) {
			present_ok = 0;
		} else {
			if (!xr_screen) {
				present_ok = Aeron_ComposeLayers(&pass);
			} else {
				const AeronSwapchainRenderLayerDesc* mirror = &g_aeron.xr_mirror;
				if (xr_mirror && ((mirror->required_width <= 0 && mirror->required_height <= 0) ||
								  (mirror->required_width == target.width &&
								   mirror->required_height == target.height))) {
					present_ok = Aeron_RunComposeCallback(&pass, mirror);
				}
				if (present_ok && g_aeron.xr_screen_has_content &&
					!Aeron_DrawXrScreen(&pass, &target.content_rect)) {
					Aeron_SetRenderError("Failed to draw the virtual screen in the window");
					present_ok = 0;
				}
			}
			/* Debug overlay draws last — over every composed layer. */
			if (Aeron_DebugUiVisible()) {
				AeronGpuDebug_Marker(command_buffer, "Debug UI");
			}
			Aeron_DebugUiRecordDraws(command_buffer, pass.render_pass);
			Aeron_EndComposePass(&pass);
		}
	}
	AeronGpuDebug_Pop(command_buffer);

	/* A command buffer that acquired an image must be submitted: SDL can't
	 * cancel it, and the headset's image is released after the submit. */
	if (!present_ok && !image_acquired) {
		SDL_CancelGPUCommandBuffer(command_buffer);
		return 0;
	}
	SDL_ClearError();
	int submitted;
	if (xr_running) {
		/* In VR, this is the frame's last command buffer, so its fence tells
		 * when the GPU has finished the frame. */
		SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(command_buffer);
		submitted           = fence != NULL;
		AeronSharedFence* shared = Aeron_ShareFence(fence);
		Aeron_NoteXrSubmitFence(shared);
		Aeron_ReleaseSharedFence(shared);
	} else {
		submitted = SDL_SubmitGPUCommandBuffer(command_buffer);
	}
	if (!submitted) {
		const char* error = SDL_GetError();
		Aeron_SetRenderError("SDL_SubmitGPUCommandBuffer failed for presentation: %s",
							 error && error[0] ? error : "<no SDL error provided>");
		return 0;
	}
	g_aeron.render_data_stats.command_buffer_submission_count++;
	if (!present_ok) {
		return 0;
	}
	g_aeron.presented_frames++;
	if (swapchain_texture && !xr_running) {
		Aeron_NotePacingPresent(acquire_wait_us, gpu_done, Aeron_NowUs());
	}
	return 1;
}

int Aeron_XrSubmitMirror(const AeronSwapchainRenderLayerDesc* desc) {
	if (!desc || !desc->callback || !Aeron_XrSessionRunning()) {
		return 0;
	}
	g_aeron.xr_mirror           = *desc;
	g_aeron.xr_mirror_submitted = 1;
	return 1;
}

int Aeron_SetFramesInFlight(int count) {
	if (!g_aeron.gpu_device || (count != 1 && count != 2)) {
		return 0;
	}
	if (count == g_aeron.frames_in_flight) {
		return 1;
	}
	if (!SDL_SetGPUAllowedFramesInFlight(g_aeron.gpu_device, (Uint32)count)) {
		Aeron_SetRenderError("SDL_SetGPUAllowedFramesInFlight failed: %s", SDL_GetError());
		return 0;
	}
	g_aeron.frames_in_flight = count;
	Aeron_ResetPacing();
	return 1;
}

int Aeron_FramesInFlight(void) { return g_aeron.frames_in_flight; }

int Aeron_WaitForPresentationSlot(void) {
	if (!g_aeron.gpu_device || !g_aeron.window) {
		Aeron_SetRenderError("Cannot wait for presentation without a GPU device and window");
		return 0;
	}

	SDL_ClearError();
	if (!SDL_WaitForGPUSwapchain(g_aeron.gpu_device, g_aeron.window)) {
		const char* error = SDL_GetError();
		Aeron_SetRenderError("SDL_WaitForGPUSwapchain failed: %s",
							 error && error[0] ? error : "<no SDL error provided>");
		return 0;
	}
	return 1;
}

AeronRenderSubmission Aeron_SubmitPixelLayer(const AeronPixelLayerDesc* desc) {
	AeronRenderLayer* layer;
	int               bytes_per_pixel;
	int               layer_index;

	if (!desc || !desc->frame.pixels || desc->frame.width <= 0 || desc->frame.height <= 0 ||
		desc->frame.pitch <= 0 || desc->frame.format == AERON_PIXEL_FORMAT_UNKNOWN ||
		desc->logical_rect.width <= 0 || desc->logical_rect.height <= 0 ||
		!Aeron_IsValidPixelSamplingMode(desc->sampling)) {
		Aeron_SetRenderError("Invalid pixel-layer submission");
		return 0;
	}

	bytes_per_pixel = Aeron_PixelFormatBytesPerPixel(desc->frame.format);
	if (!bytes_per_pixel || desc->frame.pitch < desc->frame.width * bytes_per_pixel) {
		Aeron_SetRenderError("Invalid pixel-layer pitch or pixel format");
		return 0;
	}

	if (g_aeron.render_layer_count >= AERON_MAX_RENDER_LAYERS ||
		g_aeron.pixel_layer_upload_count >= AERON_MAX_PIXEL_LAYER_UPLOADS) {
		Aeron_SetRenderError("Pixel-layer submission capacity exceeded");
		return 0;
	}

	layer_index               = g_aeron.render_layer_count++;
	layer                     = &g_aeron.render_layers[layer_index];
	layer->kind               = AERON_RENDER_LAYER_PIXEL;
	layer->pixel_upload_index = g_aeron.pixel_layer_upload_count++;
	layer->u.pixel            = *desc;
	return ((uint32_t)g_aeron.render_submission_generation << 16) | (uint32_t)(layer_index + 1);
}

AeronRenderSubmission Aeron_SubmitTextureLayer(const AeronTextureLayerDesc* desc) {
	AeronRenderLayer* layer;
	int               layer_index;

	if (!desc || !desc->texture || !desc->texture->texture || desc->texture->external ||
		desc->logical_rect.width <= 0 || desc->logical_rect.height <= 0) {
		Aeron_SetRenderError("Invalid texture-layer submission");
		return 0;
	}

	if (g_aeron.render_layer_count >= AERON_MAX_RENDER_LAYERS) {
		Aeron_SetRenderError("Texture-layer submission capacity exceeded");
		return 0;
	}

	layer_index               = g_aeron.render_layer_count++;
	layer                     = &g_aeron.render_layers[layer_index];
	layer->kind               = AERON_RENDER_LAYER_TEXTURE;
	layer->pixel_upload_index = -1;
	layer->u.texture          = *desc;
	return ((uint32_t)g_aeron.render_submission_generation << 16) | (uint32_t)(layer_index + 1);
}

void Aeron_CancelRenderSubmission(AeronRenderSubmission submission) {
	const uint16_t generation   = (uint16_t)(submission >> 16);
	const uint16_t packed_index = (uint16_t)(submission & 0xffffu);
	int            layer_index;

	if (submission == 0 || generation != g_aeron.render_submission_generation || packed_index == 0) {
		return;
	}

	layer_index = (int)packed_index - 1;
	if (layer_index < 0 || layer_index >= g_aeron.render_layer_count) {
		return;
	}

	g_aeron.render_layers[layer_index].kind = AERON_RENDER_LAYER_NONE;
}

int Aeron_SubmitSwapchainRenderLayer(const AeronSwapchainRenderLayerDesc* desc) {
	AeronRenderLayer* layer;

	if (!desc || !desc->callback || desc->required_width <= 0 || desc->required_height <= 0 ||
		g_aeron.render_layer_count >= AERON_MAX_RENDER_LAYERS) {
		Aeron_SetRenderError("Invalid or overflowing direct swapchain-layer submission");
		return 0;
	}

	layer                     = &g_aeron.render_layers[g_aeron.render_layer_count++];
	layer->kind               = AERON_RENDER_LAYER_SWAPCHAIN_RENDER;
	layer->pixel_upload_index = -1;
	layer->u.swapchain_render = *desc;
	return 1;
}

int Aeron_CanRenderDirectToSwapchain(int target_width, int target_height) {
	SDL_Rect content_rect;
	int      drawable_width;
	int      drawable_height;

	/* With VR, the layers are drawn into the virtual screen. */
	if (g_aeron.xr_screen_texture) {
		return target_width == g_aeron.xr_screen_width && target_height == g_aeron.xr_screen_height;
	}
	if (!g_aeron.gpu_device || !g_aeron.window || target_width <= 0 || target_height <= 0 ||
		g_aeron.swapchain_format == SDL_GPU_TEXTUREFORMAT_INVALID ||
		Aeron_FromSdlTextureFormat(g_aeron.swapchain_format) == AERON_TEXTURE_FORMAT_UNKNOWN ||
		!SDL_GetWindowSizeInPixels(g_aeron.window, &drawable_width, &drawable_height)) {
		return 0;
	}
	Aeron_ComputePresentationRect(drawable_width, drawable_height, &content_rect);
	return content_rect.x == 0 && content_rect.y == 0 && content_rect.w == drawable_width &&
		   content_rect.h == drawable_height && target_width == drawable_width &&
		   target_height == drawable_height;
}

int Aeron_GetContentPixelRect(AeronRectI* out) {
	SDL_Rect content_rect;
	int      drawable_width;
	int      drawable_height;

	if (!out) {
		return 0;
	}
	memset(out, 0, sizeof *out);
	if (g_aeron.xr_screen_texture) {
		out->width  = g_aeron.xr_screen_width;
		out->height = g_aeron.xr_screen_height;
		return 1;
	}
	if (!g_aeron.window || !SDL_GetWindowSizeInPixels(g_aeron.window, &drawable_width, &drawable_height)) {
		return 0;
	}
	Aeron_ComputePresentationRect(drawable_width, drawable_height, &content_rect);
	out->x      = content_rect.x;
	out->y      = content_rect.y;
	out->width  = content_rect.w;
	out->height = content_rect.h;
	return out->width > 0 && out->height > 0;
}

int Aeron_ComposePixelLayerToRenderTarget(AeronRenderTarget* target, const AeronPixelLayerDesc* desc,
										  int clear_color, const float clear_color_rgba[4]) {
	SDL_GPUCommandBuffer*  command_buffer;
	SDL_GPUColorTargetInfo color_target;
	SDL_GPURenderPass*     render_pass;
	SDL_GPUTextureFormat   target_format;
	SDL_Rect               dst_rect;

	if (!g_aeron.gpu_device || !target || !target->color.texture || !desc || !desc->frame.pixels ||
		desc->frame.width <= 0 || desc->frame.height <= 0 || desc->logical_rect.width <= 0 ||
		desc->logical_rect.height <= 0 || !Aeron_IsValidPixelSamplingMode(desc->sampling)) {
		Aeron_SetRenderError("Invalid pixel-layer render-target composition description");
		return 0;
	}
	target_format = Aeron_ToSdlTextureFormat(target->color.format);
	if (!Aeron_PipelineForTarget(target_format, desc->blend_mode)) {
		Aeron_SetRenderError("Could not create the pixel-layer composition pipeline");
		return 0;
	}

	SDL_ClearError();
	command_buffer = SDL_AcquireGPUCommandBuffer(g_aeron.gpu_device);
	if (!command_buffer) {
		Aeron_SetRenderError("SDL_AcquireGPUCommandBuffer failed for render-target composition: %s",
							 SDL_GetError());
		return 0;
	}
	AeronGpuDebug_Push(command_buffer, "Pixel layer composition");

	if (!Aeron_UploadPixelLayer(command_buffer, &g_aeron.composition_pixel_upload, desc)) {
		Aeron_SetRenderError("Pixel upload failed during render-target composition: %s", SDL_GetError());
		AeronGpuDebug_Pop(command_buffer);
		SDL_CancelGPUCommandBuffer(command_buffer);
		return 0;
	}

	SDL_zero(color_target);
	color_target.texture = target->color.texture;
	if (clear_color_rgba) {
		color_target.clear_color = (SDL_FColor) { clear_color_rgba[0], clear_color_rgba[1],
												  clear_color_rgba[2], clear_color_rgba[3] };
	} else {
		color_target.clear_color = (SDL_FColor) { 0.0f, 0.0f, 0.0f, 0.0f };
	}
	color_target.load_op  = clear_color ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
	color_target.store_op = SDL_GPU_STOREOP_STORE;
	color_target.cycle    = false; /* see Aeron_BeginComposePass */

	SDL_ClearError();
	render_pass = SDL_BeginGPURenderPass(command_buffer, &color_target, 1, NULL);
	if (!render_pass) {
		Aeron_SetRenderError("SDL_BeginGPURenderPass failed for render-target composition: %s",
							 SDL_GetError());
		AeronGpuDebug_Pop(command_buffer);
		SDL_CancelGPUCommandBuffer(command_buffer);
		return 0;
	}

	dst_rect.x = desc->logical_rect.x;
	dst_rect.y = desc->logical_rect.y;
	dst_rect.w = desc->logical_rect.width;
	dst_rect.h = desc->logical_rect.height;
	if (!Aeron_DrawTexture(
			command_buffer, render_pass, g_aeron.composition_pixel_upload.texture,
			Aeron_PixelSampler(desc->sampling), target_format, target->color.width, target->color.height,
			Aeron_IsSrgbSdlTextureFormat(g_aeron.composition_pixel_upload.texture_format),
			desc->preserve_encoded_values ? AERON_COLOR_SPACE_LINEAR_SRGB : desc->frame.color_space,
			/* Offscreen target: the piecewise round trip must stay exact, so no
			 * display-gamma decode here — it applies once, at presentation. */
			desc->sampling == AERON_PIXEL_SAMPLING_SHARP_BILINEAR, 1.0f, 0.0f, &dst_rect, desc->blend_mode,
			desc->tint_enabled ? desc->tint_rgba : NULL, NULL, NULL)) {
		Aeron_SetRenderError("Pixel-layer draw setup failed during render-target composition");
		SDL_EndGPURenderPass(render_pass);
		AeronGpuDebug_Pop(command_buffer);
		SDL_CancelGPUCommandBuffer(command_buffer);
		return 0;
	}
	SDL_EndGPURenderPass(render_pass);
	AeronGpuDebug_Pop(command_buffer);

	SDL_ClearError();
	if (!SDL_SubmitGPUCommandBuffer(command_buffer)) {
		Aeron_SetRenderError("SDL_SubmitGPUCommandBuffer failed for render-target composition: %s",
							 SDL_GetError());
		return 0;
	}

	return 1;
}

AeronCommandBuffer* Aeron_AcquireCommandBuffer(void) {
	AeronCommandBuffer* command_buffer;

	if (!g_aeron.gpu_device) {
		return NULL;
	}

	command_buffer = (AeronCommandBuffer*)SDL_calloc(1, sizeof(*command_buffer));
	if (!command_buffer) {
		Aeron_SetRenderError("Could not allocate the Aeron command-buffer wrapper");
		return NULL;
	}

	SDL_ClearError();
	command_buffer->command_buffer = SDL_AcquireGPUCommandBuffer(g_aeron.gpu_device);
	if (!command_buffer->command_buffer) {
		const char* error = SDL_GetError();
		Aeron_SetRenderError("SDL_AcquireGPUCommandBuffer failed: %s",
							 error && error[0] ? error : "<no SDL error provided>");
		SDL_free(command_buffer);
		return NULL;
	}
	command_buffer->next_upload_chunk_size = AERON_UPLOAD_CHUNK_MIN_BYTES;
	command_buffer->owns_wrapper           = 1;

	return command_buffer;
}

const char* Aeron_RenderDriverName(void) {
	const char* driver = g_aeron.gpu_device ? SDL_GetGPUDeviceDriver(g_aeron.gpu_device) : NULL;
	return driver ? driver : "unavailable";
}

AeronGpuDeviceInfo Aeron_RenderGpuDeviceInfo(void) {
	SDL_PropertiesID props = g_aeron.gpu_device ? SDL_GetGPUDeviceProperties(g_aeron.gpu_device) : 0;
	return (AeronGpuDeviceInfo) {
		.name =
			props ? SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_NAME_STRING, "unknown") : "unavailable",
		.driver_version =
			props ? SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, "unknown")
				  : "unavailable",
		.validation_enabled = AERON_GPU_DEBUG_LABELS != 0,
	};
}

void Aeron_GpuDebugPush(AeronCommandBuffer* command_buffer, const char* name) {
	if (!command_buffer || !name) {
		return;
	}
	if (command_buffer->debug_depth < AERON_COMMAND_DEBUG_DEPTH) {
		Aeron_CopyString(command_buffer->debug_labels[command_buffer->debug_depth],
						 sizeof command_buffer->debug_labels[0], name);
	}
	command_buffer->debug_depth++;
	AeronGpuDebug_Push(command_buffer->command_buffer, name);
}

void Aeron_GpuDebugPop(AeronCommandBuffer* command_buffer) {
	if (!command_buffer) {
		return;
	}
	if (command_buffer->debug_depth) {
		command_buffer->debug_depth--;
	}
	AeronGpuDebug_Pop(command_buffer->command_buffer);
}

void Aeron_GpuDebugMarker(AeronCommandBuffer* command_buffer, const char* name) {
	AeronGpuDebug_Marker(command_buffer ? command_buffer->command_buffer : NULL, name);
}

void Aeron_GpuDebugNameTexture(AeronTexture* texture, const char* name) {
	AeronGpuDebug_NameTexture(g_aeron.gpu_device, texture ? texture->texture : NULL, name);
}

void Aeron_GpuDebugNameBuffer(AeronBuffer* buffer, const char* name) {
	AeronGpuDebug_NameBuffer(g_aeron.gpu_device, buffer ? buffer->buffer : NULL, name);
}

typedef struct AeronUploadSlice {
	AeronUploadChunk* chunk;
	uint32_t          offset;
	uint32_t          size;
	uint8_t*          mapped;
} AeronUploadSlice;

static void Aeron_CommandBufferFail(AeronCommandBuffer* command_buffer, const char* fmt, ...) {
	va_list args;
	char    message[512];

	if (command_buffer && command_buffer->failed) {
		return;
	}
	va_start(args, fmt);
	SDL_vsnprintf(message, sizeof(message), fmt, args);
	va_end(args);
	Aeron_SetRenderError("%s", message);
	if (command_buffer) {
		Aeron_CopyString(command_buffer->failure_message, sizeof(command_buffer->failure_message), message);
		command_buffer->failed = 1;
		g_aeron.render_data_stats.failed_command_buffer_count++;
	}
}

void Aeron_CommandBufferSetFailure(AeronCommandBuffer* command_buffer, const char* message) {
	Aeron_CommandBufferFail(command_buffer, "%s",
							message && message[0] ? message : "GPU command-buffer preparation failed");
}

static void Aeron_CommandBufferMarkFailed(AeronCommandBuffer* command_buffer) {
	Aeron_CommandBufferFail(command_buffer, "GPU command buffer recording failed");
}

/* Moves the command buffer's upload chunks to the pool, so that later command
 * buffers reuse them instead of creating new transfer buffers. Releases the
 * chunks that are too large or that don't fit in the pool. */
static void Aeron_ReturnUploadChunks(AeronCommandBuffer* command_buffer) {
	uint32_t i;

	if (!command_buffer) {
		return;
	}
	for (i = 0; i < command_buffer->upload_chunk_count; ++i) {
		const AeronUploadChunk* chunk = &command_buffer->upload_chunks[i];
		if (!chunk->transfer) {
			continue;
		}
		if (chunk->capacity <= AERON_UPLOAD_CHUNK_POOL_MAX_CHUNK_BYTES &&
			g_aeron.upload_chunk_pool_count < AERON_UPLOAD_CHUNK_POOL_MAX &&
			g_aeron.upload_chunk_pool_bytes + chunk->capacity <= AERON_UPLOAD_CHUNK_POOL_MAX_BYTES) {
			AeronUploadChunk* pooled = &g_aeron.upload_chunk_pool[g_aeron.upload_chunk_pool_count++];
			pooled->transfer         = chunk->transfer;
			pooled->capacity         = chunk->capacity;
			pooled->used             = 0;
			g_aeron.upload_chunk_pool_bytes += chunk->capacity;
		} else {
			SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, chunk->transfer);
		}
	}
	SDL_free(command_buffer->upload_chunks);
	command_buffer->upload_chunks         = NULL;
	command_buffer->upload_chunk_count    = 0;
	command_buffer->upload_chunk_capacity = 0;
	SDL_free(command_buffer->upload_cycle_states);
	command_buffer->upload_cycle_states         = NULL;
	command_buffer->upload_cycle_state_count    = 0;
	command_buffer->upload_cycle_state_capacity = 0;
}

static int Aeron_CommandBufferResolveCycle(AeronCommandBuffer* command_buffer, const void* resource,
										   uint8_t kind, int requested, int* out_cycle) {
	AeronUploadCycleState* states;
	uint32_t               i;
	uint32_t               new_capacity;

	if (!command_buffer || !resource || !out_cycle) {
		return 0;
	}
	for (i = 0; i < command_buffer->upload_cycle_state_count; ++i) {
		AeronUploadCycleState* state = &command_buffer->upload_cycle_states[i];
		if (state->resource != resource || state->kind != kind) {
			continue;
		}
		if (requested && !state->cycled) {
			Aeron_LogError("aeron", "Upload destination was cycled after an earlier non-cycling write");
			Aeron_CommandBufferMarkFailed(command_buffer);
			return 0;
		}
		*out_cycle = 0;
		return 1;
	}
	if (command_buffer->upload_cycle_state_count == command_buffer->upload_cycle_state_capacity) {
		new_capacity = command_buffer->upload_cycle_state_capacity
						   ? command_buffer->upload_cycle_state_capacity * 2u
						   : 16u;
		if (new_capacity < command_buffer->upload_cycle_state_capacity ||
			new_capacity > UINT32_MAX / (uint32_t)sizeof(*states)) {
			Aeron_CommandBufferMarkFailed(command_buffer);
			return 0;
		}
		states = (AeronUploadCycleState*)SDL_realloc(command_buffer->upload_cycle_states,
													 (size_t)new_capacity * sizeof(*states));
		if (!states) {
			Aeron_CommandBufferMarkFailed(command_buffer);
			return 0;
		}
		command_buffer->upload_cycle_states         = states;
		command_buffer->upload_cycle_state_capacity = new_capacity;
	}
	AeronUploadCycleState* state =
		&command_buffer->upload_cycle_states[command_buffer->upload_cycle_state_count++];
	state->resource = resource;
	state->kind     = kind;
	state->cycled   = requested != 0;
	*out_cycle      = requested != 0;
	return 1;
}

static int Aeron_AlignUploadOffset(uint32_t value, uint32_t alignment, uint32_t* out) {
	uint32_t mask;

	if (!out || alignment == 0 || (alignment & (alignment - 1u)) != 0) {
		return 0;
	}
	mask = alignment - 1u;
	if (value > UINT32_MAX - mask) {
		return 0;
	}
	*out = (value + mask) & ~mask;
	return 1;
}

static uint32_t Aeron_NextUploadChunkCapacity(AeronCommandBuffer* command_buffer, uint32_t required) {
	uint32_t capacity;

	capacity = command_buffer->next_upload_chunk_size;
	if (capacity < AERON_UPLOAD_CHUNK_MIN_BYTES) {
		capacity = AERON_UPLOAD_CHUNK_MIN_BYTES;
	}
	while (capacity < required && capacity < AERON_UPLOAD_CHUNK_TARGET_BYTES) {
		if (capacity > AERON_UPLOAD_CHUNK_TARGET_BYTES / 2u) {
			capacity = AERON_UPLOAD_CHUNK_TARGET_BYTES;
			break;
		}
		capacity *= 2u;
	}
	if (capacity < required) {
		if (!Aeron_AlignUploadOffset(required, AERON_UPLOAD_CHUNK_MIN_BYTES, &capacity)) {
			return 0;
		}
	}
	if (capacity < AERON_UPLOAD_CHUNK_TARGET_BYTES) {
		uint32_t next =
			capacity > AERON_UPLOAD_CHUNK_TARGET_BYTES / 2u ? AERON_UPLOAD_CHUNK_TARGET_BYTES : capacity * 2u;
		if (next > command_buffer->next_upload_chunk_size) {
			command_buffer->next_upload_chunk_size = next;
		}
	}
	return capacity;
}

/* Takes the smallest pooled chunk that holds `required` bytes. Picking the
 * smallest one lets each frame reuse the same chunks for the same uploads.
 * Returns 0 if no pooled chunk is large enough. */
static int Aeron_TakePooledUploadChunk(uint32_t required, AeronUploadChunk* out) {
	uint32_t best = UINT32_MAX;
	uint32_t i;

	for (i = 0; i < g_aeron.upload_chunk_pool_count; ++i) {
		const uint32_t capacity = g_aeron.upload_chunk_pool[i].capacity;
		if (capacity >= required &&
			(best == UINT32_MAX || capacity < g_aeron.upload_chunk_pool[best].capacity)) {
			best = i;
		}
	}
	if (best == UINT32_MAX) {
		return 0;
	}
	*out = g_aeron.upload_chunk_pool[best];
	g_aeron.upload_chunk_pool_bytes -= out->capacity;
	g_aeron.upload_chunk_pool[best] = g_aeron.upload_chunk_pool[--g_aeron.upload_chunk_pool_count];
	SDL_zero(g_aeron.upload_chunk_pool[g_aeron.upload_chunk_pool_count]);
	return 1;
}

static void Aeron_ReleaseUploadChunkPool(void) {
	uint32_t i;

	for (i = 0; i < g_aeron.upload_chunk_pool_count; ++i) {
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, g_aeron.upload_chunk_pool[i].transfer);
	}
	SDL_zeroa(g_aeron.upload_chunk_pool);
	g_aeron.upload_chunk_pool_count = 0;
	g_aeron.upload_chunk_pool_bytes = 0;
}

static AeronUploadChunk* Aeron_CommandBufferAddUploadChunk(AeronCommandBuffer* command_buffer,
														   uint32_t            required) {
	SDL_GPUTransferBufferCreateInfo transfer_info;
	AeronUploadChunk*               chunks;
	AeronUploadChunk*               chunk;
	uint32_t                        capacity;
	uint32_t                        new_capacity;

	if (!command_buffer || command_buffer->failed || !command_buffer->owns_wrapper) {
		return NULL;
	}
	if (command_buffer->upload_chunk_count == command_buffer->upload_chunk_capacity) {
		new_capacity =
			command_buffer->upload_chunk_capacity ? command_buffer->upload_chunk_capacity * 2u : 4u;
		if (new_capacity < command_buffer->upload_chunk_capacity ||
			new_capacity > UINT32_MAX / (uint32_t)sizeof(*chunks)) {
			Aeron_LogError("aeron", "GPU upload chunk registry overflow");
			Aeron_CommandBufferMarkFailed(command_buffer);
			return NULL;
		}
		chunks = (AeronUploadChunk*)SDL_realloc(command_buffer->upload_chunks,
												(size_t)new_capacity * sizeof(*chunks));
		if (!chunks) {
			Aeron_LogError("aeron", "GPU upload chunk registry allocation failed");
			Aeron_CommandBufferMarkFailed(command_buffer);
			return NULL;
		}
		command_buffer->upload_chunks         = chunks;
		command_buffer->upload_chunk_capacity = new_capacity;
	}

	chunk = &command_buffer->upload_chunks[command_buffer->upload_chunk_count];
	SDL_zero(*chunk);
	if (!Aeron_TakePooledUploadChunk(required, chunk)) {
		capacity = Aeron_NextUploadChunkCapacity(command_buffer, required);
		if (capacity == 0) {
			Aeron_LogError("aeron", "GPU upload chunk size overflow for %u bytes", required);
			Aeron_CommandBufferMarkFailed(command_buffer);
			return NULL;
		}
		SDL_zero(transfer_info);
		transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
		transfer_info.size  = capacity;
		SDL_ClearError();
		chunk->transfer = SDL_CreateGPUTransferBuffer(g_aeron.gpu_device, &transfer_info);
		if (!chunk->transfer) {
			const char* error = SDL_GetError();
			Aeron_CommandBufferFail(command_buffer,
									"SDL_CreateGPUTransferBuffer failed for %u-byte upload chunk: %s",
									capacity, error && error[0] ? error : "<no SDL error provided>");
			return NULL;
		}
		chunk->capacity = capacity;
		g_aeron.render_data_stats.upload_chunk_create_count++;
	}
	command_buffer->upload_chunk_count++;
	command_buffer->upload_reserved_bytes += chunk->capacity;
	g_aeron.render_data_stats.upload_reserved_bytes += chunk->capacity;
	g_aeron.render_data_stats.upload_chunk_count++;
	return chunk;
}

static int Aeron_CommandBufferBeginUploadSlice(AeronCommandBuffer* command_buffer, uint32_t size,
											   uint32_t alignment, AeronUploadSlice* out) {
	AeronUploadChunk* chunk;
	uint32_t          offset;
	uint32_t          required;
	void*             mapped;

	if (!command_buffer || !out || !command_buffer->command_buffer || !command_buffer->owns_wrapper ||
		command_buffer->failed || command_buffer->compute_pass_active || command_buffer->render_pass_active ||
		size == 0) {
		return 0;
	}
	SDL_zero(*out);
	chunk = command_buffer->upload_chunk_count
				? &command_buffer->upload_chunks[command_buffer->upload_chunk_count - 1u]
				: NULL;
	if (!chunk || !Aeron_AlignUploadOffset(chunk->used, alignment, &offset) || offset > chunk->capacity ||
		size > chunk->capacity - offset) {
		if (size > UINT32_MAX - (alignment - 1u)) {
			Aeron_CommandBufferMarkFailed(command_buffer);
			return 0;
		}
		required = size + alignment - 1u;
		chunk    = Aeron_CommandBufferAddUploadChunk(command_buffer, required);
		if (!chunk || !Aeron_AlignUploadOffset(chunk->used, alignment, &offset) || offset > chunk->capacity ||
			size > chunk->capacity - offset) {
			Aeron_CommandBufferMarkFailed(command_buffer);
			return 0;
		}
	}

	/* The first slice of a chunk in this command buffer cycles it: a pooled
	 * chunk may still be read by a command buffer in flight. Later slices
	 * keep the same copy, which already holds this command buffer's data. */
	SDL_ClearError();
	mapped = SDL_MapGPUTransferBuffer(g_aeron.gpu_device, chunk->transfer, chunk->used == 0);
	if (!mapped) {
		const char* error = SDL_GetError();
		Aeron_CommandBufferFail(command_buffer,
								"SDL_MapGPUTransferBuffer failed for %u-byte upload slice: %s", size,
								error && error[0] ? error : "<no SDL error provided>");
		return 0;
	}
	out->chunk  = chunk;
	out->offset = offset;
	out->size   = size;
	out->mapped = (uint8_t*)mapped + offset;
	return 1;
}

static void Aeron_CommandBufferEndUploadSlice(AeronCommandBuffer* command_buffer, AeronUploadSlice* slice,
											  int commit) {
	if (!command_buffer || !slice || !slice->chunk) {
		return;
	}
	SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, slice->chunk->transfer);
	if (commit) {
		slice->chunk->used = slice->offset + slice->size;
		command_buffer->upload_staged_bytes += slice->size;
		g_aeron.render_data_stats.upload_staged_bytes += slice->size;
	}
	slice->mapped = NULL;
}

/* ===== Non-blocking buffer readback ================================= */

#define AERON_READBACK_SLOTS 4

enum { AERON_READBACK_IDLE, AERON_READBACK_RECORDED, AERON_READBACK_IN_FLIGHT };

typedef struct AeronReadbackSlot {
	SDL_GPUTransferBuffer* transfer;
	AeronSharedFence*      fence;
	uint64_t               serial;
	uint64_t               submitted_frame; /* presented_frames at submission */
	int                    state;
} AeronReadbackSlot;

struct AeronBufferReadback {
	uint32_t          size;
	AeronReadbackSlot slots[AERON_READBACK_SLOTS];
	uint64_t          next_serial;
	uint64_t          newest_serial;    /* the copy in `data` */
	uint64_t          delivered_serial; /* the last one Poll gave */
	void*             data;
};

/* Releases `fence`, or keeps it until the GPU signals it. SDL puts a released
 * fence back in its pool, but its D3D12 backend still reads the fence to know
 * when the fence's command buffer is done. A fence released early is reset
 * for the next command buffer that takes it, and the signal of the first
 * command buffer then marks the second one done while the GPU still runs it.
 * SDL then reuses that command buffer's resources too early. */
static void Aeron_RetireFence(SDL_GPUFence* fence) {
	if (!g_aeron.gpu_device || !fence)
		return;
	if (!g_aeron.fence_query_reliable || SDL_QueryGPUFence(g_aeron.gpu_device, fence)) {
		SDL_ReleaseGPUFence(g_aeron.gpu_device, fence);
		return;
	}
	if (g_aeron.retired_fence_count == g_aeron.retired_fence_capacity) {
		const uint32_t capacity = g_aeron.retired_fence_capacity ? g_aeron.retired_fence_capacity * 2u : 16u;
		SDL_GPUFence** fences =
			(SDL_GPUFence**)SDL_realloc(g_aeron.retired_fences, (size_t)capacity * sizeof(*fences));
		if (!fences) {
			(void)SDL_WaitForGPUFences(g_aeron.gpu_device, true, &fence, 1);
			SDL_ReleaseGPUFence(g_aeron.gpu_device, fence);
			return;
		}
		g_aeron.retired_fences         = fences;
		g_aeron.retired_fence_capacity = capacity;
	}
	g_aeron.retired_fences[g_aeron.retired_fence_count++] = fence;
}

/* Releases the retired fences that the GPU has signaled. With `wait`, it
 * waits for all of them first and frees the list. */
static void Aeron_ReleaseRetiredFences(int wait) {
	uint32_t kept = 0;

	if (!g_aeron.gpu_device) {
		return;
	}
	if (wait && g_aeron.retired_fence_count) {
		(void)SDL_WaitForGPUFences(g_aeron.gpu_device, true, g_aeron.retired_fences,
								   g_aeron.retired_fence_count);
	}
	for (uint32_t i = 0; i < g_aeron.retired_fence_count; ++i) {
		SDL_GPUFence* fence = g_aeron.retired_fences[i];
		if (wait || SDL_QueryGPUFence(g_aeron.gpu_device, fence)) {
			SDL_ReleaseGPUFence(g_aeron.gpu_device, fence);
		} else {
			g_aeron.retired_fences[kept++] = fence;
		}
	}
	g_aeron.retired_fence_count = kept;
	if (wait) {
		SDL_free(g_aeron.retired_fences);
		g_aeron.retired_fences         = NULL;
		g_aeron.retired_fence_capacity = 0;
	}
}

/* Takes `fence` into a shared fence with one reference. Without memory,
 * the fence is retired and the result is NULL. */
static AeronSharedFence* Aeron_ShareFence(SDL_GPUFence* fence) {
	if (!fence)
		return NULL;
	AeronSharedFence* shared = (AeronSharedFence*)SDL_calloc(1, sizeof *shared);
	if (!shared) {
		Aeron_RetireFence(fence);
		return NULL;
	}
	shared->fence = fence;
	shared->refs  = 1;
	return shared;
}

static void Aeron_ReleaseSharedFence(AeronSharedFence* fence) {
	if (fence && --fence->refs == 0) {
		Aeron_RetireFence(fence->fence);
		SDL_free(fence);
	}
}

/* While a VR session runs, keeps the fence of the newest command buffer
 * submitted. SDL submits everything to one queue, so when this fence is
 * signaled, all earlier command buffers are done too. */
static void Aeron_NoteXrSubmitFence(AeronSharedFence* fence) {
	if (!fence || !Aeron_XrSessionRunning()) {
		return;
	}
	fence->refs++;
	Aeron_ReleaseSharedFence(g_aeron.xr_last_fence);
	g_aeron.xr_last_fence = fence;
}

static void Aeron_ReleaseXrFrameFences(void) {
	Aeron_ReleaseSharedFence(g_aeron.xr_last_fence);
	Aeron_ReleaseSharedFence(g_aeron.xr_frame_fences[0]);
	Aeron_ReleaseSharedFence(g_aeron.xr_frame_fences[1]);
	g_aeron.xr_last_fence      = NULL;
	g_aeron.xr_frame_fences[0] = NULL;
	g_aeron.xr_frame_fences[1] = NULL;
}

void Aeron_XrWaitForOlderFrame(void) {
	static int warned;

	if (!g_aeron.gpu_device) {
		return;
	}
	/* The new frame has submitted nothing yet, so the newest fence marks the
	 * end of the last frame. */
	Aeron_ReleaseSharedFence(g_aeron.xr_frame_fences[1]);
	g_aeron.xr_frame_fences[1] = g_aeron.xr_frame_fences[0];
	g_aeron.xr_frame_fences[0] = g_aeron.xr_last_fence;
	if (g_aeron.xr_frame_fences[0]) {
		g_aeron.xr_frame_fences[0]->refs++;
	}
	AeronSharedFence* fence = g_aeron.xr_frame_fences[1];
	if (fence && !SDL_WaitForGPUFences(g_aeron.gpu_device, true, &fence->fence, 1) && !warned) {
		warned = 1;
		Aeron_LogWarn("aeron.xr", "could not wait for the GPU to finish an earlier frame: %s", SDL_GetError());
	}
}

/* Gives the readbacks of a command buffer the fence it was submitted with.
 * Without one (not submitted, or the caller took the fence), their copies
 * are dropped. */
static void Aeron_SettleReadbacks(AeronCommandBuffer* command_buffer, AeronSharedFence* fence) {
	for (uint32_t i = 0; i < command_buffer->readback_slot_count; ++i) {
		AeronReadbackSlot* slot = command_buffer->readback_slots[i];
		slot->fence             = fence;
		slot->submitted_frame   = g_aeron.presented_frames;
		slot->state             = fence ? AERON_READBACK_IN_FLIGHT : AERON_READBACK_IDLE;
		if (fence)
			fence->refs++;
	}
	command_buffer->readback_slot_count = 0;
}

/* Returns nonzero when the GPU has finished the command buffer that holds
 * the copy of `slot`. It checks the fence without waiting, so a slow copy
 * never delays a frame: the copy is collected on a later call instead.
 * SDL_QueryGPUFence gives the wrong answer on Metal before SDL 3.4.16. There,
 * the function waits for the fence instead. */
static int Aeron_ReadbackDone(const AeronReadbackSlot* slot) {
	if (g_aeron.fence_query_reliable) {
		return SDL_QueryGPUFence(g_aeron.gpu_device, slot->fence->fence);
	}
	return SDL_WaitForGPUFences(g_aeron.gpu_device, true, &slot->fence->fence, 1);
}

/* Keeps the newest finished copy and frees the slots the GPU is done with.
 * A copy is collected two presented frames after its command buffer was
 * submitted, at the earliest. By then the frame loop has waited for a
 * present that the GPU ran after the copy, so the copy is normally finished. */
static void Aeron_CollectReadback(AeronBufferReadback* readback) {
	for (int i = 0; i < AERON_READBACK_SLOTS; ++i) {
		AeronReadbackSlot* slot = &readback->slots[i];
		if (slot->state != AERON_READBACK_IN_FLIGHT || g_aeron.presented_frames < slot->submitted_frame + 2 ||
			!Aeron_ReadbackDone(slot))
			continue;
		if (slot->serial > readback->newest_serial) {
			const void* mapped = SDL_MapGPUTransferBuffer(g_aeron.gpu_device, slot->transfer, false);
			if (mapped) {
				memcpy(readback->data, mapped, readback->size);
				SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, slot->transfer);
				readback->newest_serial = slot->serial;
			}
		}
		Aeron_ReleaseSharedFence(slot->fence);
		slot->fence = NULL;
		slot->state = AERON_READBACK_IDLE;
	}
}

AeronBufferReadback* Aeron_CreateBufferReadback(uint32_t size) {
	if (!g_aeron.gpu_device || size == 0)
		return NULL;
	AeronBufferReadback* readback = (AeronBufferReadback*)SDL_calloc(1, sizeof *readback);
	if (readback)
		readback->data = SDL_calloc(1, size);
	if (!readback || !readback->data) {
		SDL_free(readback);
		Aeron_SetRenderError("Could not allocate a buffer readback");
		return NULL;
	}
	readback->size = size;
	return readback;
}

void Aeron_DestroyBufferReadback(AeronBufferReadback* readback) {
	if (!readback)
		return;
	for (int i = 0; i < AERON_READBACK_SLOTS; ++i) {
		AeronReadbackSlot* slot = &readback->slots[i];
		Aeron_ReleaseSharedFence(slot->fence);
		if (slot->transfer && g_aeron.gpu_device)
			SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, slot->transfer);
	}
	SDL_free(readback->data);
	SDL_free(readback);
}

/* The slot of `readback` a download into it can use, with its transfer buffer made: NULL when every copy is still in
 * flight or the command buffer holds its most readbacks, so there's nothing to record, and on failure, which sets
 * *failed. */
static AeronReadbackSlot* Aeron_ReadbackSlotForDownload(AeronCommandBuffer* command_buffer, AeronBufferReadback* readback,
														int* failed) {
	*failed = 0;
	Aeron_CollectReadback(readback);
	AeronReadbackSlot* slot = NULL;
	for (int i = 0; i < AERON_READBACK_SLOTS && !slot; ++i)
		if (readback->slots[i].state == AERON_READBACK_IDLE)
			slot = &readback->slots[i];
	if (!slot || command_buffer->readback_slot_count == AERON_COMMAND_READBACK_MAX)
		return NULL;
	if (!slot->transfer) {
		SDL_GPUTransferBufferCreateInfo info;
		SDL_zero(info);
		info.usage     = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
		info.size      = readback->size;
		slot->transfer = SDL_CreateGPUTransferBuffer(g_aeron.gpu_device, &info);
		if (!slot->transfer) {
			Aeron_SetRenderError("SDL_CreateGPUTransferBuffer failed for buffer readback: %s",
								 SDL_GetError());
			*failed = 1;
			return NULL;
		}
	}
	return slot;
}

/* Records the copy of `buffer` into `slot` of `readback`, in an open copy pass. */
static void Aeron_RecordReadbackCopy(AeronCommandBuffer* command_buffer, SDL_GPUCopyPass* copy_pass, AeronBuffer* buffer,
									 AeronBufferReadback* readback, AeronReadbackSlot* slot) {
	const SDL_GPUBufferRegion           source      = { .buffer = buffer->buffer, .size = readback->size };
	const SDL_GPUTransferBufferLocation destination = { .transfer_buffer = slot->transfer };
	SDL_DownloadFromGPUBuffer(copy_pass, &source, &destination);
	slot->state                                                           = AERON_READBACK_RECORDED;
	slot->serial                                                          = ++readback->next_serial;
	command_buffer->readback_slots[command_buffer->readback_slot_count++] = slot;
}

int Aeron_DownloadBufferCmd(AeronCommandBuffer* command_buffer, AeronBuffer* buffer,
							AeronBufferReadback* readback) {
	if (!command_buffer || !command_buffer->command_buffer || !buffer || !readback ||
		buffer->size < readback->size || command_buffer->compute_pass_active ||
		command_buffer->render_pass_active) {
		Aeron_SetRenderError("Invalid buffer readback");
		return 0;
	}
	int                failed = 0;
	AeronReadbackSlot* slot   = Aeron_ReadbackSlotForDownload(command_buffer, readback, &failed);
	if (!slot)
		return !failed;
	SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(command_buffer->command_buffer);
	if (!copy_pass) {
		Aeron_CommandBufferFail(command_buffer, "SDL_BeginGPUCopyPass failed for buffer readback: %s",
								SDL_GetError());
		return 0;
	}
	Aeron_RecordReadbackCopy(command_buffer, copy_pass, buffer, readback, slot);
	SDL_EndGPUCopyPass(copy_pass);
	return 1;
}

int Aeron_PollBufferReadback(AeronBufferReadback* readback, void* dst) {
	if (!readback || !dst || !g_aeron.gpu_device)
		return 0;
	Aeron_CollectReadback(readback);
	if (readback->newest_serial == readback->delivered_serial)
		return 0;
	memcpy(dst, readback->data, readback->size);
	readback->delivered_serial = readback->newest_serial;
	return 1;
}

static int Aeron_SubmitCommandBufferInternal(AeronCommandBuffer* command_buffer, SDL_GPUFence** fence) {
	int ok;

	if (!command_buffer) {
		return 0;
	}

	ok = command_buffer->failed == 0;
	if (command_buffer->compute_pass_active) {
		Aeron_LogError("aeron", "Cannot submit a command buffer with an active compute pass");
		Aeron_EndComputePass(&command_buffer->active_compute_pass);
		ok = 0;
	}
	if (command_buffer->render_pass_active) {
		Aeron_CommandBufferFail(command_buffer, "Cannot submit a command buffer with an active render pass");
		ok = 0;
	}
	ok = Aeron_SubmitSdlCommandBuffer(command_buffer, ok, fence);
	SDL_free(command_buffer);
	return ok;
}

/* Submits or cancels the wrapper's SDL command buffer and settles what it
 * owns: its readbacks, its upload chunks, the pacing fence and, in VR, the
 * newest fence. */
static int Aeron_SubmitSdlCommandBuffer(AeronCommandBuffer* command_buffer, int ok, SDL_GPUFence** fence) {
	SDL_GPUFence* shared_fence = NULL;
	if (!ok) {
		if (command_buffer->command_buffer) {
			SDL_CancelGPUCommandBuffer(command_buffer->command_buffer);
		}
	} else if (command_buffer->command_buffer) {
		SDL_ClearError();
		int submitted;
		if (fence) {
			*fence    = SDL_SubmitGPUCommandBufferAndAcquireFence(command_buffer->command_buffer);
			submitted = *fence != NULL;
		} else if (command_buffer->readback_slot_count || g_aeron.fence_query_reliable) {
			shared_fence = SDL_SubmitGPUCommandBufferAndAcquireFence(command_buffer->command_buffer);
			submitted    = shared_fence != NULL;
		} else {
			submitted = SDL_SubmitGPUCommandBuffer(command_buffer->command_buffer);
		}
		if (!submitted) {
			const char* error = SDL_GetError();
			Aeron_CommandBufferFail(command_buffer, "SDL_SubmitGPUCommandBuffer failed: %s",
									error && error[0] ? error : "<no SDL error provided>");
			ok = 0;
		} else {
			g_aeron.render_data_stats.command_buffer_submission_count++;
		}
	}
	if (command_buffer->upload_chunk_count > 0) {
		g_aeron.render_data_stats.upload_command_buffer_submission_count++;
		if (command_buffer->immediate_upload) {
			g_aeron.render_data_stats.immediate_upload_submission_count++;
		}
	}
	AeronSharedFence* shared = Aeron_ShareFence(shared_fence);
	Aeron_SettleReadbacks(command_buffer, shared);
	Aeron_NoteXrSubmitFence(shared);
	if (shared && g_aeron.fence_query_reliable) {
		/* The present asks whether the newest work before it is done. */
		Aeron_ReleaseSharedFence(g_aeron.pacing_fence);
		g_aeron.pacing_fence = shared;
		shared->refs++;
	}
	Aeron_ReleaseSharedFence(shared);
	Aeron_ReleaseRetiredFences(0);
	Aeron_ReturnUploadChunks(command_buffer);
	command_buffer->command_buffer = NULL;
	return ok;
}

int Aeron_FlushCommandBuffer(AeronCommandBuffer* command_buffer) {
	if (!command_buffer || !command_buffer->command_buffer || !command_buffer->owns_wrapper ||
		command_buffer->failed || command_buffer->compute_pass_active || command_buffer->render_pass_active) {
		return 0;
	}
	/* Debug groups can't span command buffers: close them, and open them
	 * again on the next one. */
	for (uint32_t i = 0; i < command_buffer->debug_depth; ++i) {
		AeronGpuDebug_Pop(command_buffer->command_buffer);
	}
	const int ok = Aeron_SubmitSdlCommandBuffer(command_buffer, 1, NULL);
	SDL_ClearError();
	command_buffer->command_buffer = SDL_AcquireGPUCommandBuffer(g_aeron.gpu_device);
	if (!command_buffer->command_buffer) {
		const char* error = SDL_GetError();
		Aeron_CommandBufferFail(command_buffer, "SDL_AcquireGPUCommandBuffer failed after a flush: %s",
								error && error[0] ? error : "<no SDL error provided>");
		return 0;
	}
	for (uint32_t i = 0; i < command_buffer->debug_depth; ++i) {
		AeronGpuDebug_Push(command_buffer->command_buffer,
						   i < AERON_COMMAND_DEBUG_DEPTH ? command_buffer->debug_labels[i] : "group");
	}
	return ok;
}

int Aeron_SubmitCommandBuffer(AeronCommandBuffer* command_buffer) {
	return Aeron_SubmitCommandBufferInternal(command_buffer, NULL);
}

struct AeronGpuFence {
	SDL_GPUFence* fence;
};

AeronGpuFence* Aeron_SubmitCommandBufferAndAcquireFence(AeronCommandBuffer* command_buffer) {
	if (!command_buffer)
		return NULL;
	AeronGpuFence* fence = SDL_calloc(1, sizeof *fence);
	if (!fence) {
		Aeron_SetRenderError("Could not allocate GPU fence wrapper");
		Aeron_CancelCommandBuffer(command_buffer);
		return NULL;
	}
	if (!Aeron_SubmitCommandBufferInternal(command_buffer, &fence->fence) || !fence->fence) {
		Aeron_ReleaseGpuFence(fence);
		return NULL;
	}
	return fence;
}

int Aeron_WaitForGpuFence(AeronGpuFence* fence) {
	if (!g_aeron.gpu_device || !fence || !fence->fence) {
		Aeron_SetRenderError("Invalid GPU fence wait");
		return 0;
	}
	if (!SDL_WaitForGPUFences(g_aeron.gpu_device, true, &fence->fence, 1)) {
		Aeron_SetRenderError("GPU fence wait failed: %s", SDL_GetError());
		return 0;
	}
	return 1;
}

void Aeron_ReleaseGpuFence(AeronGpuFence* fence) {
	if (!fence)
		return;
	Aeron_RetireFence(fence->fence);
	SDL_free(fence);
}

int Aeron_WaitForGpuIdle(void) {
	if (!g_aeron.gpu_device || !SDL_WaitForGPUIdle(g_aeron.gpu_device)) {
		Aeron_SetRenderError("GPU idle wait failed: %s", SDL_GetError());
		return 0;
	}
	return 1;
}

void Aeron_CancelCommandBuffer(AeronCommandBuffer* command_buffer) {
	if (!command_buffer) {
		return;
	}

	if (command_buffer->compute_pass_active) {
		Aeron_EndComputePass(&command_buffer->active_compute_pass);
	}
	if (command_buffer->command_buffer) {
		SDL_CancelGPUCommandBuffer(command_buffer->command_buffer);
	}
	Aeron_SettleReadbacks(command_buffer, NULL);
	Aeron_ReturnUploadChunks(command_buffer);
	SDL_free(command_buffer);
}

int Aeron_CommandBufferGetUploadUsage(const AeronCommandBuffer*      command_buffer,
									  AeronCommandBufferUploadUsage* out) {
	if (!command_buffer || !out) {
		return 0;
	}
	out->staged_bytes         = command_buffer->upload_staged_bytes;
	out->reserved_bytes       = command_buffer->upload_reserved_bytes;
	out->copy_count           = command_buffer->upload_copy_count;
	out->buffer_copy_count    = command_buffer->upload_buffer_copy_count;
	out->texture_copy_count   = command_buffer->upload_texture_copy_count;
	out->chunk_count          = command_buffer->upload_chunk_count;
	out->copy_pass_count      = command_buffer->upload_copy_pass_count;
	out->largest_upload_bytes = command_buffer->largest_upload_bytes;
	return 1;
}

AeronBuffer* Aeron_CreateBuffer(const AeronBufferDesc* desc) {
	SDL_GPUBufferCreateInfo buffer_info;
	SDL_GPUBufferUsageFlags usage;
	AeronBuffer*            buffer;

	if (!g_aeron.gpu_device || !desc || desc->size == 0 || desc->usage == 0) {
		return NULL;
	}

	usage = Aeron_ToSdlBufferUsage(desc->usage);
	if (usage == 0) {
		Aeron_LogError("aeron", "Unsupported Aeron buffer usage 0x%08x", desc->usage);
		return NULL;
	}

	buffer = (AeronBuffer*)SDL_calloc(1, sizeof(*buffer));
	if (!buffer) {
		Aeron_SetRenderError("Could not allocate the %u-byte Aeron buffer wrapper", desc->size);
		return NULL;
	}

	SDL_zero(buffer_info);
	buffer_info.usage = usage;
	buffer_info.size  = desc->size;

	SDL_ClearError();
	buffer->buffer = SDL_CreateGPUBuffer(g_aeron.gpu_device, &buffer_info);
	if (!buffer->buffer) {
		const char* error = SDL_GetError();
		Aeron_SetRenderError("SDL_CreateGPUBuffer failed for %u bytes usage 0x%08x: %s", desc->size,
							 desc->usage, error && error[0] ? error : "<no SDL error provided>");
		SDL_free(buffer);
		return NULL;
	}
	AeronGpuDebug_NameBuffer(g_aeron.gpu_device, buffer->buffer, desc->debug_name);

	buffer->size         = desc->size;
	buffer->usage        = desc->usage;
	buffer->memory_usage = desc->memory_usage;
	return buffer;
}

void Aeron_DestroyBuffer(AeronBuffer* buffer) {
	if (!buffer) {
		return;
	}

	if (buffer->buffer) {
		SDL_ReleaseGPUBuffer(g_aeron.gpu_device, buffer->buffer);
		buffer->buffer = NULL;
	}

	SDL_free(buffer);
}

int Aeron_UploadBufferData(AeronBuffer* buffer, uint32_t offset, const void* data, uint32_t size) {
	AeronCommandBuffer* command_buffer;
	int                 staged;

	command_buffer = Aeron_AcquireCommandBuffer();
	if (!command_buffer) {
		return 0;
	}
	command_buffer->immediate_upload = 1;
	staged                           = Aeron_UploadBufferDataCmd(command_buffer, buffer, offset, data, size);
	if (!staged) {
		Aeron_CancelCommandBuffer(command_buffer);
		return 0;
	}
	return Aeron_SubmitCommandBuffer(command_buffer);
}

int Aeron_UploadBufferDataCmd(AeronCommandBuffer* command_buffer, AeronBuffer* buffer, uint32_t offset,
							  const void* data, uint32_t size) {
	const AeronBufferUploadDesc upload = {
		.buffer = buffer,
		.offset = offset,
		.data   = data,
		.size   = size,
	};
	return Aeron_UploadBufferBatchCmd(command_buffer, &upload, 1);
}

int Aeron_UploadBufferBatchCmd(AeronCommandBuffer* command_buffer, const AeronBufferUploadDesc* uploads,
							   uint32_t upload_count) {
	return Aeron_UploadBufferBatchAndDownloadCmd(command_buffer, uploads, upload_count, NULL, NULL);
}

int Aeron_UploadBufferBatchAndDownloadCmd(AeronCommandBuffer* command_buffer, const AeronBufferUploadDesc* uploads,
										  uint32_t upload_count, AeronBuffer* download, AeronBufferReadback* readback) {
	SDL_GPUCopyPass*   copy_pass;
	AeronUploadSlice   slice;
	uint32_t           transfer_size;
	uint32_t           transfer_offset;
	uint32_t           i;
	AeronReadbackSlot* readback_slot = NULL;

	if (!g_aeron.gpu_device || !command_buffer || !command_buffer->command_buffer || command_buffer->failed ||
		!uploads || upload_count == 0) {
		return 0;
	}
	if (download || readback) {
		int failed = 0;
		if (!download || !readback || download->size < readback->size) {
			Aeron_SetRenderError("Invalid buffer readback");
			return 0;
		}
		readback_slot = Aeron_ReadbackSlotForDownload(command_buffer, readback, &failed);
		if (failed) {
			return 0;
		}
	}
	if (!command_buffer->owns_wrapper || command_buffer->compute_pass_active ||
		command_buffer->render_pass_active) {
		Aeron_CommandBufferFail(
			command_buffer,
			"Buffer uploads require an owned command buffer with no active render or compute pass");
		return 0;
	}

	transfer_size = 0;
	for (i = 0; i < upload_count; ++i) {
		const AeronBufferUploadDesc* upload = &uploads[i];
		uint32_t                     aligned_offset;

		if (!upload->buffer || !upload->buffer->buffer || !upload->data || upload->size == 0 ||
			upload->offset > upload->buffer->size || upload->size > upload->buffer->size - upload->offset) {
			Aeron_CommandBufferFail(command_buffer, "Invalid buffer upload descriptor at batch index %u", i);
			return 0;
		}
		if (!Aeron_AlignUploadOffset(transfer_size, 16u, &aligned_offset)) {
			Aeron_CommandBufferMarkFailed(command_buffer);
			return 0;
		}
		if (upload->size > UINT32_MAX - aligned_offset) {
			Aeron_CommandBufferMarkFailed(command_buffer);
			return 0;
		}
		transfer_size = aligned_offset + upload->size;
	}

	if (!Aeron_CommandBufferBeginUploadSlice(command_buffer, transfer_size, 16u, &slice)) {
		return 0;
	}
	transfer_offset = 0;
	for (i = 0; i < upload_count; ++i) {
		(void)Aeron_AlignUploadOffset(transfer_offset, 16u, &transfer_offset);
		SDL_memcpy(slice.mapped + transfer_offset, uploads[i].data, uploads[i].size);
		transfer_offset += uploads[i].size;
	}
	Aeron_CommandBufferEndUploadSlice(command_buffer, &slice, 1);

	AeronGpuDebug_Push(command_buffer->command_buffer, "Batched buffer upload");
	SDL_ClearError();
	copy_pass = SDL_BeginGPUCopyPass(command_buffer->command_buffer);
	if (!copy_pass) {
		const char* error = SDL_GetError();
		AeronGpuDebug_Pop(command_buffer->command_buffer);
		Aeron_CommandBufferFail(command_buffer, "SDL_BeginGPUCopyPass failed for batched buffer upload: %s",
								error && error[0] ? error : "<no SDL error provided>");
		return 0;
	}

	transfer_offset = 0;
	for (i = 0; i < upload_count; ++i) {
		SDL_GPUTransferBufferLocation source;
		SDL_GPUBufferRegion           destination;
		int                           cycle;

		(void)Aeron_AlignUploadOffset(transfer_offset, 16u, &transfer_offset);
		SDL_zero(source);
		source.transfer_buffer = slice.chunk->transfer;
		source.offset          = slice.offset + transfer_offset;
		SDL_zero(destination);
		destination.buffer = uploads[i].buffer->buffer;
		destination.offset = uploads[i].offset;
		destination.size   = uploads[i].size;

		if (!Aeron_CommandBufferResolveCycle(command_buffer, uploads[i].buffer, 0,
											 uploads[i].buffer->memory_usage == AERON_MEMORY_USAGE_DYNAMIC,
											 &cycle)) {
			SDL_EndGPUCopyPass(copy_pass);
			AeronGpuDebug_Pop(command_buffer->command_buffer);
			return 0;
		}
		SDL_UploadToGPUBuffer(copy_pass, &source, &destination, cycle);
		transfer_offset += uploads[i].size;
	}
	if (readback_slot) {
		Aeron_RecordReadbackCopy(command_buffer, copy_pass, download, readback, readback_slot);
	}
	SDL_EndGPUCopyPass(copy_pass);
	AeronGpuDebug_Pop(command_buffer->command_buffer);
	command_buffer->upload_copy_count += upload_count;
	command_buffer->upload_buffer_copy_count += upload_count;
	command_buffer->upload_copy_pass_count++;
	g_aeron.render_data_stats.buffer_copy_count += upload_count;
	g_aeron.render_data_stats.upload_copy_pass_count++;
	for (i = 0; i < upload_count; ++i) {
		if (uploads[i].size > command_buffer->largest_upload_bytes) {
			command_buffer->largest_upload_bytes = uploads[i].size;
		}
		if (uploads[i].size > g_aeron.render_data_stats.largest_upload_bytes) {
			g_aeron.render_data_stats.largest_upload_bytes = uploads[i].size;
		}
		Aeron_RecordStorageUpload(uploads[i].buffer, uploads[i].size);
	}
	return 1;
}

/* The SDL texture type `desc` creates and its layer count or depth (cube
 * arrays: 6 per cube). Returns 0 for a 3D texture with cube faces or
 * layers. */
static int Aeron_TextureDescType(const AeronTextureDesc* desc, SDL_GPUTextureType* type, uint32_t* layers) {
	if (desc->depth > 0) {
		*type   = SDL_GPU_TEXTURETYPE_3D;
		*layers = (uint32_t)desc->depth;
		return !desc->cube && desc->layer_count <= 0;
	}
	if (desc->cube) {
		*type   = desc->layer_count > 0 ? SDL_GPU_TEXTURETYPE_CUBE_ARRAY : SDL_GPU_TEXTURETYPE_CUBE;
		*layers = desc->layer_count > 0 ? 6u * (uint32_t)desc->layer_count : 6u;
		return desc->layer_count <= INT_MAX / 6;
	}
	*type   = desc->layer_count > 0 ? SDL_GPU_TEXTURETYPE_2D_ARRAY : SDL_GPU_TEXTURETYPE_2D;
	*layers = desc->layer_count > 0 ? (uint32_t)desc->layer_count : 1u;
	return 1;
}

AeronTexture* Aeron_CreateTexture(const AeronTextureDesc* desc) {
	SDL_GPUTextureCreateInfo texture_info;
	SDL_GPUTextureFormat     format;
	SDL_GPUTextureUsageFlags usage;
	AeronTexture*            texture;
	int                      mip_count;

	if (!g_aeron.gpu_device || !desc || desc->width <= 0 || desc->height <= 0 || desc->usage == 0) {
		return NULL;
	}

	format = Aeron_ToSdlTextureFormat(desc->format);
	usage  = Aeron_ToSdlTextureUsage(desc->usage);
	if (format == SDL_GPU_TEXTUREFORMAT_INVALID || usage == 0) {
		Aeron_LogError("aeron", "Unsupported Aeron texture %dx%d format %d usage 0x%08x", desc->width,
					   desc->height, desc->format, desc->usage);
		return NULL;
	}

	if ((desc->usage & AERON_TEXTURE_USAGE_DEPTH_TARGET) != 0 && !Aeron_IsDepthTextureFormat(desc->format)) {
		return NULL;
	}
	if ((desc->usage & AERON_TEXTURE_USAGE_COLOR_TARGET) != 0 && !Aeron_IsColorTextureFormat(desc->format)) {
		return NULL;
	}

	mip_count = desc->mip_count > 0 ? desc->mip_count : 1;
	texture   = (AeronTexture*)SDL_calloc(1, sizeof(*texture));
	if (!texture) {
		Aeron_SetRenderError("Could not allocate the %dx%d Aeron texture wrapper", desc->width, desc->height);
		return NULL;
	}

	SDL_zero(texture_info);
	uint32_t layers_or_depth;
	if (!Aeron_TextureDescType(desc, &texture_info.type, &layers_or_depth)) {
		Aeron_SetRenderError("A 3D texture cannot have cube faces or layers");
		SDL_free(texture);
		return NULL;
	}
	texture_info.format               = format;
	texture_info.usage                = usage;
	texture_info.width                = (uint32_t)desc->width;
	texture_info.height               = (uint32_t)desc->height;
	texture_info.layer_count_or_depth = layers_or_depth;
	texture_info.num_levels           = (uint32_t)mip_count;
	texture_info.sample_count         = SDL_GPU_SAMPLECOUNT_1;

	SDL_ClearError();
	texture->texture = SDL_CreateGPUTexture(g_aeron.gpu_device, &texture_info);
	if (!texture->texture) {
		const char* error = SDL_GetError();
		Aeron_SetRenderError("SDL_CreateGPUTexture failed for texture %dx%d format %d usage 0x%08x: %s",
							 desc->width, desc->height, desc->format, desc->usage,
							 error && error[0] ? error : "<no SDL error provided>");
		SDL_free(texture);
		return NULL;
	}
	AeronGpuDebug_NameTexture(g_aeron.gpu_device, texture->texture, desc->debug_name);
	Aeron_TrackLiveTexture(texture, desc->debug_name);

	texture->width        = desc->width;
	texture->height       = desc->height;
	texture->mip_count    = mip_count;
	texture->layer_count  = desc->depth > 0 ? 1 : (int)layers_or_depth;
	texture->depth        = desc->depth > 0 ? desc->depth : 0;
	texture->format       = desc->format;
	texture->usage        = desc->usage;
	texture->sample_count = AERON_SAMPLE_COUNT_1;
	texture->owned        = 1;
	return texture;
}

void Aeron_DestroyTexture(AeronTexture* texture) {
	int i;

	if (!texture || !texture->owned) {
		return;
	}

	for (i = 0; i < g_aeron.render_layer_count; ++i) {
		AeronRenderLayer* layer = &g_aeron.render_layers[i];
		if (layer->kind == AERON_RENDER_LAYER_TEXTURE && layer->u.texture.texture == texture) {
			layer->kind = AERON_RENDER_LAYER_NONE;
		}
	}

	Aeron_UntrackLiveTexture(texture);
	if (texture->texture) {
		SDL_ReleaseGPUTexture(g_aeron.gpu_device, texture->texture);
		texture->texture = NULL;
	}

	SDL_free(texture);
}

static int Aeron_ValidateTextureUpload(const AeronTextureUploadDesc* desc, uint32_t* out_size,
									   SDL_PixelFormat* out_format) {
	uint64_t        transfer_size;
	SDL_PixelFormat upload_format;
	int             bytes_per_pixel;
	int             mip_width;
	int             mip_height;

	if (!desc || !out_size || !out_format || !desc->texture || !desc->texture->texture ||
		(!desc->pixels && !desc->raw_data) || desc->width <= 0 || desc->height <= 0 || desc->mip_level < 0 ||
		desc->mip_level >= desc->texture->mip_count || desc->layer < 0 ||
		desc->layer >= desc->texture->layer_count || desc->x < 0 || desc->y < 0 ||
		(desc->texture->usage & AERON_TEXTURE_USAGE_TRANSFER_DST) == 0) {
		return 0;
	}
	mip_width  = desc->texture->width >> desc->mip_level;
	mip_height = desc->texture->height >> desc->mip_level;
	if (mip_width < 1) {
		mip_width = 1;
	}
	if (mip_height < 1) {
		mip_height = 1;
	}
	if (desc->x > mip_width || desc->width > mip_width - desc->x || desc->y > mip_height ||
		desc->height > mip_height - desc->y) {
		return 0;
	}
	/* 3D slices: z..z+slices within the mip's depth, raw bytes for more
	 * than one; other textures take one slice at z 0. */
	const int slices = desc->depth > 0 ? desc->depth : 1;
	if (desc->texture->depth > 0) {
		int mip_depth = desc->texture->depth >> desc->mip_level;
		if (mip_depth < 1) {
			mip_depth = 1;
		}
		if (desc->z < 0 || desc->z > mip_depth || slices > mip_depth - desc->z ||
			(slices > 1 && !desc->raw_data)) {
			return 0;
		}
	} else if (desc->z != 0 || slices != 1) {
		return 0;
	}

	upload_format = SDL_PIXELFORMAT_UNKNOWN;
	if (desc->raw_data) {
		if (desc->raw_size == 0) {
			return 0;
		}
		transfer_size = desc->raw_size;
	} else {
		if (desc->pitch <= 0) {
			return 0;
		}
		upload_format = Aeron_SdlPixelFormatForTextureUpload(desc->texture->format);
		if (upload_format == SDL_PIXELFORMAT_UNKNOWN) {
			return 0;
		}
		bytes_per_pixel = Aeron_PixelFormatBytesPerPixel(desc->pixel_format);
		if (!bytes_per_pixel || desc->width > INT_MAX / bytes_per_pixel ||
			desc->pitch < desc->width * bytes_per_pixel) {
			return 0;
		}
		transfer_size = (uint64_t)desc->width * (uint64_t)desc->height * 4u;
	}
	if (transfer_size == 0 || transfer_size > UINT32_MAX) {
		return 0;
	}
	*out_size   = (uint32_t)transfer_size;
	*out_format = upload_format;
	return 1;
}

int Aeron_UploadTextureBatchCmd(AeronCommandBuffer* command_buffer, const AeronTextureUploadDesc* uploads,
								uint32_t upload_count) {
	SDL_GPUCopyPass* copy_pass;
	AeronUploadSlice slice;
	uint32_t         transfer_size;
	uint32_t         transfer_offset;
	uint32_t         i;

	if (!g_aeron.gpu_device || !command_buffer || !command_buffer->command_buffer || command_buffer->failed ||
		!uploads || upload_count == 0) {
		return 0;
	}
	if (!command_buffer->owns_wrapper || command_buffer->compute_pass_active ||
		command_buffer->render_pass_active) {
		Aeron_CommandBufferFail(
			command_buffer,
			"Texture uploads require an owned command buffer with no active render or compute pass");
		return 0;
	}
	transfer_size = 0;
	for (i = 0; i < upload_count; ++i) {
		uint32_t        upload_size;
		uint32_t        aligned_offset;
		SDL_PixelFormat upload_format;
		if (!Aeron_ValidateTextureUpload(&uploads[i], &upload_size, &upload_format) ||
			!Aeron_AlignUploadOffset(transfer_size, 16u, &aligned_offset) ||
			upload_size > UINT32_MAX - aligned_offset) {
			Aeron_CommandBufferFail(command_buffer, "Invalid texture upload descriptor at batch index %u", i);
			return 0;
		}
		transfer_size = aligned_offset + upload_size;
	}
	if (!Aeron_CommandBufferBeginUploadSlice(command_buffer, transfer_size, 16u, &slice)) {
		return 0;
	}

	transfer_offset = 0;
	for (i = 0; i < upload_count; ++i) {
		const AeronTextureUploadDesc* upload = &uploads[i];
		uint32_t                      upload_size;
		SDL_PixelFormat               upload_format;
		(void)Aeron_ValidateTextureUpload(upload, &upload_size, &upload_format);
		(void)Aeron_AlignUploadOffset(transfer_offset, 16u, &transfer_offset);
		if (upload->raw_data) {
			SDL_memcpy(slice.mapped + transfer_offset, upload->raw_data, upload_size);
		} else if (!Aeron_ConvertTextureUploadToGpuPixels(slice.mapped + transfer_offset, upload,
														  upload_format)) {
			Aeron_CommandBufferEndUploadSlice(command_buffer, &slice, 0);
			Aeron_CommandBufferFail(command_buffer, "Texture pixel conversion failed at batch index %u", i);
			return 0;
		}
		transfer_offset += upload_size;
	}
	Aeron_CommandBufferEndUploadSlice(command_buffer, &slice, 1);

	AeronGpuDebug_Push(command_buffer->command_buffer, "Batched texture upload");
	SDL_ClearError();
	copy_pass = SDL_BeginGPUCopyPass(command_buffer->command_buffer);
	if (!copy_pass) {
		const char* error = SDL_GetError();
		AeronGpuDebug_Pop(command_buffer->command_buffer);
		Aeron_CommandBufferFail(command_buffer, "SDL_BeginGPUCopyPass failed for batched texture upload: %s",
								error && error[0] ? error : "<no SDL error provided>");
		return 0;
	}

	transfer_offset = 0;
	for (i = 0; i < upload_count; ++i) {
		const AeronTextureUploadDesc* upload = &uploads[i];
		SDL_GPUTextureTransferInfo    source;
		SDL_GPUTextureRegion          destination;
		uint32_t                      upload_size;
		SDL_PixelFormat               upload_format;

		(void)Aeron_ValidateTextureUpload(upload, &upload_size, &upload_format);
		(void)Aeron_AlignUploadOffset(transfer_offset, 16u, &transfer_offset);
		SDL_zero(source);
		source.transfer_buffer = slice.chunk->transfer;
		source.offset          = slice.offset + transfer_offset;
		source.pixels_per_row  = upload->raw_data ? 0u : (uint32_t)upload->width;
		source.rows_per_layer  = upload->raw_data ? 0u : (uint32_t)upload->height;
		SDL_zero(destination);
		destination.texture   = upload->texture->texture;
		destination.mip_level = (uint32_t)upload->mip_level;
		destination.layer     = (uint32_t)upload->layer;
		destination.x         = (uint32_t)upload->x;
		destination.y         = (uint32_t)upload->y;
		destination.z         = (uint32_t)upload->z;
		destination.w         = (uint32_t)upload->width;
		destination.h         = (uint32_t)upload->height;
		destination.d         = upload->depth > 0 ? (uint32_t)upload->depth : 1u;
		if (g_aeron.upload_whole_blocks && Aeron_IsCompressedTextureFormat(upload->texture->format)) {
			/* A region that ends at the edge of a level ends in partial blocks
			 * when the level's size isn't a multiple of 4. The data has the
			 * whole blocks. */
			destination.w = (destination.w + 3u) & ~3u;
			destination.h = (destination.h + 3u) & ~3u;
		}
		int cycle;
		if (!Aeron_CommandBufferResolveCycle(command_buffer, upload->texture, 1, upload->cycle != 0,
											 &cycle)) {
			SDL_EndGPUCopyPass(copy_pass);
			AeronGpuDebug_Pop(command_buffer->command_buffer);
			return 0;
		}
		SDL_UploadToGPUTexture(copy_pass, &source, &destination, cycle);
		transfer_offset += upload_size;
	}
	SDL_EndGPUCopyPass(copy_pass);
	AeronGpuDebug_Pop(command_buffer->command_buffer);
	command_buffer->upload_copy_count += upload_count;
	command_buffer->upload_texture_copy_count += upload_count;
	command_buffer->upload_copy_pass_count++;
	g_aeron.render_data_stats.texture_copy_count += upload_count;
	g_aeron.render_data_stats.upload_copy_pass_count++;
	for (i = 0; i < upload_count; ++i) {
		uint32_t        upload_size;
		SDL_PixelFormat upload_format;
		(void)Aeron_ValidateTextureUpload(&uploads[i], &upload_size, &upload_format);
		if (upload_size > command_buffer->largest_upload_bytes) {
			command_buffer->largest_upload_bytes = upload_size;
		}
		if (upload_size > g_aeron.render_data_stats.largest_upload_bytes) {
			g_aeron.render_data_stats.largest_upload_bytes = upload_size;
		}
	}
	return 1;
}

int Aeron_UploadTextureDataCmd(AeronCommandBuffer* command_buffer, const AeronTextureUploadDesc* desc) {
	return Aeron_UploadTextureBatchCmd(command_buffer, desc, 1);
}

/* ===== Staging buffers ============================================== */

struct AeronStagingBuffer {
	SDL_GPUTransferBuffer* transfer;
	uint32_t               size;
	int                    mapped;
};

AeronStagingBuffer* Aeron_CreateStagingBuffer(uint32_t size, const char* debug_name) {
	SDL_GPUTransferBufferCreateInfo info;
	AeronStagingBuffer*             buffer;

	(void)debug_name;
	if (!g_aeron.gpu_device || size == 0) {
		return NULL;
	}
	buffer = (AeronStagingBuffer*)SDL_calloc(1, sizeof(*buffer));
	if (!buffer) {
		return NULL;
	}
	SDL_zero(info);
	info.usage       = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
	info.size        = size;
	buffer->transfer = SDL_CreateGPUTransferBuffer(g_aeron.gpu_device, &info);
	if (!buffer->transfer) {
		Aeron_SetRenderError("SDL_CreateGPUTransferBuffer failed for a %u-byte staging buffer: %s", size,
							 SDL_GetError());
		SDL_free(buffer);
		return NULL;
	}
	buffer->size = size;
	return buffer;
}

void Aeron_DestroyStagingBuffer(AeronStagingBuffer* buffer) {
	if (!buffer) {
		return;
	}
	if (g_aeron.gpu_device) {
		if (buffer->mapped) {
			SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, buffer->transfer);
		}
		/* SDL defers the release until the GPU no longer reads it. */
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, buffer->transfer);
	}
	SDL_free(buffer);
}

void* Aeron_MapStagingBuffer(AeronStagingBuffer* buffer) {
	void* mapped;

	if (!g_aeron.gpu_device || !buffer || buffer->mapped) {
		return NULL;
	}
	/* Cycling gives fresh memory when a submitted copy may still read it. */
	mapped = SDL_MapGPUTransferBuffer(g_aeron.gpu_device, buffer->transfer, true);
	if (!mapped) {
		Aeron_SetRenderError("SDL_MapGPUTransferBuffer failed for a staging buffer: %s", SDL_GetError());
		return NULL;
	}
	buffer->mapped = 1;
	return mapped;
}

void Aeron_UnmapStagingBuffer(AeronStagingBuffer* buffer) {
	if (!g_aeron.gpu_device || !buffer || !buffer->mapped) {
		return;
	}
	SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, buffer->transfer);
	buffer->mapped = 0;
}

/* The bytes a staged copy reads, or 0 if the copy isn't valid. */
static uint64_t Aeron_StagedCopySize(const AeronStagedTextureCopy* copy) {
	const AeronTexture* texture = copy->texture;
	int                 mip_width, mip_height, mip_depth, depth;
	uint32_t            row_length, rows, block, block_bytes;

	if (!texture || !texture->texture || (texture->usage & AERON_TEXTURE_USAGE_TRANSFER_DST) == 0 ||
		copy->mip_level < 0 || copy->mip_level >= texture->mip_count || copy->layer < 0 ||
		copy->layer >= texture->layer_count || copy->x < 0 || copy->y < 0 || copy->z < 0 || copy->width <= 0 ||
		copy->height <= 0 || copy->depth < 0) {
		return 0;
	}
	mip_width  = SDL_max(texture->width >> copy->mip_level, 1);
	mip_height = SDL_max(texture->height >> copy->mip_level, 1);
	mip_depth  = texture->depth > 0 ? SDL_max(texture->depth >> copy->mip_level, 1) : 1;
	depth      = copy->depth > 0 ? copy->depth : 1;
	if (copy->x > mip_width || copy->width > mip_width - copy->x || copy->y > mip_height ||
		copy->height > mip_height - copy->y || copy->z > mip_depth || depth > mip_depth - copy->z) {
		return 0;
	}
	row_length = copy->row_length ? copy->row_length : (uint32_t)copy->width;
	rows       = copy->rows_per_slice ? copy->rows_per_slice : (uint32_t)copy->height;
	if (row_length < (uint32_t)copy->width || rows < (uint32_t)copy->height) {
		return 0;
	}
	block       = Aeron_IsCompressedTextureFormat(texture->format) ? 4u : 1u;
	block_bytes = SDL_GPUTextureFormatTexelBlockSize(Aeron_ToSdlTextureFormat(texture->format));
	if (block_bytes == 0) {
		return 0;
	}
	/* the bytes read: whole slices, then the region's rows of the last one */
	const uint64_t row_bytes = (uint64_t)((row_length + block - 1u) / block) * block_bytes;
	return row_bytes * ((rows + block - 1u) / block) * (uint64_t)(depth - 1) +
		   row_bytes * (((uint32_t)copy->height + block - 1u) / block);
}

int Aeron_UploadTextureFromStagingCmd(AeronCommandBuffer* command_buffer, const AeronStagedTextureCopy* copies,
									  uint32_t copy_count) {
	SDL_GPUCopyPass* copy_pass;
	uint32_t         i;

	if (!g_aeron.gpu_device || !command_buffer || !command_buffer->command_buffer || command_buffer->failed ||
		!copies || copy_count == 0) {
		return 0;
	}
	if (!command_buffer->owns_wrapper || command_buffer->compute_pass_active ||
		command_buffer->render_pass_active) {
		Aeron_CommandBufferFail(command_buffer,
								"Staged texture copies need an owned command buffer with no open pass");
		return 0;
	}
	for (i = 0; i < copy_count; ++i) {
		const AeronStagingBuffer* buffer = copies[i].buffer;
		const uint64_t            size   = Aeron_StagedCopySize(&copies[i]);
		if (!buffer || buffer->mapped || size == 0 || copies[i].offset > buffer->size ||
			size > buffer->size - copies[i].offset) {
			Aeron_CommandBufferFail(command_buffer, "Invalid staged texture copy at index %u", i);
			return 0;
		}
	}
	AeronGpuDebug_Push(command_buffer->command_buffer, "Staged texture copies");
	SDL_ClearError();
	copy_pass = SDL_BeginGPUCopyPass(command_buffer->command_buffer);
	if (!copy_pass) {
		const char* error = SDL_GetError();
		AeronGpuDebug_Pop(command_buffer->command_buffer);
		Aeron_CommandBufferFail(command_buffer, "SDL_BeginGPUCopyPass failed for staged texture copies: %s",
								error && error[0] ? error : "<no SDL error provided>");
		return 0;
	}
	for (i = 0; i < copy_count; ++i) {
		const AeronStagedTextureCopy* copy = &copies[i];
		SDL_GPUTextureTransferInfo    source;
		SDL_GPUTextureRegion          destination;
		int                           cycle;

		SDL_zero(source);
		source.transfer_buffer = copy->buffer->transfer;
		source.offset          = copy->offset;
		source.pixels_per_row  = copy->row_length;
		source.rows_per_layer  = copy->rows_per_slice;
		SDL_zero(destination);
		destination.texture   = copy->texture->texture;
		destination.mip_level = (uint32_t)copy->mip_level;
		destination.layer     = (uint32_t)copy->layer;
		destination.x         = (uint32_t)copy->x;
		destination.y         = (uint32_t)copy->y;
		destination.z         = (uint32_t)copy->z;
		destination.w         = (uint32_t)copy->width;
		destination.h         = (uint32_t)copy->height;
		destination.d         = copy->depth > 0 ? (uint32_t)copy->depth : 1u;
		if (g_aeron.upload_whole_blocks && Aeron_IsCompressedTextureFormat(copy->texture->format)) {
			/* As in Aeron_UploadTextureBatchCmd: whole blocks at a level's edge. */
			destination.w = (destination.w + 3u) & ~3u;
			destination.h = (destination.h + 3u) & ~3u;
		}
		/* Regions of a texture other copies may also update: never cycled. */
		if (!Aeron_CommandBufferResolveCycle(command_buffer, copy->texture, 1, 0, &cycle)) {
			SDL_EndGPUCopyPass(copy_pass);
			AeronGpuDebug_Pop(command_buffer->command_buffer);
			return 0;
		}
		SDL_UploadToGPUTexture(copy_pass, &source, &destination, cycle);
	}
	SDL_EndGPUCopyPass(copy_pass);
	AeronGpuDebug_Pop(command_buffer->command_buffer);
	command_buffer->upload_copy_count += copy_count;
	command_buffer->upload_copy_pass_count++;
	g_aeron.render_data_stats.upload_copy_pass_count++;
	return 1;
}

int Aeron_UploadTextureData(const AeronTextureUploadDesc* desc) {
	AeronCommandBuffer* command_buffer;
	int                 staged;

	command_buffer = Aeron_AcquireCommandBuffer();
	if (!command_buffer) {
		return 0;
	}
	command_buffer->immediate_upload = 1;
	staged                           = Aeron_UploadTextureDataCmd(command_buffer, desc);
	if (!staged) {
		Aeron_CancelCommandBuffer(command_buffer);
		return 0;
	}
	return Aeron_SubmitCommandBuffer(command_buffer);
}

AeronSampler* Aeron_CreateSampler(const AeronSamplerDesc* desc) {
	SDL_GPUSamplerCreateInfo sampler_info;
	AeronSampler*            sampler;

	if (!g_aeron.gpu_device || !desc) {
		return NULL;
	}

	sampler = (AeronSampler*)SDL_calloc(1, sizeof(*sampler));
	if (!sampler) {
		return NULL;
	}
	sampler->desc = *desc;

	SDL_zero(sampler_info);
	sampler_info.min_filter        = Aeron_ToSdlFilter(desc->min_filter);
	sampler_info.mag_filter        = Aeron_ToSdlFilter(desc->mag_filter);
	sampler_info.mipmap_mode       = Aeron_ToSdlMipFilter(desc->mip_filter);
	sampler_info.address_mode_u    = Aeron_ToSdlAddressMode(desc->address_u);
	sampler_info.address_mode_v    = Aeron_ToSdlAddressMode(desc->address_v);
	sampler_info.address_mode_w    = Aeron_ToSdlAddressMode(desc->address_w);
	sampler_info.mip_lod_bias      = desc->mip_lod_bias;
	sampler_info.min_lod           = desc->min_lod;
	sampler_info.max_lod           = desc->max_lod;
	sampler_info.enable_anisotropy = desc->enable_anisotropy != 0;
	sampler_info.max_anisotropy    = desc->enable_anisotropy != 0 ? desc->max_anisotropy : 0.0f;
	sampler_info.enable_compare    = desc->enable_compare != 0;
	sampler_info.compare_op        = Aeron_ToSdlCompareOp(desc->compare);

	sampler->sampler = SDL_CreateGPUSampler(g_aeron.gpu_device, &sampler_info);
	if (!sampler->sampler) {
		Aeron_SetRenderError("SDL_CreateGPUSampler failed: %s", SDL_GetError());
		SDL_free(sampler);
		return NULL;
	}

	return sampler;
}

int Aeron_SamplerGetDesc(const AeronSampler* sampler, AeronSamplerDesc* desc) {
	if (!sampler || !desc) {
		return 0;
	}
	*desc = sampler->desc;
	return 1;
}

void Aeron_DestroySampler(AeronSampler* sampler) {
	if (!sampler) {
		return;
	}

	if (sampler->sampler) {
		SDL_ReleaseGPUSampler(g_aeron.gpu_device, sampler->sampler);
		sampler->sampler = NULL;
	}

	SDL_free(sampler);
}

/* The shared shaders and pipelines. Scenes create the same ones, so a new
 * scene finds them here instead of compiling them again. */
static AeronShader*           g_shaders;
static AeronGraphicsPipeline* g_graphicsPipelines;
static AeronComputePipeline*  g_computePipelines;
static uint64_t               g_shaderSerial;

/* FNV-1a. */
static uint64_t Aeron_HashKey(const uint8_t* key, size_t size) {
	uint64_t hash = 14695981039346656037ull;
	for (size_t i = 0; i < size; ++i) {
		hash = (hash ^ key[i]) * 1099511628211ull;
	}
	return hash;
}

/* Appends `size` bytes to a key; with a NULL key, only counts them. */
static void Aeron_AppendKey(uint8_t* key, size_t* used, const void* data, size_t size) {
	if (key && size) {
		SDL_memcpy(key + *used, data, size);
	}
	*used += size;
}

AeronShader* Aeron_CreateShader(const AeronShaderDesc* desc) {
	const AeronShaderFormatInfo* format_info;
	AeronShader*                 shader;

	if (!g_aeron.gpu_device || !desc || !desc->name || desc->stage == AERON_SHADER_STAGE_COMPUTE) {
		return NULL;
	}

	for (shader = g_shaders; shader; shader = shader->next) {
		if (shader->stage == desc->stage && shader->sampler_count == desc->sampler_count &&
			shader->uniform_buffer_count == desc->uniform_buffer_count &&
			shader->storage_buffer_count == desc->storage_buffer_count &&
			shader->storage_texture_count == desc->storage_texture_count &&
			SDL_strcmp(shader->name, desc->name) == 0) {
			shader->users++;
			return shader;
		}
	}

	format_info = Aeron_SelectShaderFormat();
	if (!format_info) {
		Aeron_SetRenderError("GPU backend does not support Aeron compiled shader formats");
		return NULL;
	}

	shader = (AeronShader*)SDL_calloc(1, sizeof(*shader));
	if (!shader) {
		return NULL;
	}
	shader->name = SDL_strdup(desc->name);
	if (!shader->name) {
		SDL_free(shader);
		return NULL;
	}

	shader->shader =
		Aeron_LoadShader(desc->name, Aeron_ToSdlShaderStage(desc->stage), format_info, desc->sampler_count,
						 desc->uniform_buffer_count, desc->storage_buffer_count, desc->storage_texture_count);
	if (!shader->shader) {
		SDL_free(shader->name);
		SDL_free(shader);
		return NULL;
	}

	shader->stage                = desc->stage;
	shader->sampler_count        = desc->sampler_count;
	shader->uniform_buffer_count = desc->uniform_buffer_count;
	shader->storage_buffer_count  = desc->storage_buffer_count;
	shader->storage_texture_count = desc->storage_texture_count;
	shader->serial               = ++g_shaderSerial;
	shader->users                = 1;
	shader->next                 = g_shaders;
	g_shaders                    = shader;
	return shader;
}

void Aeron_DestroyShader(AeronShader* shader) {
	if (!shader || --shader->users > 0) {
		return;
	}

	for (AeronShader** link = &g_shaders; *link; link = &(*link)->next) {
		if (*link == shader) {
			*link = shader->next;
			break;
		}
	}
	if (shader->shader) {
		SDL_ReleaseGPUShader(g_aeron.gpu_device, shader->shader);
		shader->shader = NULL;
	}

	SDL_free(shader->name);
	SDL_free(shader);
}

static AeronComputePipeline* Aeron_BuildComputePipeline(const AeronComputePipelineDesc* desc) {
	const AeronShaderFormatInfo*     format_info;
	SDL_GPUComputePipelineCreateInfo create_info;
	AeronComputePipeline*            pipeline;
	char                             path[AERON_MAX_PATH];
	size_t                           code_size;
	Uint8*                           code;

	if (!g_aeron.gpu_device || !desc || !desc->name || desc->thread_count_x == 0 ||
		desc->thread_count_y == 0 || desc->thread_count_z == 0) {
		return NULL;
	}

	format_info = Aeron_SelectShaderFormat();
	if (!format_info) {
		return NULL;
	}

	/* The key: the counts, then the name and the entry point. */
	const uint32_t counts[9]  = { desc->sampler_count,
								  desc->readonly_storage_texture_count,
								  desc->readonly_storage_buffer_count,
								  desc->readwrite_storage_texture_count,
								  desc->readwrite_storage_buffer_count,
								  desc->uniform_buffer_count,
								  desc->thread_count_x,
								  desc->thread_count_y,
								  desc->thread_count_z };
	const char*    entrypoint = desc->entrypoint ? desc->entrypoint : format_info->entrypoint;
	size_t         key_size   = 0;
	Aeron_AppendKey(NULL, &key_size, counts, sizeof counts);
	Aeron_AppendKey(NULL, &key_size, desc->name, SDL_strlen(desc->name) + 1);
	Aeron_AppendKey(NULL, &key_size, entrypoint, SDL_strlen(entrypoint) + 1);
	uint8_t* key = (uint8_t*)SDL_malloc(key_size);
	if (!key) {
		return NULL;
	}
	key_size = 0;
	Aeron_AppendKey(key, &key_size, counts, sizeof counts);
	Aeron_AppendKey(key, &key_size, desc->name, SDL_strlen(desc->name) + 1);
	Aeron_AppendKey(key, &key_size, entrypoint, SDL_strlen(entrypoint) + 1);
	const uint64_t key_hash = Aeron_HashKey(key, key_size);
	for (pipeline = g_computePipelines; pipeline; pipeline = pipeline->next) {
		if (pipeline->key_hash == key_hash && pipeline->key_size == key_size &&
			SDL_memcmp(pipeline->key, key, key_size) == 0) {
			SDL_free(key);
			pipeline->users++;
			return pipeline;
		}
	}

	code = Aeron_LoadShaderFile(desc->name, format_info->extension, &code_size, path, sizeof(path));
	if (!code) {
		Aeron_SetRenderError("Failed to load %s compute shader '%s': %s", format_info->name, path,
							 SDL_GetError());
		SDL_free(key);
		return NULL;
	}

	SDL_zero(create_info);
	create_info.code_size                      = code_size;
	create_info.code                           = code;
	create_info.entrypoint                     = entrypoint;
	create_info.format                         = format_info->format;
	create_info.num_samplers                   = desc->sampler_count;
	create_info.num_readonly_storage_textures  = desc->readonly_storage_texture_count;
	create_info.num_readonly_storage_buffers   = desc->readonly_storage_buffer_count;
	create_info.num_readwrite_storage_textures = desc->readwrite_storage_texture_count;
	create_info.num_readwrite_storage_buffers  = desc->readwrite_storage_buffer_count;
	create_info.num_uniform_buffers            = desc->uniform_buffer_count;
	create_info.threadcount_x                  = desc->thread_count_x;
	create_info.threadcount_y                  = desc->thread_count_y;
	create_info.threadcount_z                  = desc->thread_count_z;

	pipeline = (AeronComputePipeline*)SDL_calloc(1, sizeof(*pipeline));
	if (!pipeline) {
		SDL_free(code);
		SDL_free(key);
		return NULL;
	}
	pipeline->pipeline = SDL_CreateGPUComputePipeline(g_aeron.gpu_device, &create_info);
	SDL_free(code);
	if (!pipeline->pipeline) {
		Aeron_SetRenderError("SDL_CreateGPUComputePipeline failed for '%s': %s", path, SDL_GetError());
		SDL_free(pipeline);
		SDL_free(key);
		return NULL;
	}
	pipeline->key      = key;
	pipeline->key_size = key_size;
	pipeline->key_hash = key_hash;
	pipeline->users    = 1;
	pipeline->next     = g_computePipelines;
	g_computePipelines = pipeline;
	return pipeline;
}

void Aeron_DestroyComputePipeline(AeronComputePipeline* pipeline) {
	if (!pipeline || --pipeline->users > 0) {
		return;
	}
	for (AeronComputePipeline** link = &g_computePipelines; *link; link = &(*link)->next) {
		if (*link == pipeline) {
			*link = pipeline->next;
			break;
		}
	}
	if (pipeline->pipeline) {
		SDL_ReleaseGPUComputePipeline(g_aeron.gpu_device, pipeline->pipeline);
	}
	SDL_free(pipeline->key);
	SDL_free(pipeline);
}

/* Fills one SDL color-target description from an Aeron format + blend pair. */
static int Aeron_FillColorTargetDesc(SDL_GPUColorTargetDescription* out, AeronTextureFormat format,
									 const AeronBlendStateDesc* blend) {
	SDL_GPUTextureFormat sdl_format;

	sdl_format = Aeron_ToSdlTextureFormat(format);
	if (sdl_format == SDL_GPU_TEXTUREFORMAT_INVALID) {
		return 0;
	}

	SDL_zero(*out);
	out->format = sdl_format;
	if (blend->enabled) {
		out->blend_state.src_color_blendfactor = Aeron_ToSdlBlendFactor(blend->src_color);
		out->blend_state.dst_color_blendfactor = Aeron_ToSdlBlendFactor(blend->dst_color);
		out->blend_state.color_blend_op        = Aeron_ToSdlBlendOp(blend->color_op);
		out->blend_state.src_alpha_blendfactor = Aeron_ToSdlBlendFactor(blend->src_alpha);
		out->blend_state.dst_alpha_blendfactor = Aeron_ToSdlBlendFactor(blend->dst_alpha);
		out->blend_state.alpha_blend_op        = Aeron_ToSdlBlendOp(blend->alpha_op);
		out->blend_state.enable_blend          = true;
	}
	if (blend->color_write_mask_enable) {
		out->blend_state.color_write_mask        = blend->color_write_mask;
		out->blend_state.enable_color_write_mask = true;
	}
	return 1;
}

#define AERON_MAX_COLOR_TARGETS 4

static AeronGraphicsPipeline* Aeron_BuildGraphicsPipeline(const AeronGraphicsPipelineDesc* desc) {
	SDL_GPUVertexBufferDescription*   vertex_buffers;
	SDL_GPUVertexAttribute*           attributes;
	SDL_GPUColorTargetDescription     color_targets[AERON_MAX_COLOR_TARGETS];
	SDL_GPUGraphicsPipelineCreateInfo pipeline_info;
	SDL_GPUTextureFormat              depth_format;
	AeronGraphicsPipeline*            pipeline;
	AeronSampleCount                  sample_count;
	uint32_t                          color_target_count;
	uint32_t                          i;

	if (!g_aeron.gpu_device || !desc || !desc->vertex_shader || !desc->fragment_shader ||
		!desc->vertex_shader->shader || !desc->fragment_shader->shader ||
		desc->vertex_shader->stage != AERON_SHADER_STAGE_VERTEX ||
		desc->fragment_shader->stage != AERON_SHADER_STAGE_FRAGMENT) {
		return NULL;
	}
	sample_count = Aeron_DescSampleCount(desc->sample_count);
	if (!Aeron_IsValidSampleCount(sample_count)) {
		return NULL;
	}

	if (desc->color_target_count > 0) {
		if (!desc->color_targets || desc->color_target_count > AERON_MAX_COLOR_TARGETS) {
			return NULL;
		}
		color_target_count = desc->color_target_count;
		for (i = 0; i < color_target_count; ++i) {
			if (!Aeron_FillColorTargetDesc(&color_targets[i], desc->color_targets[i].format,
										   &desc->color_targets[i].blend)) {
				return NULL;
			}
		}
	} else if (desc->color_format != AERON_TEXTURE_FORMAT_UNKNOWN) {
		if (!Aeron_FillColorTargetDesc(&color_targets[0], desc->color_format, &desc->blend)) {
			return NULL;
		}
		color_target_count = 1;
	} else {
		color_target_count = 0;
	}

	depth_format = Aeron_ToSdlTextureFormat(desc->depth_format);
	if (desc->depth_format != AERON_TEXTURE_FORMAT_UNKNOWN && depth_format == SDL_GPU_TEXTUREFORMAT_INVALID) {
		return NULL;
	}

	vertex_buffers = NULL;
	attributes     = NULL;
	if (desc->vertex_buffer_count > 0) {
		if (!desc->vertex_buffers) {
			return NULL;
		}
		vertex_buffers =
			(SDL_GPUVertexBufferDescription*)SDL_calloc(desc->vertex_buffer_count, sizeof(*vertex_buffers));
		if (!vertex_buffers) {
			return NULL;
		}
		for (i = 0; i < desc->vertex_buffer_count; ++i) {
			vertex_buffers[i].slot       = desc->vertex_buffers[i].slot;
			vertex_buffers[i].pitch      = desc->vertex_buffers[i].stride;
			vertex_buffers[i].input_rate = desc->vertex_buffers[i].per_instance
											   ? SDL_GPU_VERTEXINPUTRATE_INSTANCE
											   : SDL_GPU_VERTEXINPUTRATE_VERTEX;
		}
	}

	if (desc->attribute_count > 0) {
		if (!desc->attributes) {
			SDL_free(vertex_buffers);
			return NULL;
		}
		attributes = (SDL_GPUVertexAttribute*)SDL_calloc(desc->attribute_count, sizeof(*attributes));
		if (!attributes) {
			SDL_free(vertex_buffers);
			return NULL;
		}
		for (i = 0; i < desc->attribute_count; ++i) {
			attributes[i].location    = desc->attributes[i].location;
			attributes[i].buffer_slot = desc->attributes[i].buffer_slot;
			attributes[i].format      = Aeron_ToSdlVertexFormat(desc->attributes[i].format);
			attributes[i].offset      = desc->attributes[i].offset;
			if (attributes[i].format == SDL_GPU_VERTEXELEMENTFORMAT_INVALID) {
				SDL_free(attributes);
				SDL_free(vertex_buffers);
				return NULL;
			}
		}
	}

	SDL_zero(pipeline_info);
	pipeline_info.vertex_shader                                 = desc->vertex_shader->shader;
	pipeline_info.fragment_shader                               = desc->fragment_shader->shader;
	pipeline_info.vertex_input_state.vertex_buffer_descriptions = vertex_buffers;
	pipeline_info.vertex_input_state.num_vertex_buffers         = desc->vertex_buffer_count;
	pipeline_info.vertex_input_state.vertex_attributes          = attributes;
	pipeline_info.vertex_input_state.num_vertex_attributes      = desc->attribute_count;
	pipeline_info.primitive_type                     = Aeron_ToSdlPrimitiveType(desc->primitive_type);
	pipeline_info.rasterizer_state.fill_mode         = SDL_GPU_FILLMODE_FILL;
	pipeline_info.rasterizer_state.cull_mode         = Aeron_ToSdlCullMode(desc->cull_mode);
	pipeline_info.rasterizer_state.front_face        = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
	pipeline_info.rasterizer_state.enable_depth_bias = desc->rasterizer.depth_bias != 0;
	pipeline_info.rasterizer_state.depth_bias_constant_factor = desc->rasterizer.depth_bias_constant_factor;
	pipeline_info.rasterizer_state.depth_bias_clamp           = desc->rasterizer.depth_bias_clamp;
	pipeline_info.rasterizer_state.depth_bias_slope_factor    = desc->rasterizer.depth_bias_slope_factor;
	pipeline_info.rasterizer_state.enable_depth_clip          = true;
	pipeline_info.multisample_state.sample_count              = Aeron_ToSdlSampleCount(sample_count);
	pipeline_info.depth_stencil_state.enable_depth_test       = desc->depth.depth_test != 0;
	pipeline_info.depth_stencil_state.enable_depth_write      = desc->depth.depth_write != 0;
	pipeline_info.depth_stencil_state.compare_op              = Aeron_ToSdlCompareOp(desc->depth.compare);
	pipeline_info.target_info.color_target_descriptions       = color_target_count ? color_targets : NULL;
	pipeline_info.target_info.num_color_targets               = color_target_count;
	if (desc->depth_format != AERON_TEXTURE_FORMAT_UNKNOWN) {
		pipeline_info.target_info.has_depth_stencil_target = true;
		pipeline_info.target_info.depth_stencil_format     = depth_format;
	}

	/* The key: the SDL creation values without their pointers, the shader
	 * serials, then the arrays. Every struct in it was zeroed before it was
	 * filled, so its padding bytes match too. */
	SDL_GPUGraphicsPipelineCreateInfo key_info;
	SDL_memcpy(&key_info, &pipeline_info, sizeof key_info);
	key_info.vertex_shader                                 = NULL;
	key_info.fragment_shader                               = NULL;
	key_info.vertex_input_state.vertex_buffer_descriptions = NULL;
	key_info.vertex_input_state.vertex_attributes          = NULL;
	key_info.target_info.color_target_descriptions         = NULL;
	const uint64_t serials[2]   = { desc->vertex_shader->serial, desc->fragment_shader->serial };
	const size_t   buffer_bytes = desc->vertex_buffer_count * sizeof(*vertex_buffers);
	const size_t   attr_bytes   = desc->attribute_count * sizeof(*attributes);
	const size_t   target_bytes = color_target_count * sizeof(color_targets[0]);
	const size_t   key_size     = sizeof key_info + sizeof serials + buffer_bytes + attr_bytes + target_bytes;
	uint8_t*       key          = (uint8_t*)SDL_malloc(key_size);
	if (!key) {
		SDL_free(attributes);
		SDL_free(vertex_buffers);
		return NULL;
	}
	size_t key_used = 0;
	Aeron_AppendKey(key, &key_used, &key_info, sizeof key_info);
	Aeron_AppendKey(key, &key_used, serials, sizeof serials);
	Aeron_AppendKey(key, &key_used, vertex_buffers, buffer_bytes);
	Aeron_AppendKey(key, &key_used, attributes, attr_bytes);
	Aeron_AppendKey(key, &key_used, color_targets, target_bytes);
	const uint64_t key_hash = Aeron_HashKey(key, key_size);
	for (pipeline = g_graphicsPipelines; pipeline; pipeline = pipeline->next) {
		if (pipeline->key_hash == key_hash && pipeline->key_size == key_size &&
			SDL_memcmp(pipeline->key, key, key_size) == 0) {
			SDL_free(key);
			SDL_free(attributes);
			SDL_free(vertex_buffers);
			pipeline->users++;
			return pipeline;
		}
	}

	pipeline = (AeronGraphicsPipeline*)SDL_calloc(1, sizeof(*pipeline));
	if (!pipeline) {
		SDL_free(key);
		SDL_free(attributes);
		SDL_free(vertex_buffers);
		return NULL;
	}
	pipeline->pipeline = SDL_CreateGPUGraphicsPipeline(g_aeron.gpu_device, &pipeline_info);
	SDL_free(attributes);
	SDL_free(vertex_buffers);
	if (!pipeline->pipeline) {
		Aeron_SetRenderError("SDL_CreateGPUGraphicsPipeline failed: %s", SDL_GetError());
		SDL_free(key);
		SDL_free(pipeline);
		return NULL;
	}
	pipeline->key       = key;
	pipeline->key_size  = key_size;
	pipeline->key_hash  = key_hash;
	pipeline->users     = 1;
	pipeline->next      = g_graphicsPipelines;
	g_graphicsPipelines = pipeline;
	return pipeline;
}

/* Counts a pipeline built since `start_ns` for Aeron_LogFramePipelines. */
static void Aeron_NotePipeline(const char* first_name, const char* second_name, uint64_t start_ns) {
	char*        names = g_aeron.frame_pipeline_names;
	const size_t used  = SDL_strlen(names);
	g_aeron.frame_pipeline_count++;
	g_aeron.frame_pipeline_ns += SDL_GetTicksNS() - start_ns;
	if (g_aeron.frame_pipeline_count <= 3) {
		SDL_snprintf(names + used, sizeof g_aeron.frame_pipeline_names - used, "%s%s%s%s", used ? ", " : "",
					 first_name ? first_name : "?", second_name ? " + " : "", second_name ? second_name : "");
	}
}

AeronComputePipeline* Aeron_CreateComputePipeline(const AeronComputePipelineDesc* desc) {
	const uint64_t        start_ns = SDL_GetTicksNS();
	AeronComputePipeline* pipeline = Aeron_BuildComputePipeline(desc);
	/* A pipeline used once was just built; the others were already there. */
	if (pipeline && pipeline->users == 1) {
		Aeron_NotePipeline(desc->name, NULL, start_ns);
	}
	return pipeline;
}

AeronGraphicsPipeline* Aeron_CreateGraphicsPipeline(const AeronGraphicsPipelineDesc* desc) {
	const uint64_t         start_ns = SDL_GetTicksNS();
	AeronGraphicsPipeline* pipeline = Aeron_BuildGraphicsPipeline(desc);
	if (pipeline && pipeline->users == 1) {
		Aeron_NotePipeline(desc->vertex_shader->name, desc->fragment_shader->name, start_ns);
	}
	return pipeline;
}

void Aeron_LogFramePipelines(void) {
	if (g_aeron.frame_pipeline_count == 0) {
		return;
	}
	const uint32_t more = g_aeron.frame_pipeline_count > 3 ? g_aeron.frame_pipeline_count - 3 : 0;
	if (more) {
		Aeron_LogInfo("aeron", "frame %llu built %u pipelines in %.1f ms: %s and %u more",
					  (unsigned long long)g_aeron.presented_frames, g_aeron.frame_pipeline_count,
					  (double)g_aeron.frame_pipeline_ns / 1.0e6, g_aeron.frame_pipeline_names, more);
	} else {
		Aeron_LogInfo("aeron", "frame %llu built %u pipeline%s in %.1f ms: %s",
					  (unsigned long long)g_aeron.presented_frames, g_aeron.frame_pipeline_count,
					  g_aeron.frame_pipeline_count == 1 ? "" : "s", (double)g_aeron.frame_pipeline_ns / 1.0e6,
					  g_aeron.frame_pipeline_names);
	}
	g_aeron.frame_pipeline_count    = 0;
	g_aeron.frame_pipeline_ns       = 0;
	g_aeron.frame_pipeline_names[0] = '\0';
}

void Aeron_DestroyGraphicsPipeline(AeronGraphicsPipeline* pipeline) {
	if (!pipeline || --pipeline->users > 0) {
		return;
	}

	for (AeronGraphicsPipeline** link = &g_graphicsPipelines; *link; link = &(*link)->next) {
		if (*link == pipeline) {
			*link = pipeline->next;
			break;
		}
	}
	if (pipeline->pipeline) {
		SDL_ReleaseGPUGraphicsPipeline(g_aeron.gpu_device, pipeline->pipeline);
		pipeline->pipeline = NULL;
	}

	SDL_free(pipeline->key);
	SDL_free(pipeline);
}

AeronRenderTarget* Aeron_CreateRenderTarget(const AeronRenderTargetDesc* desc) {
	SDL_GPUTextureCreateInfo texture_info;
	SDL_GPUTextureFormat     format;
	AeronRenderTarget*       target;
	AeronSampleCount         sample_count;

	if (!g_aeron.gpu_device || !desc || desc->width <= 0 || desc->height <= 0 ||
		!Aeron_IsColorTextureFormat(desc->format)) {
		Aeron_SetRenderError("Invalid render-target description");
		return NULL;
	}
	sample_count = Aeron_DescSampleCount(desc->sample_count);
	if (!Aeron_IsValidSampleCount(sample_count) ||
		(sample_count != AERON_SAMPLE_COUNT_1 && desc->usage != 0)) {
		Aeron_SetRenderError("Invalid render-target sample count or multisample usage");
		return NULL;
	}

	format = Aeron_ToSdlTextureFormat(desc->format);
	if (format == SDL_GPU_TEXTUREFORMAT_INVALID) {
		Aeron_SetRenderError("Unsupported render-target texture format %d", desc->format);
		return NULL;
	}

	target = (AeronRenderTarget*)SDL_calloc(1, sizeof(*target));
	if (!target) {
		Aeron_SetRenderError("Could not allocate the %dx%d render-target wrapper", desc->width, desc->height);
		return NULL;
	}

	SDL_zero(texture_info);
	texture_info.type   = SDL_GPU_TEXTURETYPE_2D;
	texture_info.format = format;
	/* Single-sample targets can be sampled, unless graphics shaders read them as storage textures: SDL refuses a
	 * texture with both uses. */
	const int sampled   = sample_count == AERON_SAMPLE_COUNT_1 && !(desc->usage & AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ);
	texture_info.usage  = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | (sampled ? SDL_GPU_TEXTUREUSAGE_SAMPLER : 0) |
						  Aeron_ToSdlTextureUsage(desc->usage);
	texture_info.width  = (uint32_t)desc->width;
	texture_info.height = (uint32_t)desc->height;
	texture_info.layer_count_or_depth = 1;
	texture_info.num_levels           = 1;
	texture_info.sample_count         = Aeron_ToSdlSampleCount(sample_count);

	SDL_ClearError();
	target->color.texture = SDL_CreateGPUTexture(g_aeron.gpu_device, &texture_info);
	if (!target->color.texture) {
		const char* error = SDL_GetError();
		Aeron_SetRenderError("SDL_CreateGPUTexture failed for %dx%d render target '%s': %s", desc->width,
							 desc->height, desc->debug_name ? desc->debug_name : "<unnamed>",
							 error && error[0] ? error : "<no SDL error provided>");
		SDL_free(target);
		return NULL;
	}
	AeronGpuDebug_NameTexture(g_aeron.gpu_device, target->color.texture, desc->debug_name);
	Aeron_TrackLiveTexture(&target->color, desc->debug_name);

	target->color.width        = desc->width;
	target->color.height       = desc->height;
	target->color.mip_count    = 1;
	target->color.format       = desc->format;
	target->color.usage        = AERON_TEXTURE_USAGE_COLOR_TARGET | desc->usage |
								 (sample_count == AERON_SAMPLE_COUNT_1 ? AERON_TEXTURE_USAGE_SAMPLED : 0);
	target->color.sample_count = sample_count;
	return target;
}

void Aeron_DestroyRenderTarget(AeronRenderTarget* target) {
	int i;

	if (!target) {
		return;
	}

	/* Drop any pending present submission that references this target's texture, so a
	 * deferred Aeron_Present issued after the target is destroyed does not read freed
	 * memory. This happens on the frontend->flight handoff: the frontend submits its
	 * render-surface texture layer during the tick, then releases the surface (freeing
	 * this target) before the shell's Aeron_Present runs. */
	/* An external target and its texture belong to their creator. */
	if (target->color.external) {
		return;
	}
	for (i = 0; i < g_aeron.render_layer_count; ++i) {
		AeronRenderLayer* layer = &g_aeron.render_layers[i];
		if (layer->kind == AERON_RENDER_LAYER_TEXTURE && layer->u.texture.texture == &target->color) {
			layer->kind = AERON_RENDER_LAYER_NONE;
		}
	}

	Aeron_UntrackLiveTexture(&target->color);
	if (target->color.texture) {
		SDL_ReleaseGPUTexture(g_aeron.gpu_device, target->color.texture);
		target->color.texture = NULL;
	}

	SDL_free(target);
}

AeronTexture* Aeron_RenderTargetGetTexture(AeronRenderTarget* target) {
	if (!target) {
		return NULL;
	}

	return &target->color;
}

/* Bytes per pixel of the formats the raw readbacks accept; 0 otherwise. */
static uint32_t Aeron_RawReadbackBytesPerPixel(AeronTextureFormat format) {
	switch (format) {
		case AERON_TEXTURE_FORMAT_RGBA8_UNORM:
		case AERON_TEXTURE_FORMAT_RGBA8_SRGB:
		case AERON_TEXTURE_FORMAT_BGRA8_UNORM:
		case AERON_TEXTURE_FORMAT_BGRA8_SRGB:
			return 4;
		case AERON_TEXTURE_FORMAT_RGBA16_FLOAT:
			return 8;
		default:
			return 0;
	}
}

/* Downloads one width x height slice of `source` (its region, d = 1) into
 * `dst` rows of `pitch` bytes. Blocks on a GPU fence. */
static int Aeron_DownloadTextureSlice(const SDL_GPUTextureRegion* source, uint32_t bytes_per_pixel, void* dst,
									  size_t pitch) {
	const int              width = (int)source->w, height = (int)source->h;
	const uint64_t         row_bytes   = (uint64_t)width * bytes_per_pixel;
	const uint64_t         total_bytes = row_bytes * (uint64_t)height;
	SDL_GPUTransferBuffer* transfer    = SDL_CreateGPUTransferBuffer(
		g_aeron.gpu_device,
		&(SDL_GPUTransferBufferCreateInfo) { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
											 .size  = (uint32_t)total_bytes });
	if (!transfer) {
		Aeron_SetRenderError("Raw readback allocation failed: %s", SDL_GetError());
		return 0;
	}
	SDL_GPUCommandBuffer* cmd  = SDL_AcquireGPUCommandBuffer(g_aeron.gpu_device);
	SDL_GPUCopyPass*      copy = cmd ? SDL_BeginGPUCopyPass(cmd) : NULL;
	if (!copy) {
		Aeron_SetRenderError("Raw readback recording failed: %s", SDL_GetError());
		if (cmd)
			SDL_CancelGPUCommandBuffer(cmd);
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
		return 0;
	}
	SDL_GPUTextureTransferInfo destination = { .transfer_buffer = transfer,
											   .pixels_per_row  = (uint32_t)width,
											   .rows_per_layer  = (uint32_t)height };
	SDL_DownloadFromGPUTexture(copy, source, &destination);
	SDL_EndGPUCopyPass(copy);
	SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
	int           ok    = fence && SDL_WaitForGPUFences(g_aeron.gpu_device, true, &fence, 1);
	if (fence)
		SDL_ReleaseGPUFence(g_aeron.gpu_device, fence);
	if (!ok) {
		Aeron_SetRenderError("Raw readback submission/wait failed: %s", SDL_GetError());
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
		return 0;
	}
	const uint8_t* mapped = SDL_MapGPUTransferBuffer(g_aeron.gpu_device, transfer, false);
	if (!mapped) {
		Aeron_SetRenderError("Raw readback mapping failed: %s", SDL_GetError());
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
		return 0;
	}
	for (int y = 0; y < height; ++y)
		memcpy((uint8_t*)dst + (size_t)y * pitch, mapped + (size_t)y * (size_t)row_bytes, (size_t)row_bytes);
	SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, transfer);
	SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
	return 1;
}

int Aeron_ReadRenderTargetRawPixels(AeronRenderTarget* target, void* dst, size_t capacity, size_t pitch) {
	if (!g_aeron.gpu_device || !target || !target->color.texture || !dst ||
		target->color.sample_count != AERON_SAMPLE_COUNT_1 || target->color.external) {
		Aeron_SetRenderError("Invalid raw render-target readback");
		return 0;
	}
	const uint32_t bytes_per_pixel = Aeron_RawReadbackBytesPerPixel(target->color.format);
	if (!bytes_per_pixel) {
		Aeron_SetRenderError("Unsupported raw readback format");
		return 0;
	}
	const int      width = target->color.width, height = target->color.height;
	const uint64_t row_bytes   = (uint64_t)width * bytes_per_pixel;
	const uint64_t total_bytes = row_bytes * (uint64_t)height;
	if (width <= 0 || height <= 0 || total_bytes > UINT32_MAX || pitch < row_bytes || capacity < row_bytes ||
		(size_t)(height - 1) > (capacity - (size_t)row_bytes) / pitch) {
		Aeron_SetRenderError("Invalid raw readback capacity or pitch");
		return 0;
	}
	SDL_GPUTextureRegion source = {
		.texture = target->color.texture, .w = (uint32_t)width, .h = (uint32_t)height, .d = 1
	};
	return Aeron_DownloadTextureSlice(&source, bytes_per_pixel, dst, pitch);
}

int Aeron_ReadTextureRawPixels(AeronTexture* texture, int mip_level, int layer, int z, void* dst,
							   size_t capacity) {
	if (!g_aeron.gpu_device || !texture || !texture->texture || !dst || mip_level < 0 ||
		mip_level >= texture->mip_count || layer < 0 || layer >= texture->layer_count || z < 0 ||
		texture->sample_count != AERON_SAMPLE_COUNT_1 || texture->external) {
		Aeron_SetRenderError("Invalid raw texture readback");
		return 0;
	}
	const uint32_t bytes_per_pixel = Aeron_RawReadbackBytesPerPixel(texture->format);
	const int      width           = (texture->width >> mip_level) > 0 ? (texture->width >> mip_level) : 1;
	const int      height          = (texture->height >> mip_level) > 0 ? (texture->height >> mip_level) : 1;
	const int      depth           = (texture->depth >> mip_level) > 0 ? (texture->depth >> mip_level) : 1;
	const uint64_t row_bytes       = (uint64_t)width * bytes_per_pixel;
	if (!bytes_per_pixel || z >= depth || row_bytes * (uint64_t)height > UINT32_MAX ||
		capacity < row_bytes * (uint64_t)height) {
		Aeron_SetRenderError("Unsupported raw texture readback format or capacity");
		return 0;
	}
	SDL_GPUTextureRegion source = { .texture   = texture->texture,
									.mip_level = (uint32_t)mip_level,
									.layer     = (uint32_t)layer,
									.z         = (uint32_t)z,
									.w         = (uint32_t)width,
									.h         = (uint32_t)height,
									.d         = 1 };
	return Aeron_DownloadTextureSlice(&source, bytes_per_pixel, dst, (size_t)row_bytes);
}

int Aeron_ReadRenderTargetPixels(AeronRenderTarget* target, void* dst, int pitch, AeronPixelFormat format) {
	SDL_GPUTransferBufferCreateInfo transfer_info;
	SDL_GPUTransferBuffer*          transfer;
	SDL_GPUCommandBuffer*           command_buffer;
	SDL_GPUCopyPass*                copy_pass;
	SDL_GPUTextureRegion            source;
	SDL_GPUTextureTransferInfo      destination;
	SDL_GPUFence*                   fence;
	const uint8_t*                  mapped;
	uint64_t                        transfer_size;
	int                             width;
	int                             height;
	int                             ri;
	int                             gi;
	int                             bi;
	int                             y;

	if (!g_aeron.gpu_device || !target || !target->color.texture ||
		target->color.sample_count != AERON_SAMPLE_COUNT_1 || target->color.external || !dst || pitch <= 0) {
		Aeron_SetRenderError("Invalid render-target readback description");
		return 0;
	}
	/* Only the 16-bit flight/frontend staging formats are supported; the recovered
	   surfaces the render target backs are all 16bpp (RGB565/RGB555). */
	if (format != AERON_PIXEL_FORMAT_RGB565 && format != AERON_PIXEL_FORMAT_RGB555) {
		Aeron_SetRenderError("Unsupported destination format for render-target readback");
		return 0;
	}
	width  = target->color.width;
	height = target->color.height;
	if (width <= 0 || height <= 0 || pitch < width * 2) {
		Aeron_SetRenderError("Invalid dimensions or pitch for render-target readback");
		return 0;
	}

	/* Byte offsets of the R/G/B channels in the downloaded RGBA8 rows. */
	switch (target->color.format) {
		case AERON_TEXTURE_FORMAT_RGBA8_UNORM:
		case AERON_TEXTURE_FORMAT_RGBA8_SRGB:
			ri = 0;
			gi = 1;
			bi = 2;
			break;
		case AERON_TEXTURE_FORMAT_BGRA8_UNORM:
		case AERON_TEXTURE_FORMAT_BGRA8_SRGB:
			ri = 2;
			gi = 1;
			bi = 0;
			break;
		default:
			Aeron_SetRenderError("Unsupported source format for render-target readback");
			return 0;
	}

	transfer_size = (uint64_t)width * (uint64_t)height * 4u;
	if (transfer_size > UINT32_MAX) {
		Aeron_SetRenderError("Render-target readback exceeds the transfer-buffer size limit");
		return 0;
	}

	SDL_zero(transfer_info);
	transfer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
	transfer_info.size  = (uint32_t)transfer_size;

	transfer = SDL_CreateGPUTransferBuffer(g_aeron.gpu_device, &transfer_info);
	if (!transfer) {
		Aeron_SetRenderError("SDL_CreateGPUTransferBuffer failed for render-target readback: %s",
							 SDL_GetError());
		return 0;
	}

	SDL_ClearError();
	command_buffer = SDL_AcquireGPUCommandBuffer(g_aeron.gpu_device);
	if (!command_buffer) {
		Aeron_SetRenderError("SDL_AcquireGPUCommandBuffer failed for render-target readback: %s",
							 SDL_GetError());
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
		return 0;
	}

	SDL_ClearError();
	copy_pass = SDL_BeginGPUCopyPass(command_buffer);
	if (!copy_pass) {
		Aeron_SetRenderError("SDL_BeginGPUCopyPass failed for render-target readback: %s", SDL_GetError());
		SDL_CancelGPUCommandBuffer(command_buffer);
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
		return 0;
	}

	SDL_zero(source);
	source.texture = target->color.texture;
	source.w       = (uint32_t)width;
	source.h       = (uint32_t)height;
	source.d       = 1;

	SDL_zero(destination);
	destination.transfer_buffer = transfer;
	destination.pixels_per_row  = (uint32_t)width;
	destination.rows_per_layer  = (uint32_t)height;

	SDL_DownloadFromGPUTexture(copy_pass, &source, &destination);
	SDL_EndGPUCopyPass(copy_pass);

	/* The CPU reads the pixels immediately, so wait for the GPU to finish the copy. */
	SDL_ClearError();
	fence = SDL_SubmitGPUCommandBufferAndAcquireFence(command_buffer);
	if (!fence) {
		Aeron_SetRenderError("SDL_SubmitGPUCommandBufferAndAcquireFence failed for readback: %s",
							 SDL_GetError());
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
		return 0;
	}
	SDL_WaitForGPUFences(g_aeron.gpu_device, true, &fence, 1);
	SDL_ReleaseGPUFence(g_aeron.gpu_device, fence);

	mapped = (const uint8_t*)SDL_MapGPUTransferBuffer(g_aeron.gpu_device, transfer, false);
	if (!mapped) {
		Aeron_SetRenderError("SDL_MapGPUTransferBuffer failed for render-target readback: %s",
							 SDL_GetError());
		SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
		return 0;
	}

	for (y = 0; y < height; ++y) {
		const uint8_t* src_row = mapped + (size_t)y * (size_t)width * 4u;
		uint16_t*      dst_row = (uint16_t*)((uint8_t*)dst + (size_t)y * (size_t)pitch);
		int            x;

		if (format == AERON_PIXEL_FORMAT_RGB565) {
			for (x = 0; x < width; ++x) {
				const uint8_t* p = src_row + (size_t)x * 4u;
				dst_row[x]       = (uint16_t)(((p[ri] >> 3) << 11) | ((p[gi] >> 2) << 5) | (p[bi] >> 3));
			}
		} else { /* RGB555 */
			for (x = 0; x < width; ++x) {
				const uint8_t* p = src_row + (size_t)x * 4u;
				dst_row[x]       = (uint16_t)(((p[ri] >> 3) << 10) | ((p[gi] >> 3) << 5) | (p[bi] >> 3));
			}
		}
	}

	SDL_UnmapGPUTransferBuffer(g_aeron.gpu_device, transfer);
	SDL_ReleaseGPUTransferBuffer(g_aeron.gpu_device, transfer);
	return 1;
}

AeronDepthTarget* Aeron_CreateDepthTarget(const AeronDepthTargetDesc* desc) {
	SDL_GPUTextureCreateInfo texture_info;
	SDL_GPUTextureFormat     format;
	AeronDepthTarget*        target;
	AeronSampleCount         sample_count;

	if (!g_aeron.gpu_device || !desc || desc->width <= 0 || desc->height <= 0 ||
		!Aeron_IsDepthTextureFormat(desc->format)) {
		Aeron_SetRenderError("Invalid depth-target description");
		return NULL;
	}
	sample_count = Aeron_DescSampleCount(desc->sample_count);
	if (!Aeron_IsValidSampleCount(sample_count) || (sample_count != AERON_SAMPLE_COUNT_1 && desc->sampled)) {
		Aeron_SetRenderError("Invalid depth-target sample count or sampled multisample request");
		return NULL;
	}

	format = Aeron_ToSdlTextureFormat(desc->format);
	if (format == SDL_GPU_TEXTUREFORMAT_INVALID) {
		Aeron_SetRenderError("Unsupported depth-target texture format %d", desc->format);
		return NULL;
	}

	target = (AeronDepthTarget*)SDL_calloc(1, sizeof(*target));
	if (!target) {
		Aeron_SetRenderError("Could not allocate the %dx%d depth-target wrapper", desc->width, desc->height);
		return NULL;
	}

	SDL_zero(texture_info);
	texture_info.type   = SDL_GPU_TEXTURETYPE_2D;
	texture_info.format = format;
	texture_info.usage  = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
	if (desc->sampled) {
		texture_info.usage |= SDL_GPU_TEXTUREUSAGE_SAMPLER;
	}
	texture_info.width                = (uint32_t)desc->width;
	texture_info.height               = (uint32_t)desc->height;
	texture_info.layer_count_or_depth = 1;
	texture_info.num_levels           = 1;
	texture_info.sample_count         = Aeron_ToSdlSampleCount(sample_count);

	SDL_ClearError();
	target->depth.texture = SDL_CreateGPUTexture(g_aeron.gpu_device, &texture_info);
	if (!target->depth.texture) {
		const char* error = SDL_GetError();
		Aeron_SetRenderError("SDL_CreateGPUTexture failed for %dx%d depth target '%s': %s", desc->width,
							 desc->height, desc->debug_name ? desc->debug_name : "<unnamed>",
							 error && error[0] ? error : "<no SDL error provided>");
		SDL_free(target);
		return NULL;
	}
	AeronGpuDebug_NameTexture(g_aeron.gpu_device, target->depth.texture, desc->debug_name);
	Aeron_TrackLiveTexture(&target->depth, desc->debug_name);

	target->depth.width        = desc->width;
	target->depth.height       = desc->height;
	target->depth.mip_count    = 1;
	target->depth.layer_count  = 1;
	target->depth.format       = desc->format;
	target->depth.usage        = AERON_TEXTURE_USAGE_DEPTH_TARGET | AERON_TEXTURE_USAGE_TRANSFER_DST |
								 (desc->sampled ? AERON_TEXTURE_USAGE_SAMPLED : 0u);
	target->depth.sample_count = sample_count;
	return target;
}

int Aeron_UploadDepthTargetD16RegionCmd(AeronCommandBuffer* command_buffer, AeronDepthTarget* target, int x,
										int y, int width, int height, const uint16_t* pixels, uint32_t size) {
	uint64_t expected_size;

	if (!target || target->depth.format != AERON_TEXTURE_FORMAT_D16_UNORM ||
		target->depth.sample_count != AERON_SAMPLE_COUNT_1 || width <= 0 || height <= 0) {
		return 0;
	}
	expected_size = (uint64_t)(uint32_t)width * (uint64_t)(uint32_t)height * sizeof(*pixels);
	if (expected_size > UINT32_MAX || size != (uint32_t)expected_size) {
		return 0;
	}
	return Aeron_UploadTextureDataCmd(command_buffer, &(AeronTextureUploadDesc) {
														  .texture  = &target->depth,
														  .x        = x,
														  .y        = y,
														  .width    = width,
														  .height   = height,
														  .raw_data = pixels,
														  .raw_size = size,
													  });
}

void Aeron_DestroyDepthTarget(AeronDepthTarget* target) {
	if (!target) {
		return;
	}

	Aeron_UntrackLiveTexture(&target->depth);
	if (target->depth.texture) {
		SDL_ReleaseGPUTexture(g_aeron.gpu_device, target->depth.texture);
		target->depth.texture = NULL;
	}

	SDL_free(target);
}

AeronTexture* Aeron_DepthTargetGetTexture(AeronDepthTarget* target) {
	if (!target || (target->depth.usage & AERON_TEXTURE_USAGE_SAMPLED) == 0) {
		return NULL;
	}

	return &target->depth;
}

/* Clamps `rect` to the pass's attachments, which the GPU requires of a
 * scissor. A rect entirely outside them marks the scissor empty: draws are
 * skipped until a scissor that covers some of the target is set. */
static int pass_clamp_scissor(AeronRenderPass* pass, const AeronRectI* rect, SDL_Rect* out) {
	const SDL_Rect wanted = { rect->x, rect->y, rect->width, rect->height };
	const SDL_Rect target = { 0, 0, pass->width, pass->height };
	pass->scissor_empty   = !SDL_GetRectIntersection(&wanted, &target, out);
	return !pass->scissor_empty;
}

AeronRenderPass* Aeron_BeginRenderPass(const AeronRenderPassDesc* desc) {
	SDL_GPUColorTargetInfo               color_targets[AERON_MAX_COLOR_TARGETS];
	SDL_GPUDepthStencilTargetInfo        depth_target;
	SDL_GPUViewport                      viewport;
	SDL_Rect                             scissor;
	AeronRenderPass*                     pass;
	const SDL_GPUDepthStencilTargetInfo* depth_target_ptr;
	uint32_t                             color_target_count;
	uint32_t                             t;
	AeronSampleCount                     pass_sample_count;

	const int has_color = desc && desc->color_target && desc->color_target->color.texture;
	const int has_depth = desc && desc->depth_target && desc->depth_target->depth.texture;
	if (!g_aeron.gpu_device || !desc || !desc->command_buffer || (!has_color && !has_depth)) {
		if (desc && desc->command_buffer) {
			Aeron_CommandBufferFail(desc->command_buffer, "Invalid render-pass description or attachments");
		} else {
			Aeron_SetRenderError("Invalid render-pass description or attachments");
		}
		return NULL;
	}
	if (desc->discard_color && desc->clear_color) {
		Aeron_CommandBufferFail(desc->command_buffer,
								"Render pass cannot clear and discard its color attachment");
		return NULL;
	}
	if ((!has_color && desc->extra_color_target_count > 0) ||
		(desc->extra_color_target_count > 0 &&
		 (!desc->extra_color_targets || desc->extra_color_target_count >= AERON_MAX_COLOR_TARGETS))) {
		Aeron_CommandBufferFail(desc->command_buffer, "Invalid extra color attachments for render pass");
		return NULL;
	}
	if (!has_color && desc->color_resolve_target) {
		Aeron_CommandBufferFail(desc->command_buffer,
								"Depth-only render pass cannot have a color resolve target");
		return NULL;
	}

	pass_sample_count = AERON_SAMPLE_COUNT_1;
	if (has_color) {
		pass_sample_count = desc->color_target->color.sample_count;
	} else if (has_depth) {
		pass_sample_count = desc->depth_target->depth.sample_count;
	}
	if (!Aeron_IsValidSampleCount(pass_sample_count)) {
		Aeron_CommandBufferFail(desc->command_buffer, "Invalid render-pass sample count");
		return NULL;
	}
	if (has_depth && desc->depth_target->depth.sample_count != pass_sample_count) {
		Aeron_CommandBufferFail(desc->command_buffer, "Render-pass color/depth sample counts do not match");
		return NULL;
	}

	pass = (AeronRenderPass*)SDL_calloc(1, sizeof(*pass));
	if (!pass) {
		Aeron_CommandBufferFail(desc->command_buffer, "Could not allocate the render-pass wrapper");
		return NULL;
	}
	pass->output_rgb_scale = 1.0f;
	pass->sample_count     = pass_sample_count;
	pass->depth_format     = has_depth ? desc->depth_target->depth.format : AERON_TEXTURE_FORMAT_UNKNOWN;
	pass->width            = has_color ? desc->color_target->color.width : desc->depth_target->depth.width;
	pass->height           = has_color ? desc->color_target->color.height : desc->depth_target->depth.height;

	if (!desc->command_buffer->command_buffer || desc->command_buffer->failed ||
		desc->command_buffer->compute_pass_active || desc->command_buffer->render_pass_active) {
		Aeron_CommandBufferFail(desc->command_buffer,
								"Command buffer cannot begin the requested render pass");
		SDL_free(pass);
		return NULL;
	}
	pass->owner          = desc->command_buffer;
	pass->command_buffer = desc->command_buffer->command_buffer;

	color_target_count = has_color ? 1 + desc->extra_color_target_count : 0;
	for (t = 0; t < color_target_count; ++t) {
		AeronRenderTarget* rt         = t == 0 ? desc->color_target : desc->extra_color_targets[t - 1];
		AeronRenderTarget* resolve_rt = t == 0 ? desc->color_resolve_target : NULL;

		if (!rt || !rt->color.texture || rt->color.sample_count != pass_sample_count ||
			(resolve_rt &&
			 (!resolve_rt->color.texture || pass_sample_count == AERON_SAMPLE_COUNT_1 ||
			  resolve_rt->color.sample_count != AERON_SAMPLE_COUNT_1 ||
			  resolve_rt->color.width != rt->color.width || resolve_rt->color.height != rt->color.height ||
			  resolve_rt->color.format != rt->color.format))) {
			Aeron_CommandBufferFail(pass->owner, "Invalid render-pass attachment or resolve target");
			SDL_free(pass);
			return NULL;
		}
		SDL_zero(color_targets[t]);
		color_targets[t].texture     = rt->color.texture;
		color_targets[t].clear_color = (SDL_FColor) { desc->clear_color_rgba[0], desc->clear_color_rgba[1],
													  desc->clear_color_rgba[2], desc->clear_color_rgba[3] };
		color_targets[t].load_op     = desc->clear_color && !((desc->keep_color_mask >> t) & 1u) ? SDL_GPU_LOADOP_CLEAR
									   : desc->discard_color ? SDL_GPU_LOADOP_DONT_CARE
															 : SDL_GPU_LOADOP_LOAD;
		color_targets[t].store_op    = resolve_rt ? SDL_GPU_STOREOP_RESOLVE : SDL_GPU_STOREOP_STORE;
		/* Not cycled: see Aeron_BeginComposePass. */
		color_targets[t].cycle                 = false;
		color_targets[t].resolve_texture       = resolve_rt ? resolve_rt->color.texture : NULL;
		color_targets[t].cycle_resolve_texture = false;
	}

	depth_target_ptr = NULL;
	if (desc->depth_target && desc->depth_target->depth.texture) {
		SDL_zero(depth_target);
		depth_target.texture     = desc->depth_target->depth.texture;
		depth_target.clear_depth = desc->clear_depth_value;
		depth_target.load_op     = desc->clear_depth ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
		depth_target.store_op    = desc->discard_depth ? SDL_GPU_STOREOP_DONT_CARE : SDL_GPU_STOREOP_STORE;
		depth_target.stencil_load_op  = SDL_GPU_LOADOP_DONT_CARE;
		depth_target.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
		depth_target.cycle            = false;
		depth_target_ptr              = &depth_target;
	}

	AeronGpuDebug_Push(pass->command_buffer, desc->debug_label);
	pass->debug_group_open = desc->debug_label != NULL;
	pass->render_pass =
		SDL_BeginGPURenderPass(pass->command_buffer, color_target_count ? color_targets : NULL,
							   color_target_count, depth_target_ptr);
	if (!pass->render_pass) {
		const char* error = SDL_GetError();
		if (pass->debug_group_open) {
			AeronGpuDebug_Pop(pass->command_buffer);
		}
		Aeron_CommandBufferFail(pass->owner, "SDL_BeginGPURenderPass failed: %s",
								error && error[0] ? error : "<no SDL error provided>");
		SDL_free(pass);
		return NULL;
	}
	pass->owner->render_pass_active = 1;
	g_aeron.render_data_stats.render_pass_count++;

	if (desc->viewport.width > 0 && desc->viewport.height > 0) {
		viewport.x         = (float)desc->viewport.x;
		viewport.y         = (float)desc->viewport.y;
		viewport.w         = (float)desc->viewport.width;
		viewport.h         = (float)desc->viewport.height;
		viewport.min_depth = 0.0f;
		viewport.max_depth = 1.0f;
		SDL_SetGPUViewport(pass->render_pass, &viewport);
	}

	if (desc->scissor.width > 0 && desc->scissor.height > 0) {
		if (pass_clamp_scissor(pass, &desc->scissor, &scissor)) {
			SDL_SetGPUScissor(pass->render_pass, &scissor);
		}
	}

	return pass;
}

void Aeron_EndRenderPass(AeronRenderPass* pass) {
	if (!pass) {
		return;
	}

	if (pass->render_pass) {
		SDL_EndGPURenderPass(pass->render_pass);
		pass->render_pass = NULL;
	}
	if (pass->debug_group_open) {
		AeronGpuDebug_Pop(pass->command_buffer);
		pass->debug_group_open = 0;
	}
	pass->owner->render_pass_active = 0;

	SDL_free(pass);
}

AeronSampleCount Aeron_RenderPassGetSampleCount(const AeronRenderPass* pass) {
	return pass && Aeron_IsValidSampleCount(pass->sample_count) ? pass->sample_count : AERON_SAMPLE_COUNT_1;
}

AeronTextureFormat Aeron_RenderPassGetDepthFormat(const AeronRenderPass* pass) {
	return pass ? pass->depth_format : AERON_TEXTURE_FORMAT_UNKNOWN;
}

AeronComputePass* Aeron_BeginComputePass(const AeronComputePassDesc* desc) {
	SDL_GPUStorageTextureReadWriteBinding textures[AERON_MAX_COMPUTE_WRITE_TEXTURES];
	SDL_GPUStorageBufferReadWriteBinding  buffers[AERON_MAX_COMPUTE_WRITE_BUFFERS];
	AeronCommandBuffer*                   command_buffer;
	AeronComputePass*                     pass;
	uint32_t                              i;

	if (!g_aeron.gpu_device || !desc || !desc->command_buffer || !desc->command_buffer->command_buffer ||
		desc->command_buffer->failed || desc->command_buffer->render_pass_active ||
		(desc->write_texture_count > 0 && !desc->write_textures) ||
		(desc->write_buffer_count > 0 && !desc->write_buffers) ||
		desc->write_texture_count > AERON_MAX_COMPUTE_WRITE_TEXTURES ||
		desc->write_buffer_count > AERON_MAX_COMPUTE_WRITE_BUFFERS) {
		return NULL;
	}
	command_buffer = desc->command_buffer;
	if (command_buffer->compute_pass_active) {
		Aeron_LogError("aeron", "Nested compute passes are not supported on one command buffer");
		return NULL;
	}

	for (i = 0; i < desc->write_texture_count; ++i) {
		AeronTexture* texture = desc->write_textures[i].texture;
		if (!texture || !texture->texture ||
			(texture->usage & (AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE |
							   AERON_TEXTURE_USAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE)) == 0 ||
			desc->write_textures[i].mip_level >= (uint32_t)texture->mip_count) {
			return NULL;
		}
		textures[i].texture   = texture->texture;
		textures[i].mip_level = desc->write_textures[i].mip_level;
		textures[i].layer     = desc->write_textures[i].layer;
		textures[i].cycle     = desc->write_textures[i].cycle != 0;
	}
	for (i = 0; i < desc->write_buffer_count; ++i) {
		AeronBuffer* buffer = desc->write_buffers[i].buffer;
		if (!buffer || !buffer->buffer || (buffer->usage & AERON_BUFFER_USAGE_COMPUTE_STORAGE_WRITE) == 0) {
			return NULL;
		}
		buffers[i].buffer = buffer->buffer;
		buffers[i].cycle  = desc->write_buffers[i].cycle != 0;
	}

	pass = &command_buffer->active_compute_pass;
	SDL_zero(*pass);
	pass->external       = command_buffer;
	pass->command_buffer = command_buffer->command_buffer;
	AeronGpuDebug_Push(pass->command_buffer, desc->debug_label);
	pass->debug_group_open = desc->debug_label != NULL;
	pass->compute_pass     = SDL_BeginGPUComputePass(
		pass->command_buffer, desc->write_texture_count ? textures : NULL, desc->write_texture_count,
		desc->write_buffer_count ? buffers : NULL, desc->write_buffer_count);
	if (!pass->compute_pass) {
		Aeron_LogError("aeron", "SDL_BeginGPUComputePass failed: %s", SDL_GetError());
		if (pass->debug_group_open) {
			AeronGpuDebug_Pop(pass->command_buffer);
		}
		SDL_zero(*pass);
		Aeron_CommandBufferMarkFailed(command_buffer);
		return NULL;
	}
	command_buffer->compute_pass_active = 1;
	return pass;
}

void Aeron_EndComputePass(AeronComputePass* pass) {
	AeronCommandBuffer* command_buffer;

	if (!pass) {
		return;
	}
	command_buffer = pass->external;
	if (!command_buffer || !command_buffer->compute_pass_active ||
		pass != &command_buffer->active_compute_pass) {
		return;
	}
	if (pass->compute_pass) {
		SDL_EndGPUComputePass(pass->compute_pass);
	}
	if (pass->debug_group_open) {
		AeronGpuDebug_Pop(pass->command_buffer);
	}
	SDL_zero(*pass);
	command_buffer->compute_pass_active = 0;
}

void Aeron_BindComputePipeline(AeronComputePass* pass, AeronComputePipeline* pipeline) {
	if (!pass || !pass->compute_pass || !pipeline || !pipeline->pipeline) {
		return;
	}
	SDL_BindGPUComputePipeline(pass->compute_pass, pipeline->pipeline);
}

void Aeron_BindComputeTextureSampler(AeronComputePass* pass, uint32_t slot, AeronTexture* texture,
									 AeronSampler* sampler) {
	SDL_GPUTextureSamplerBinding binding;

	if (!pass || !pass->compute_pass || !texture || !texture->texture || !sampler || !sampler->sampler ||
		(texture->usage & AERON_TEXTURE_USAGE_SAMPLED) == 0) {
		return;
	}
	binding.texture = texture->texture;
	binding.sampler = sampler->sampler;
	SDL_BindGPUComputeSamplers(pass->compute_pass, slot, &binding, 1);
}

void Aeron_BindComputeStorageTexture(AeronComputePass* pass, uint32_t slot, AeronTexture* texture) {
	if (!pass || !pass->compute_pass || !texture || !texture->texture ||
		(texture->usage & AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ) == 0) {
		return;
	}
	SDL_BindGPUComputeStorageTextures(pass->compute_pass, slot, &texture->texture, 1);
}

void Aeron_BindComputeStorageBuffer(AeronComputePass* pass, uint32_t slot, AeronBuffer* buffer) {
	if (!pass || !pass->compute_pass || !buffer || !buffer->buffer ||
		(buffer->usage & AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ) == 0) {
		return;
	}
	SDL_BindGPUComputeStorageBuffers(pass->compute_pass, slot, &buffer->buffer, 1);
	g_aeron.render_data_stats.storage_buffer_bind_count++;
}

void Aeron_BindComputeUniformData(AeronComputePass* pass, uint32_t slot, const void* data, uint32_t size) {
	if (!pass || !pass->command_buffer || !data || size == 0) {
		return;
	}
	if (size > AERON_MAX_UNIFORM_DATA_SIZE) {
		SDL_LogError(SDL_LOG_CATEGORY_RENDER,
					 "Aeron_BindComputeUniformData rejected slot %u: %u bytes exceeds the %u-byte "
					 "uniform limit; use a storage buffer",
					 slot, size, AERON_MAX_UNIFORM_DATA_SIZE);
		return;
	}
	SDL_PushGPUComputeUniformData(pass->command_buffer, slot, data, size);
	Aeron_RecordUniformPush(size);
}

void Aeron_DispatchCompute(AeronComputePass* pass, uint32_t group_count_x, uint32_t group_count_y,
						   uint32_t group_count_z) {
	if (!pass || !pass->compute_pass || group_count_x == 0 || group_count_y == 0 || group_count_z == 0) {
		return;
	}
	SDL_DispatchGPUCompute(pass->compute_pass, group_count_x, group_count_y, group_count_z);
}

int Aeron_CopyTextureCmd(AeronCommandBuffer* command_buffer, const AeronTextureCopyDesc* desc) {
	SDL_GPUTextureLocation source;
	SDL_GPUTextureLocation destination;
	SDL_GPUCopyPass*       copy_pass;

	if (!command_buffer || !command_buffer->command_buffer || command_buffer->failed ||
		command_buffer->compute_pass_active || command_buffer->render_pass_active || !desc || !desc->source ||
		!desc->source->texture || !desc->destination || !desc->destination->texture ||
		desc->source_mip_level >= (uint32_t)desc->source->mip_count ||
		desc->destination_mip_level >= (uint32_t)desc->destination->mip_count || desc->width == 0 ||
		desc->height == 0) {
		return 0;
	}
	/* An external texture, such as a headset image, can't be read. */
	if (desc->source->external) {
		Aeron_LogError("aeron", "A texture copy can't read an external texture");
		Aeron_CommandBufferMarkFailed(command_buffer);
		return 0;
	}

	SDL_zero(source);
	source.texture   = desc->source->texture;
	source.mip_level = desc->source_mip_level;
	source.layer     = desc->source_layer;
	source.x         = desc->source_x;
	source.y         = desc->source_y;
	source.z         = desc->source_z;
	SDL_zero(destination);
	destination.texture   = desc->destination->texture;
	destination.mip_level = desc->destination_mip_level;
	destination.layer     = desc->destination_layer;
	destination.x         = desc->destination_x;
	destination.y         = desc->destination_y;
	destination.z         = desc->destination_z;

	copy_pass = SDL_BeginGPUCopyPass(command_buffer->command_buffer);
	if (!copy_pass) {
		Aeron_LogError("aeron", "SDL_BeginGPUCopyPass failed for texture copy: %s", SDL_GetError());
		Aeron_CommandBufferMarkFailed(command_buffer);
		return 0;
	}
	SDL_CopyGPUTextureToTexture(copy_pass, &source, &destination, desc->width, desc->height,
								desc->depth ? desc->depth : 1u, desc->cycle != 0 && !desc->destination->external);
	SDL_EndGPUCopyPass(copy_pass);
	return 1;
}

void Aeron_BindGraphicsPipeline(AeronRenderPass* pass, AeronGraphicsPipeline* pipeline) {
	if (!pass || !pass->render_pass || !pipeline || !pipeline->pipeline) {
		return;
	}

	SDL_BindGPUGraphicsPipeline(pass->render_pass, pipeline->pipeline);
}

void Aeron_BindVertexBuffer(AeronRenderPass* pass, uint32_t slot, AeronBuffer* buffer, uint32_t offset) {
	SDL_GPUBufferBinding binding;

	if (!pass || !pass->render_pass || !buffer || !buffer->buffer || offset >= buffer->size ||
		(buffer->usage & AERON_BUFFER_USAGE_VERTEX) == 0) {
		return;
	}

	SDL_zero(binding);
	binding.buffer = buffer->buffer;
	binding.offset = offset;
	SDL_BindGPUVertexBuffers(pass->render_pass, slot, &binding, 1);
}

void Aeron_BindIndexBuffer(AeronRenderPass* pass, AeronBuffer* buffer, AeronIndexFormat format,
						   uint32_t offset) {
	SDL_GPUBufferBinding    binding;
	SDL_GPUIndexElementSize element_size;

	if (!pass || !pass->render_pass || !buffer || !buffer->buffer || offset >= buffer->size ||
		(buffer->usage & AERON_BUFFER_USAGE_INDEX) == 0) {
		return;
	}

	element_size =
		format == AERON_INDEX_FORMAT_UINT32 ? SDL_GPU_INDEXELEMENTSIZE_32BIT : SDL_GPU_INDEXELEMENTSIZE_16BIT;

	SDL_zero(binding);
	binding.buffer = buffer->buffer;
	binding.offset = offset;
	SDL_BindGPUIndexBuffer(pass->render_pass, &binding, element_size);
}

void Aeron_BindTextureSampler(AeronRenderPass* pass, AeronShaderStage stage, uint32_t slot,
							  AeronTexture* texture, AeronSampler* sampler) {
	SDL_GPUTextureSamplerBinding binding;

	if (!pass || !pass->render_pass || !texture || !texture->texture || !sampler || !sampler->sampler ||
		(texture->usage & AERON_TEXTURE_USAGE_SAMPLED) == 0) {
		return;
	}

	SDL_zero(binding);
	binding.texture = texture->texture;
	binding.sampler = sampler->sampler;

	if (stage == AERON_SHADER_STAGE_VERTEX) {
		SDL_BindGPUVertexSamplers(pass->render_pass, slot, &binding, 1);
	} else {
		SDL_BindGPUFragmentSamplers(pass->render_pass, slot, &binding, 1);
	}
}

void Aeron_BindStorageBuffer(AeronRenderPass* pass, AeronShaderStage stage, uint32_t slot,
							 AeronBuffer* buffer) {
	if (!pass || !pass->render_pass || !buffer || !buffer->buffer ||
		(buffer->usage & AERON_BUFFER_USAGE_STORAGE) == 0) {
		return;
	}

	if (stage == AERON_SHADER_STAGE_VERTEX) {
		SDL_BindGPUVertexStorageBuffers(pass->render_pass, slot, &buffer->buffer, 1);
	} else {
		SDL_BindGPUFragmentStorageBuffers(pass->render_pass, slot, &buffer->buffer, 1);
	}
	g_aeron.render_data_stats.storage_buffer_bind_count++;
}

void Aeron_BindStorageTexture(AeronRenderPass* pass, AeronShaderStage stage, uint32_t slot,
							  AeronTexture* texture) {
	if (!pass || !pass->render_pass || !texture || !texture->texture ||
		(texture->usage & AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ) == 0) {
		return;
	}

	if (stage == AERON_SHADER_STAGE_VERTEX) {
		SDL_BindGPUVertexStorageTextures(pass->render_pass, slot, &texture->texture, 1);
	} else {
		SDL_BindGPUFragmentStorageTextures(pass->render_pass, slot, &texture->texture, 1);
	}
}

static int Aeron_TextureFormatSupportedForType(AeronTextureFormat format, SDL_GPUTextureType type,
											   uint32_t usage) {
	SDL_GPUTextureFormat     sdl_format;
	SDL_GPUTextureUsageFlags sdl_usage;

	if (!g_aeron.gpu_device) {
		return 0;
	}

	sdl_format = Aeron_ToSdlTextureFormat(format);
	sdl_usage  = Aeron_ToSdlTextureUsage(usage);
	if (sdl_format == SDL_GPU_TEXTUREFORMAT_INVALID || sdl_usage == 0) {
		return 0;
	}

	return SDL_GPUTextureSupportsFormat(g_aeron.gpu_device, sdl_format, type, sdl_usage) ? 1 : 0;
}

int Aeron_TextureFormatSupported(AeronTextureFormat format, uint32_t usage) {
	return Aeron_TextureFormatSupportedForType(format, SDL_GPU_TEXTURETYPE_2D, usage);
}

int Aeron_TextureDescSupported(const AeronTextureDesc* desc) {
	SDL_GPUTextureType type;
	uint32_t           layers;
	return desc && Aeron_TextureDescType(desc, &type, &layers) &&
		   Aeron_TextureFormatSupportedForType(desc->format, type, desc->usage);
}

int Aeron_TextureFormatSupportsSampleCount(AeronTextureFormat format, AeronSampleCount sample_count) {
	SDL_GPUTextureFormat sdl_format;

	if (!g_aeron.gpu_device || !Aeron_IsValidSampleCount(sample_count)) {
		return 0;
	}
	sdl_format = Aeron_ToSdlTextureFormat(format);
	if (sdl_format == SDL_GPU_TEXTUREFORMAT_INVALID) {
		return 0;
	}
	return SDL_GPUTextureSupportsSampleCount(g_aeron.gpu_device, sdl_format,
											 Aeron_ToSdlSampleCount(sample_count))
			   ? 1
			   : 0;
}

uint32_t Aeron_BufferSize(const AeronBuffer* buffer) { return buffer ? buffer->size : 0; }

uint32_t Aeron_BufferUsageFlags(const AeronBuffer* buffer) { return buffer ? buffer->usage : 0; }

void Aeron_BindUniformData(AeronRenderPass* pass, AeronShaderStage stage, uint32_t slot, const void* data,
						   uint32_t size) {
	if (!pass || !pass->command_buffer || !data || size == 0) {
		return;
	}
	if (stage != AERON_SHADER_STAGE_VERTEX && stage != AERON_SHADER_STAGE_FRAGMENT) {
		return;
	}
	if (size > AERON_MAX_UNIFORM_DATA_SIZE) {
		const char* stage_name = stage == AERON_SHADER_STAGE_VERTEX ? "vertex" : "fragment";
		SDL_LogError(SDL_LOG_CATEGORY_RENDER,
					 "Aeron_BindUniformData rejected %s slot %u: %u bytes exceeds the %u-byte "
					 "uniform limit; use a storage buffer",
					 stage_name, slot, size, AERON_MAX_UNIFORM_DATA_SIZE);
		return;
	}

	if (stage == AERON_SHADER_STAGE_VERTEX) {
		SDL_PushGPUVertexUniformData(pass->command_buffer, slot, data, size);
	} else {
		SDL_PushGPUFragmentUniformData(pass->command_buffer, slot, data, size);
	}
	Aeron_RecordUniformPush(size);
}

void Aeron_GetRenderDataStats(AeronRenderDataStats* out_stats) {
	if (out_stats) {
		*out_stats = g_aeron.render_data_stats;
	}
}

void Aeron_SetViewport(AeronRenderPass* pass, const AeronRectI* rect) {
	SDL_GPUViewport viewport;

	if (!pass || !pass->render_pass || !rect || rect->width <= 0 || rect->height <= 0) {
		return;
	}

	viewport.x         = (float)rect->x;
	viewport.y         = (float)rect->y;
	viewport.w         = (float)rect->width;
	viewport.h         = (float)rect->height;
	viewport.min_depth = 0.0f;
	viewport.max_depth = 1.0f;
	SDL_SetGPUViewport(pass->render_pass, &viewport);
}

void Aeron_SetScissor(AeronRenderPass* pass, const AeronRectI* rect) {
	SDL_Rect scissor;

	if (!pass || !pass->render_pass || !rect || rect->width <= 0 || rect->height <= 0) {
		return;
	}
	if (pass_clamp_scissor(pass, rect, &scissor)) {
		SDL_SetGPUScissor(pass->render_pass, &scissor);
	}
}

void Aeron_Draw(AeronRenderPass* pass, uint32_t vertex_count, uint32_t first_vertex) {
	if (!pass || !pass->render_pass || pass->scissor_empty || vertex_count == 0) {
		return;
	}

	g_aeron.render_data_stats.draw_count++;
	SDL_DrawGPUPrimitives(pass->render_pass, vertex_count, 1, first_vertex, 0);
}

void Aeron_DrawIndexed(AeronRenderPass* pass, uint32_t index_count, uint32_t first_index,
					   int32_t vertex_offset) {
	if (!pass || !pass->render_pass || pass->scissor_empty || index_count == 0) {
		return;
	}

	g_aeron.render_data_stats.draw_count++;
	SDL_DrawGPUIndexedPrimitives(pass->render_pass, index_count, 1, first_index, vertex_offset, 0);
}

void Aeron_DrawInstanced(AeronRenderPass* pass, uint32_t vertex_count, uint32_t instance_count,
						 uint32_t first_vertex) {
	if (!pass || !pass->render_pass || pass->scissor_empty || vertex_count == 0 || instance_count == 0) {
		return;
	}

	g_aeron.render_data_stats.draw_count++;
	SDL_DrawGPUPrimitives(pass->render_pass, vertex_count, instance_count, first_vertex, 0);
}

void Aeron_DrawIndexedInstanced(AeronRenderPass* pass, uint32_t index_count, uint32_t instance_count,
								uint32_t first_index, int32_t vertex_offset) {
	if (!pass || !pass->render_pass || pass->scissor_empty || index_count == 0 || instance_count == 0) {
		return;
	}

	g_aeron.render_data_stats.draw_count++;
	SDL_DrawGPUIndexedPrimitives(pass->render_pass, index_count, instance_count, first_index, vertex_offset,
								 0);
}

int Aeron_TextureGetWidth(const AeronTexture* texture) {
	if (!texture) {
		return 0;
	}

	return texture->width;
}

int Aeron_TextureGetHeight(const AeronTexture* texture) {
	if (!texture) {
		return 0;
	}

	return texture->height;
}

AeronTextureFormat Aeron_TextureGetFormat(const AeronTexture* texture) {
	if (!texture) {
		return AERON_TEXTURE_FORMAT_UNKNOWN;
	}

	return texture->format;
}

int Aeron_TextureFormatIsSrgb(AeronTextureFormat format) {
	return format == AERON_TEXTURE_FORMAT_RGBA8_SRGB || format == AERON_TEXTURE_FORMAT_BGRA8_SRGB ||
		   format == AERON_TEXTURE_FORMAT_BC1_RGBA_SRGB || format == AERON_TEXTURE_FORMAT_BC3_RGBA_SRGB ||
		   format == AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB;
}

AeronTextureFormat Aeron_TextureFormatWithoutSrgb(AeronTextureFormat format) {
	switch (format) {
		case AERON_TEXTURE_FORMAT_RGBA8_SRGB:
			return AERON_TEXTURE_FORMAT_RGBA8_UNORM;
		case AERON_TEXTURE_FORMAT_BGRA8_SRGB:
			return AERON_TEXTURE_FORMAT_BGRA8_UNORM;
		case AERON_TEXTURE_FORMAT_BC1_RGBA_SRGB:
			return AERON_TEXTURE_FORMAT_BC1_RGBA_UNORM;
		case AERON_TEXTURE_FORMAT_BC3_RGBA_SRGB:
			return AERON_TEXTURE_FORMAT_BC3_RGBA_UNORM;
		case AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB:
			return AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM;
		default:
			return format;
	}
}

int Aeron_TextureGetMipCount(const AeronTexture* texture) { return texture ? texture->mip_count : 0; }

uint32_t Aeron_TextureGetUsage(const AeronTexture* texture) { return texture ? texture->usage : 0; }

void Aeron_ClearRenderSubmissions(void) {
	g_aeron.render_submission_generation = g_aeron.render_submission_generation == UINT16_MAX
											   ? 1
											   : (uint16_t)(g_aeron.render_submission_generation + 1u);
	g_aeron.render_layer_count           = 0;
	g_aeron.pixel_layer_upload_count     = 0;
	g_aeron.xr_mirror_submitted          = 0;
}
