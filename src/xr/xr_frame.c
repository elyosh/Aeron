/* The OpenXR frame: xrWaitFrame at the start of an Aeron frame, xrBeginFrame
 * when its rendering starts, xrEndFrame at its end. While the session runs,
 * xrWaitFrame paces the application at the headset's rate. The game logic
 * runs between xrWaitFrame and xrBeginFrame, because the runtime counts the
 * time from xrBeginFrame as rendering time. xrEndFrame gives the runtime the
 * frame's layers: the eye images and the virtual screen. */

#include "../internal.h"
#include "xr_internal.h"

/* Moves the rig's origin to the head: its position and its yaw. It needs
 * the head's pose, so it runs inside a frame. It stays pending while the
 * runtime doesn't track the head. */
static void xr_apply_recenter(void) {
	XrSpaceLocation head = { .type = XR_TYPE_SPACE_LOCATION };
	const XrResult  result =
		g_xr.fn.xrLocateSpace(g_xr.view_space, g_xr.local_space, g_xr.frame_display_time, &head);
	const XrSpaceLocationFlags needed =
		XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
	if (XR_FAILED(result) || (head.locationFlags & needed) != needed)
		return;

	XrPosef origin;
	AeronXr_LevelOrigin(&head.pose, &origin);
	const XrReferenceSpaceCreateInfo info = {
		.type                 = XR_TYPE_REFERENCE_SPACE_CREATE_INFO,
		.referenceSpaceType   = XR_REFERENCE_SPACE_TYPE_LOCAL,
		.poseInReferenceSpace = origin,
	};
	XrSpace rig_space = XR_NULL_HANDLE;
	if (XR_FAILED(g_xr.fn.xrCreateReferenceSpace(g_xr.machine.session, &info, &rig_space)))
		return;
	g_xr.fn.xrDestroySpace(g_xr.rig_space);
	g_xr.rig_space        = rig_space;
	g_xr.recenter_pending = 0;
	g_xr.machine.generation++;
	Aeron_LogInfo("aeron.xr", "recentred the view on the headset");
}

int AeronXr_BeginFrame(void) {
	char error[256];

	if (!g_xr.machine.running || g_xr.failed)
		return 1;
	/* The application skipped Aeron_Present for the last frame. */
	if (!AeronXr_EndFrame())
		return 0;
	/* Wait here, before xrWaitFrame, so the runtime doesn't count the wait as
	 * part of the new frame, and the display time it predicts stays
	 * accurate. */
	Aeron_XrWaitForOlderFrame();

	const XrFrameWaitInfo wait_info = { .type = XR_TYPE_FRAME_WAIT_INFO };
	XrFrameState          state     = { .type = XR_TYPE_FRAME_STATE };
	XrResult              result    = g_xr.fn.xrWaitFrame(g_xr.machine.session, &wait_info, &state);
	if (XR_FAILED(result)) {
		AeronXr_ResultError(error, sizeof error, "could not wait for the headset's next frame", result);
		AeronXr_Fail(error);
		return 0;
	}
	g_xr.frame_waited        = 1;
	g_xr.frame_display_time  = state.predictedDisplayTime;
	g_xr.frame_should_render = state.shouldRender == XR_TRUE;
	g_xr.frame_period        = state.predictedDisplayPeriod > 0 ? state.predictedDisplayPeriod : 0;
	if (g_xr.recenter_pending)
		xr_apply_recenter();
	return 1;
}

int Aeron_XrBeginRendering(void) {
	if (!g_xr.frame_waited || g_xr.frame_open || g_xr.failed)
		return !g_xr.failed;
	const XrFrameBeginInfo begin_info = { .type = XR_TYPE_FRAME_BEGIN_INFO };
	const XrResult         result     = g_xr.fn.xrBeginFrame(g_xr.machine.session, &begin_info);
	if (XR_FAILED(result)) {
		char error[256];
		AeronXr_ResultError(error, sizeof error, "could not begin the headset's frame", result);
		AeronXr_Fail(error);
		return 0;
	}
	g_xr.frame_open = 1;
	return 1;
}

/* The layer that shows the two eye images. */
static void xr_fill_projection(XrCompositionLayerProjection* layer, XrCompositionLayerProjectionView views[2],
							   int blended) {
	for (int eye = 0; eye < 2; eye++) {
		views[eye] = (XrCompositionLayerProjectionView) {
			.type     = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
			.pose     = g_xr.located_views[eye].pose,
			.fov      = g_xr.located_views[eye].fov,
			.subImage = {
				.swapchain = g_xr.eyes[eye].tracker.swapchain,
				.imageRect = { { 0, 0 }, { g_xr.view_width, g_xr.view_height } },
			},
		};
	}
	*layer = (XrCompositionLayerProjection) {
		.type       = XR_TYPE_COMPOSITION_LAYER_PROJECTION,
		.layerFlags = blended ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0,
		.space      = g_xr.rig_space,
		.viewCount  = 2,
		.views      = views,
	};
}

/* Where the virtual screen is: its distance straight ahead of the rig's
 * origin, and its size in metres. */
static void xr_screen_rect(float* distance, float* width, float* height) {
	const AeronStartupOptions* options = &g_aeron.xr_options;
	*distance = options->xr_screen_distance_m > 0.0f ? options->xr_screen_distance_m
													 : AERON_XR_SCREEN_DEFAULT_DISTANCE_M;
	*width =
		(options->xr_screen_width_m > 0.0f ? options->xr_screen_width_m : AERON_XR_SCREEN_DEFAULT_WIDTH_M) *
		(g_aeron.xr_screen_scale > 0.0f ? g_aeron.xr_screen_scale : 1.0f);
	*height = *width * (float)g_xr.screen.height / (float)g_xr.screen.width;
}

/* The layer that shows the virtual screen: a flat rectangle straight ahead
 * of the rig's origin. Its colours are premultiplied by alpha. */
static void xr_fill_screen(XrCompositionLayerQuad* layer) {
	float distance, width, height;
	xr_screen_rect(&distance, &width, &height);
	*layer = (XrCompositionLayerQuad) {
		.type          = XR_TYPE_COMPOSITION_LAYER_QUAD,
		.layerFlags    = g_xr.screen_transparent ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0,
		.space         = g_xr.rig_space,
		.eyeVisibility = XR_EYE_VISIBILITY_BOTH,
		.subImage = {
			.swapchain = g_xr.screen.tracker.swapchain,
			.imageRect = { { 0, 0 }, { g_xr.screen.width, g_xr.screen.height } },
		},
		.pose = { .orientation = { 0.0f, 0.0f, 0.0f, 1.0f }, .position = { 0.0f, 0.0f, -distance } },
		.size = { width, height },
	};
}

/* The layer that shows the panel. Its colours are premultiplied by alpha. */
static void xr_fill_panel(XrCompositionLayerQuad* layer) {
	const AeronXrPanelDesc* desc = &g_xr.panel_desc;
	*layer = (XrCompositionLayerQuad) {
		.type          = XR_TYPE_COMPOSITION_LAYER_QUAD,
		.layerFlags    = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
		.space         = g_xr.rig_space,
		.eyeVisibility = XR_EYE_VISIBILITY_BOTH,
		.subImage = {
			.swapchain = g_xr.panel.tracker.swapchain,
			.imageRect = { { 0, 0 }, { g_xr.panel.width, g_xr.panel.height } },
		},
		.pose = {
			.orientation = { desc->pose.orientation[0], desc->pose.orientation[1], desc->pose.orientation[2],
							 desc->pose.orientation[3] },
			.position    = { desc->pose.position_m[0], desc->pose.position_m[1], desc->pose.position_m[2] },
		},
		.size = { desc->width_m, desc->width_m * (float)g_xr.panel.height / (float)g_xr.panel.width },
	};
}

int Aeron_XrScreenQuad(AeronViewPose* pose, float* width_m, float* height_m) {
	float distance, width, height;
	if (!g_xr.machine.running || g_xr.failed || !g_xr.screen_shown || g_xr.screen.width <= 0)
		return 0;
	xr_screen_rect(&distance, &width, &height);
	if (pose) {
		*pose               = (AeronViewPose) { .orientation = { 0.0f, 0.0f, 0.0f, 1.0f } };
		pose->position_m[2] = -distance;
	}
	if (width_m)
		*width_m = width;
	if (height_m)
		*height_m = height;
	return 1;
}

/* Rotates `v` by the pose's orientation. */
static void xr_rotate(const float q[4], const float v[3], float out[3]) {
	const float tx = q[1] * v[2] - q[2] * v[1] + q[3] * v[0];
	const float ty = q[2] * v[0] - q[0] * v[2] + q[3] * v[1];
	const float tz = q[0] * v[1] - q[1] * v[0] + q[3] * v[2];
	out[0]         = v[0] + 2.0f * (q[1] * tz - q[2] * ty);
	out[1]         = v[1] + 2.0f * (q[2] * tx - q[0] * tz);
	out[2]         = v[2] + 2.0f * (q[0] * ty - q[1] * tx);
}

int AeronXr_CompositeSurface(int which, float center[3], float right[3], float up[3],
							 SDL_GPUTexture** texture) {
	if (which == 0) {
		const AeronXrPanelDesc* desc = &g_xr.panel_desc;
		if (!g_xr.panel_begun || !g_xr.panel_texture || desc->width_px <= 0)
			return 0;
		const float half_width  = 0.5f * desc->width_m;
		const float half_height = half_width * (float)desc->height_px / (float)desc->width_px;
		const float x[3] = { half_width, 0.0f, 0.0f }, y[3] = { 0.0f, half_height, 0.0f };
		xr_rotate(desc->pose.orientation, x, right);
		xr_rotate(desc->pose.orientation, y, up);
		SDL_memcpy(center, desc->pose.position_m, 3 * sizeof(float));
		*texture = g_xr.panel_texture;
		return 1;
	}
	if (!g_xr.screen_visible || g_xr.screen.width <= 0)
		return 0;
	float distance, width, height;
	xr_screen_rect(&distance, &width, &height);
	center[0] = 0.0f;
	center[1] = 0.0f;
	center[2] = -distance;
	right[0]  = 0.5f * width;
	right[1] = right[2] = 0.0f;
	up[1]               = 0.5f * height;
	up[0] = up[2] = 0.0f;
	*texture      = NULL;
	return 1;
}

int AeronXr_EndFrame(void) {
	if (!g_xr.frame_waited || g_xr.failed)
		return 1;
	if (!Aeron_XrBeginRendering())
		return 0;
	g_xr.frame_waited = 0;
	g_xr.frame_open   = 0;

	/* Every command buffer that draws into the images was submitted. */
	AeronXr_ReleaseImages();
	const int show_views  = g_xr.views_submitted;
	const int show_screen = g_xr.screen_visible && g_xr.screen.tracker.released_once;
	const int views_over  = g_xr.views_over;
	const int screen_drawn = g_xr.screen_visible;
	/* The eye images already hold the screen and the panel. */
	const int composited  = g_xr.composited;
	const int show_panel  = g_xr.panel_begun && g_xr.panel.tracker.released_once && !composited;
	g_xr.panel_begun      = 0;
	g_xr.composited       = 0;
	g_xr.views_begun      = 0;
	g_xr.views_submitted  = 0;
	g_xr.views_over       = 0;
	g_xr.screen_visible   = 0;
	g_xr.screen_shown     = g_xr.frame_should_render && (show_screen || (composited && screen_drawn));
	if (g_xr.failed)
		return 0;

	/* The eye images are behind the virtual screen, unless they only hold
	 * something to show over it. */
	XrCompositionLayerProjection       projection;
	XrCompositionLayerProjectionView   projection_views[2];
	XrCompositionLayerQuad             screen;
	XrCompositionLayerQuad              panel;
	const XrCompositionLayerBaseHeader* layers[3];
	uint32_t                            layer_count = 0;
	if (g_xr.frame_should_render && show_views && !views_over) {
		xr_fill_projection(&projection, projection_views, 0);
		layers[layer_count++] = (const XrCompositionLayerBaseHeader*)&projection;
	}
	if (g_xr.frame_should_render && show_screen && !composited) {
		xr_fill_screen(&screen);
		layers[layer_count++] = (const XrCompositionLayerBaseHeader*)&screen;
	}
	if (g_xr.frame_should_render && show_panel) {
		xr_fill_panel(&panel);
		layers[layer_count++] = (const XrCompositionLayerBaseHeader*)&panel;
	}
	if (g_xr.frame_should_render && show_views && views_over) {
		/* Eye images that hold the screen too are the whole picture. */
		xr_fill_projection(&projection, projection_views, !composited);
		layers[layer_count++] = (const XrCompositionLayerBaseHeader*)&projection;
	}

	const XrFrameEndInfo end_info = {
		.type                 = XR_TYPE_FRAME_END_INFO,
		.displayTime          = g_xr.frame_display_time,
		.environmentBlendMode = g_xr.blend_mode,
		.layerCount           = layer_count,
		.layers               = layer_count ? layers : NULL,
	};
	const XrResult result = g_xr.fn.xrEndFrame(g_xr.machine.session, &end_info);
	if (XR_FAILED(result)) {
		char error[256];
		AeronXr_ResultError(error, sizeof error, "could not end the headset's frame", result);
		AeronXr_Fail(error);
		return 0;
	}
	return 1;
}
