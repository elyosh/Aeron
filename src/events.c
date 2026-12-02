#include "internal.h"

static int Aeron_ClampInt(int value, int min_value, int max_value) {
	if (value < min_value) {
		return min_value;
	}

	if (value > max_value) {
		return max_value;
	}

	return value;
}

static int Aeron_ScaleAxisToLogical(int value, int source_size, int target_size) {
	if (source_size > 0 && source_size != target_size) {
		value = (int)(((int64_t)value * target_size) / source_size);
	}

	return Aeron_ClampInt(value, 0, target_size - 1);
}

static void Aeron_ClearMouseActivity(AeronInputSnapshot* input) {
	input->mouse.relative_x             = 0.0f;
	input->mouse.relative_y             = 0.0f;
	input->mouse.buttons                = 0;
	input->mouse.pressed_buttons        = 0;
	input->mouse.released_buttons       = 0;
	input->mouse.double_clicked_buttons = 0;
}

static int Aeron_UpdateRawMouseFromPlatform(AeronInputSnapshot* input) {
	float global_x;
	float global_y;
	int   window_x;
	int   window_y;

	SDL_GetGlobalMouseState(&global_x, &global_y);
	if (!SDL_GetWindowPosition(g_aeron.window, &window_x, &window_y)) {
		return 0;
	}

	input->mouse.raw_x = (int)(global_x - (float)window_x);
	input->mouse.raw_y = (int)(global_y - (float)window_y);
	return 1;
}

static int Aeron_RawMouseInsideWindow(const AeronInputSnapshot* input) {
	return input->window_width > 0 && input->window_height > 0 && input->mouse.raw_x >= 0 &&
		   input->mouse.raw_y >= 0 && input->mouse.raw_x < input->window_width &&
		   input->mouse.raw_y < input->window_height;
}

static void Aeron_UpdateLogicalMouse(AeronInputSnapshot* input, const SDL_Rect* content_rect,
									 int has_mouse_position) {
	int content_mouse_x;
	int content_mouse_y;

	if (g_aeron.relative_mouse_enabled) {
		input->mouse.inside_content = input->has_focus;
		if (!input->has_focus) {
			Aeron_ClearMouseActivity(input);
		}
		return;
	}

	if (!has_mouse_position) {
		input->mouse.inside_content = 0;
		Aeron_ClearMouseActivity(input);
		return;
	}

	input->mouse.inside_content =
		content_rect->w > 0 && content_rect->h > 0 && input->mouse.raw_x >= content_rect->x &&
		input->mouse.raw_y >= content_rect->y && input->mouse.raw_x < content_rect->x + content_rect->w &&
		input->mouse.raw_y < content_rect->y + content_rect->h;
	if (!input->mouse.inside_content) {
		Aeron_ClearMouseActivity(input);
		return;
	}

	content_mouse_x = input->mouse.raw_x - content_rect->x;
	content_mouse_y = input->mouse.raw_y - content_rect->y;
	input->mouse.x  = Aeron_ScaleAxisToLogical(content_mouse_x, content_rect->w, g_aeron.logical_width);
	input->mouse.y  = Aeron_ScaleAxisToLogical(content_mouse_y, content_rect->h, g_aeron.logical_height);
	/* relative_x/y stay the event-accumulated raw deltas in both pointer
	 * modes; consumers wanting logical-space deltas diff x/y instead. */
}

/* While a VR session runs, the user can't see the desktop, and a click
 * outside the picture would give the keyboard to another window. So the
 * pointer is kept inside the picture while the window has the focus. */
static void Aeron_UpdateMouseConfinement(const SDL_Rect* content_rect) {
	const int window_focus = (SDL_GetWindowFlags(g_aeron.window) & SDL_WINDOW_INPUT_FOCUS) != 0;
	const int confine      = Aeron_XrSessionRunning() && window_focus && !g_aeron.relative_mouse_enabled &&
							 content_rect->w > 0 && content_rect->h > 0;

	if (!confine) {
		if (g_aeron.mouse_confined) {
			SDL_SetWindowMouseRect(g_aeron.window, NULL);
			g_aeron.mouse_confined = 0;
		}
		return;
	}
	if (g_aeron.mouse_confined && SDL_RectsEqual(&g_aeron.mouse_confine_rect, content_rect)) {
		return;
	}
	if (SDL_SetWindowMouseRect(g_aeron.window, content_rect)) {
		g_aeron.mouse_confined     = 1;
		g_aeron.mouse_confine_rect = *content_rect;
	}
}

void Aeron_PumpEvents(void) {
	SDL_Event event;

	if (!g_aeron.initialized) {
		return;
	}

	while (SDL_PollEvent(&event)) {
		if (Aeron_DebugUiHandleEvent(&event)) {
			continue;
		}
		Aeron_HandleEvent(&event);
	}
}

int32_t Aeron_BeginFrame(void) {
	SDL_Rect content_rect;
	uint64_t window_flags;
	int      has_platform_position;
	int      has_mouse_position;
	uint64_t now_us;
	uint64_t delta_us;

	if (!g_aeron.initialized) {
		return 0;
	}
	Aeron_AudioRecordFlush();

	/* Throttle before sampling input so time spent waiting for the next
	 * frame does not age the state used to build this frame. While a VR
	 * session runs, the headset sets the pace, not the window's display. */
	AeronXr_PollEvents();
	if (Aeron_XrSessionRunning()) {
		if (!AeronXr_BeginFrame()) {
			return 0;
		}
	} else if (!Aeron_WaitForPresentationSlot()) {
		Aeron_RequestFatalRendererError("waiting for the next presentation slot");
		return 0;
	}

	Aeron_LogFramePipelines();
	Aeron_ClearRenderSubmissions();
	SDL_zero(g_aeron.render_data_stats);
	/* Re-asserted every frame, so a UI that stops drawing releases text input. */
	Aeron_SyncTextInput(Aeron_DebugUiWantsTextInput());
	g_aeron.text_input_ui_editing = 0;
	Aeron_BeginInputFrame(&g_aeron.input);
	Aeron_PumpEvents();
	/* Flip the swapchain composition here, between the event pump and any
	 * frame work, so it never runs while a pass or the overlay is recording. */
	Aeron_ApplyPendingOutputHdr();
	Aeron_UpdateControllers(&g_aeron.input);
	AeronXr_UpdateHands(&g_aeron.input);
	AeronHeadTracker_Update();
	Aeron_UpdatePresentationPixelSize();
	SDL_GetWindowSize(g_aeron.window, &g_aeron.input.window_width, &g_aeron.input.window_height);
	Aeron_ComputePresentationRect(g_aeron.input.window_width, g_aeron.input.window_height, &content_rect);
	window_flags            = SDL_GetWindowFlags(g_aeron.window);
	/* A VR player who only uses the controllers may never click the desktop
	 * window. So the application has the focus while the window has it, or
	 * while the headset has the user's input focus. Keys still only arrive
	 * while the window has the focus. */
	g_aeron.input.has_focus = (window_flags & SDL_WINDOW_INPUT_FOCUS) != 0 || Aeron_XrFocused();
	has_platform_position   = Aeron_UpdateRawMouseFromPlatform(&g_aeron.input);
	has_mouse_position      = has_platform_position && Aeron_RawMouseInsideWindow(&g_aeron.input);
	Aeron_UpdateLogicalMouse(&g_aeron.input, &content_rect, has_mouse_position);
	Aeron_UpdateMouseConfinement(&content_rect);
	AeronXr_UpdatePointer(&g_aeron.input);
	Aeron_DebugUiFilterInput(&g_aeron.input);

	now_us   = Aeron_NowUs();
	delta_us = now_us - g_aeron.last_frame_us;
	if (delta_us > AERON_MAX_DELTA_US) {
		delta_us = AERON_MAX_DELTA_US;
	}
	g_aeron.last_frame_us = now_us;

	return (int32_t)delta_us;
}
