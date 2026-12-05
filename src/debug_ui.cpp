/*
 * Aeron debug UI host: a Dear ImGui overlay over the swapchain.
 *
 * Owns the ImGui context and the SDL3 and SDL_GPU backends, routes the SDL
 * events (see the input rules in aeron/debug.h), draws the menu bar and the
 * windows that games add, and records the draws into Aeron_Present's
 * swapchain pass after layer composition.
 *
 * Built only with the AERON_DEBUG_UI CMake option. Without it, aeron/debug.h
 * has inline stubs and the engine calls go through the macros in internal.h.
 */

#include "aeron/debug.h"
#include "internal.h"

#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_sdlgpu3.h"
#include <imgui.h>
#include <imgui_internal.h>

#include <math.h>
#include <string.h>

#define AERON_DEBUG_MAX_TOOLS 48
#define AERON_DEBUG_MAX_MENUS 16
#define AERON_DEBUG_MAX_MENU_ITEMS 8
/* Windows found open in debug_ui.ini before they were added. */
#define AERON_DEBUG_MAX_SAVED_OPEN 64

/* The menu of the tools added with Aeron_DebugRegisterTool. */
static const char* const k_tools_menu = "Tools";

typedef struct AeronDebugTool {
	const char*          menu;
	const char*          title;
	AeronDebugToolFn     legacy_draw; /* Aeron_DebugRegisterTool */
	void*                legacy_user;
	AeronDebugWindowDesc window; /* Aeron_DebugAddWindow */
	int                  open;
	int                  was_open;
} AeronDebugTool;

typedef struct AeronDebugMenuItems {
	const char*      menu;
	AeronDebugMenuFn draw;
	void*            user;
} AeronDebugMenuItems;

static struct {
	bool                    initialized      = false;
	bool                    visible          = false;
	AeronDebugApplicationFn application_draw = nullptr;
	void*                   application_user = nullptr;
	AeronDebugTool          tools[AERON_DEBUG_MAX_TOOLS];
	int                     tool_count = 0;
	AeronDebugMenuItems     menu_items[AERON_DEBUG_MAX_MENU_ITEMS];
	int                     menu_item_count = 0;
	const char*             menu_order[AERON_DEBUG_MAX_MENUS];
	int                     menu_order_count = 0;
	char                    saved_open[AERON_DEBUG_MAX_SAVED_OPEN][64];
	int                     saved_open_count = 0;
	char                    ini_path[AERON_MAX_PATH];
	/* ImGui's SDL3 backend runs only while the overlay is visible. */
	bool platform_ready = false;
	/* Whether this frame has ImGui draw data. */
	bool frame_built = false;
	/* The scale applied to the style and the fonts, or 0 before the first frame. */
	float scale = 0.0f;
} g_debug;

/* ===== Saved state =================================================== */

static int Aeron_DebugWasSavedOpen(const char* title) {
	for (int i = 0; i < g_debug.saved_open_count; ++i) {
		if (strcmp(g_debug.saved_open[i], title) == 0) {
			return 1;
		}
	}
	return 0;
}

/* debug_ui.ini holds one [AeronDebug][Open] section that lists the titles of
 * the open windows, one per line, after ImGui's own window sections. */
static void* Aeron_DebugIniOpen(ImGuiContext*, ImGuiSettingsHandler*, const char* name) {
	return strcmp(name, "Open") == 0 ? (void*)&g_debug : nullptr;
}

static void Aeron_DebugIniReadLine(ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line) {
	if (!line[0] || g_debug.saved_open_count >= AERON_DEBUG_MAX_SAVED_OPEN) {
		return;
	}
	char* entry = g_debug.saved_open[g_debug.saved_open_count++];
	SDL_strlcpy(entry, line, sizeof g_debug.saved_open[0]);
	for (int i = 0; i < g_debug.tool_count; ++i) {
		if (strcmp(g_debug.tools[i].title, entry) == 0) {
			g_debug.tools[i].open = g_debug.tools[i].was_open = 1;
		}
	}
}

static void Aeron_DebugIniWriteAll(ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* out) {
	out->appendf("[%s][Open]\n", handler->TypeName);
	for (int i = 0; i < g_debug.tool_count; ++i) {
		if (g_debug.tools[i].open) {
			out->appendf("%s\n", g_debug.tools[i].title);
		}
	}
	out->append("\n");
}

/* ===== Public API ==================================================== */

extern "C" int Aeron_DebugUiAvailable(void) { return g_debug.initialized ? 1 : 0; }

extern "C" void Aeron_DebugSetApplication(AeronDebugApplicationFn draw, void* user) {
	g_debug.application_draw = draw;
	g_debug.application_user = user;
}

extern "C" void Aeron_DebugImage(AeronTexture* texture, float width, float height) {
	if (!texture || !texture->texture || texture->external || width <= 0.0f || height <= 0.0f) {
		return;
	}
	ImGui::Image((ImTextureID)(uintptr_t)texture->texture, ImVec2(width, height));
}

static AeronDebugTool* Aeron_DebugNewTool(const char* menu, const char* title) {
	if (g_debug.tool_count >= AERON_DEBUG_MAX_TOOLS) {
		Aeron_LogWarn("aeron", "debug UI: too many windows; '%s' dropped", title);
		return nullptr;
	}
	AeronDebugTool* tool = &g_debug.tools[g_debug.tool_count++];
	memset(tool, 0, sizeof *tool);
	tool->menu  = menu;
	tool->title = title;
	tool->open = tool->was_open = Aeron_DebugWasSavedOpen(title);
	return tool;
}

extern "C" void Aeron_DebugRegisterTool(const char* menu_label, AeronDebugToolFn draw, void* user) {
	if (!menu_label || !draw) {
		return;
	}
	AeronDebugTool* tool = Aeron_DebugNewTool(k_tools_menu, menu_label);
	if (tool) {
		tool->legacy_draw = draw;
		tool->legacy_user = user;
	}
}

extern "C" void Aeron_DebugAddWindow(const AeronDebugWindowDesc* desc) {
	if (!desc || !desc->menu || !desc->title || !desc->draw) {
		return;
	}
	AeronDebugTool* tool = Aeron_DebugNewTool(desc->menu, desc->title);
	if (tool) {
		tool->window = *desc;
	}
}

extern "C" void Aeron_DebugAddMenuItems(const char* menu, AeronDebugMenuFn draw, void* user) {
	if (!menu || !draw) {
		return;
	}
	if (g_debug.menu_item_count >= AERON_DEBUG_MAX_MENU_ITEMS) {
		Aeron_LogWarn("aeron", "debug UI: too many menu item groups; '%s' dropped", menu);
		return;
	}
	g_debug.menu_items[g_debug.menu_item_count++] = AeronDebugMenuItems { menu, draw, user };
}

extern "C" void Aeron_DebugSetMenuOrder(const char* const* menus, int count) {
	g_debug.menu_order_count = 0;
	for (int i = 0; menus && i < count && i < AERON_DEBUG_MAX_MENUS; ++i) {
		g_debug.menu_order[g_debug.menu_order_count++] = menus[i];
	}
}

extern "C" void Aeron_DebugUiToggle(void) { g_debug.visible = !g_debug.visible; }

extern "C" void Aeron_DebugUiSetVisible(int visible) { g_debug.visible = visible != 0; }

extern "C" int Aeron_DebugUiVisible(void) { return g_debug.initialized && g_debug.visible; }

/* ===== Engine lifecycle hooks ======================================== */

extern "C" void Aeron_DebugUiInitInternal(void) {
	if (g_debug.initialized || !g_aeron.gpu_device || !g_aeron.window) {
		return;
	}

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();

	ImGuiIO& io = ImGui::GetIO();
	io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
	/* Games use the arrow keys for the cockpit and the menus, so ImGui's
	 * keyboard navigation stays off. */
	io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
	io.IniFilename = nullptr;
	if (g_aeron.vfs.user_root[0] && SDL_snprintf(g_debug.ini_path, sizeof g_debug.ini_path, "%s/debug_ui.ini",
												 g_aeron.vfs.user_root) < (int)sizeof g_debug.ini_path) {
		io.IniFilename = g_debug.ini_path;
	}

	ImGuiSettingsHandler handler;
	handler.TypeName   = "AeronDebug";
	handler.TypeHash   = ImHashStr("AeronDebug");
	handler.ReadOpenFn = Aeron_DebugIniOpen;
	handler.ReadLineFn = Aeron_DebugIniReadLine;
	handler.WriteAllFn = Aeron_DebugIniWriteAll;
	ImGui::AddSettingsHandler(&handler);

	/* The SDL3 backend starts when the overlay shows (Aeron_DebugUiBuildFrame), which also sets the style. */
	ImGui_ImplSDLGPU3_InitInfo info {};
	info.Device            = g_aeron.gpu_device;
	info.ColorTargetFormat = g_aeron.swapchain_format;
	info.MSAASamples       = SDL_GPU_SAMPLECOUNT_1;
	ImGui_ImplSDLGPU3_Init(&info);

	g_debug.initialized = true;
	Aeron_LogInfo("aeron", "debug UI initialized");
}

extern "C" void Aeron_DebugUiShutdownInternal(void) {
	if (!g_debug.initialized) {
		return;
	}
	ImGui_ImplSDLGPU3_Shutdown();
	if (g_debug.platform_ready) {
		ImGui_ImplSDL3_Shutdown();
	}
	ImGui::DestroyContext(); /* writes debug_ui.ini if the overlay was shown */
	g_debug.initialized    = false;
	g_debug.visible        = false;
	g_debug.platform_ready = false;
	g_debug.frame_built    = false;
}

/* The ImGui SDL_GPU backend builds its pipeline for the swapchain format it
 * was given. When the HDR composition changes that format, the old pipeline
 * draws black patches, so the backend is built again. */
extern "C" void Aeron_DebugUiOnSwapchainFormatChanged(SDL_GPUTextureFormat format) {
	if (!g_debug.initialized) {
		return;
	}
	ImGui_ImplSDLGPU3_Shutdown();
	ImGui_ImplSDLGPU3_InitInfo info {};
	info.Device            = g_aeron.gpu_device;
	info.ColorTargetFormat = format;
	info.MSAASamples       = SDL_GPU_SAMPLECOUNT_1;
	ImGui_ImplSDLGPU3_Init(&info);
}

/* ===== Event + input capture ========================================= */

extern "C" int Aeron_DebugUiHandleEvent(const SDL_Event* event) {
	if (!g_debug.initialized || !g_debug.visible || !event) {
		return 0;
	}

	/* ImGui gets no events while the overlay is hidden: only a frame empties its input queue. */
	if (g_debug.platform_ready) {
		ImGui_ImplSDL3_ProcessEvent(event);
	}

	/* While visible, swallow ALL mouse events regardless of whether the
	 * pointer is over a widget — clicks outside the tool windows would
	 * otherwise fire weapons / drag ranges in the game underneath. */
	if (event->type == SDL_EVENT_MOUSE_MOTION || event->type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
		event->type == SDL_EVENT_MOUSE_BUTTON_UP || event->type == SDL_EVENT_MOUSE_WHEEL) {
		return 1;
	}

	/* Keyboard stays gated on ImGui focus so game hotkeys (including
	 * the game's overlay-toggle binding) keep working when no text
	 * field is active. */
	if (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP ||
		event->type == SDL_EVENT_TEXT_INPUT) {
		return ImGui::GetIO().WantCaptureKeyboard ? 1 : 0;
	}

	return 0;
}

extern "C" void Aeron_DebugUiFilterInput(AeronInputSnapshot* input) {
	if (!g_debug.initialized || !g_debug.visible || !input) {
		return;
	}

	/* Aeron's mouse position/motion is polled (not event-driven), so
	 * swallowing SDL mouse events alone doesn't stop the game cursor —
	 * clear the whole per-frame mouse activity while the overlay owns
	 * the pointer. Held-state is cleared too so a button held when the
	 * overlay opens doesn't stay latched in the game. */
	input->mouse.relative_x             = 0.0f;
	input->mouse.relative_y             = 0.0f;
	input->mouse.buttons                = 0;
	input->mouse.pressed_buttons        = 0;
	input->mouse.released_buttons       = 0;
	input->mouse.double_clicked_buttons = 0;

	if (ImGui::GetIO().WantCaptureKeyboard) {
		memset(input->key_pressed, 0, sizeof(input->key_pressed));
		memset(input->key_released, 0, sizeof(input->key_released));
		memset(input->key_typed, 0, sizeof(input->key_typed));
		memset(input->key_alt_typed, 0, sizeof(input->key_alt_typed));
		input->text[0]     = '\0';
		input->text_length = 0;
	}
}

/* ===== Per-frame build + render ====================================== */

static bool Aeron_DebugMenuSeen(const char* const* menus, int count, const char* menu) {
	for (int i = 0; i < count; ++i) {
		if (strcmp(menus[i], menu) == 0) {
			return true;
		}
	}
	return false;
}

static void Aeron_DebugDrawMenu(const char* menu) {
	if (!ImGui::BeginMenu(menu)) {
		return;
	}
	bool any_window = false;
	for (int i = 0; i < g_debug.tool_count; ++i) {
		AeronDebugTool* tool = &g_debug.tools[i];
		if (strcmp(tool->menu, menu) == 0) {
			bool open = tool->open != 0;
			ImGui::MenuItem(tool->title, nullptr, &open);
			tool->open = open ? 1 : 0;
			any_window = true;
		}
	}
	for (int i = 0; i < g_debug.menu_item_count; ++i) {
		if (strcmp(g_debug.menu_items[i].menu, menu) == 0) {
			if (any_window) {
				ImGui::Separator();
				any_window = false;
			}
			g_debug.menu_items[i].draw(g_debug.menu_items[i].user);
		}
	}
	ImGui::EndMenu();
}

static void Aeron_DebugDrawMenuBar(void) {
	if (!ImGui::BeginMainMenuBar()) {
		return;
	}

	/* The menus of the set order, then the others as they were added. */
	const char* menus[AERON_DEBUG_MAX_MENUS];
	int         count = 0;
	for (int i = 0; i < g_debug.menu_order_count; ++i) {
		menus[count++] = g_debug.menu_order[i];
	}
	for (int i = 0; i < g_debug.tool_count && count < AERON_DEBUG_MAX_MENUS; ++i) {
		if (!Aeron_DebugMenuSeen(menus, count, g_debug.tools[i].menu)) {
			menus[count++] = g_debug.tools[i].menu;
		}
	}
	for (int i = 0; i < g_debug.menu_item_count && count < AERON_DEBUG_MAX_MENUS; ++i) {
		if (!Aeron_DebugMenuSeen(menus, count, g_debug.menu_items[i].menu)) {
			menus[count++] = g_debug.menu_items[i].menu;
		}
	}
	for (int i = 0; i < count; ++i) {
		bool used = false;
		for (int t = 0; t < g_debug.tool_count && !used; ++t) {
			used = strcmp(g_debug.tools[t].menu, menus[i]) == 0;
		}
		for (int m = 0; m < g_debug.menu_item_count && !used; ++m) {
			used = strcmp(g_debug.menu_items[m].menu, menus[i]) == 0;
		}
		if (used) {
			Aeron_DebugDrawMenu(menus[i]);
		}
	}

	char status[64];
	SDL_snprintf(status, sizeof status, "Changes aren't saved   %.1f ms", 1000.0 / ImGui::GetIO().Framerate);
	const float w = ImGui::CalcTextSize(status).x + ImGui::GetStyle().ItemSpacing.x * 2.0f;
	ImGui::SameLine(ImGui::GetWindowWidth() - w);
	ImGui::TextDisabled("%s", status);

	ImGui::EndMainMenuBar();
}

static void Aeron_DebugDrawWindow(AeronDebugTool* tool) {
	const AeronDebugWindowDesc* desc = &tool->window;
	if (desc->width > 0.0f || desc->height > 0.0f) {
		ImGui::SetNextWindowSize(ImVec2(desc->width * g_debug.scale, desc->height * g_debug.scale),
								 ImGuiCond_FirstUseEver);
	}
	bool open = true;
	if (ImGui::Begin(desc->title, &open)) {
		desc->draw(desc->user);
	}
	ImGui::End();
	tool->open = open ? 1 : 0;
}

static void Aeron_DebugDrawWindows(void) {
	for (int i = 0; i < g_debug.tool_count; ++i) {
		AeronDebugTool* tool = &g_debug.tools[i];
		if (tool->open) {
			if (tool->legacy_draw) {
				tool->legacy_draw(&tool->open, tool->legacy_user);
			} else {
				Aeron_DebugDrawWindow(tool);
			}
		}
		if (tool->was_open != tool->open) {
			ImGui::MarkIniSettingsDirty();
			if (!tool->open && tool->window.closed) {
				tool->window.closed(tool->window.user);
			}
		}
		tool->was_open = tool->open;
	}
}

/* ImGui works in window units. On macOS and Wayland these are points, and the backend's
 * io.DisplayFramebufferScale draws each point with more pixels on a high density display. On Windows and X11
 * they are pixels, and the display's scaling (often 150% or 200% on a 4K screen) is only in the window's
 * display scale. So the style and the fonts are scaled by the display scale divided by the pixel density:
 * 2 on Windows at 200%, and 1 on a Mac. It's checked every frame, because the window can move to a display
 * with another scaling. */
static void Aeron_DebugUiUpdateScale(void) {
	const float display = SDL_GetWindowDisplayScale(g_aeron.window);
	const float density = SDL_GetWindowPixelDensity(g_aeron.window);
	const float scale   = display > 0.0f && density > 0.0f ? display / density : 1.0f;
	if (scale == g_debug.scale) {
		return;
	}
	/* ScaleAllSizes rounds the sizes, so it starts from the default style every time. */
	ImGuiStyle style;
	ImGui::StyleColorsDark(&style);
	style.ScaleAllSizes(scale);
	style.FontScaleDpi     = scale;
	style.MouseCursorScale = scale;
	ImGui::GetStyle()      = style;
	g_debug.scale          = scale;
}

extern "C" void Aeron_DebugUiBuildFrame(void) {
	g_debug.frame_built = false;
	if (!g_debug.initialized) {
		return;
	}

	/* While the overlay is hidden, ImGui runs no frames and its SDL3 backend doesn't run. */
	if (!g_debug.visible) {
		if (g_debug.platform_ready) {
			ImGui_ImplSDL3_Shutdown();
			g_debug.platform_ready = false;
		}
		return;
	}

	ImGuiIO& io = ImGui::GetIO();
	if (!g_debug.platform_ready) {
		/* A fresh start also resets the backend's clock and the mouse buttons it saw held. */
		ImGui_ImplSDL3_InitForSDLGPU(g_aeron.window);
		/* ImGui's keyboard and gamepad navigation is off, so it needs no gamepads. */
		ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);
		/* ImGui got no events while hidden, so a key or button released then would stay held. */
		io.ClearInputKeys();
		io.ClearInputMouse();
		g_debug.platform_ready = true;
	}

	/* Games hide the OS cursor and draw their own, so ImGui draws its cursor. */
	io.MouseDrawCursor = true;
	Aeron_DebugUiUpdateScale();

	ImGui_ImplSDLGPU3_NewFrame();
	ImGui_ImplSDL3_NewFrame();
	ImGui::NewFrame();

	if (g_debug.application_draw) {
		g_debug.application_draw(g_debug.application_user);
	} else {
		Aeron_DebugDrawMenuBar();
		Aeron_DebugDrawWindows();
	}

	ImGui::Render();
	g_debug.frame_built = true;

	/* ImGui's backend toggles text input for its editors; re-apply Aeron's rule. */
	Aeron_SyncTextInput(ImGui::GetIO().WantTextInput);
}

extern "C" int Aeron_DebugUiWantsTextInput(void) {
	return g_debug.initialized && g_debug.visible && ImGui::GetIO().WantTextInput;
}

/* ImGui's colours are sRGB values. A linear swapchain (SDR_LINEAR, or HDR_EXTENDED_LINEAR) encodes what is
 * drawn into it as linear values, which would wash the colours out, so they're made linear first. Textures
 * are sampled as they are. */
static void Aeron_DebugUiLinearizeColors(ImDrawData* draw) {
	static unsigned char linear[256];
	static bool          made = false;
	if (!made) {
		for (int i = 0; i < 256; ++i) {
			const float c = (float)i / 255.0f;
			const float l = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
			linear[i]     = (unsigned char)(l * 255.0f + 0.5f);
		}
		made = true;
	}
	for (int n = 0; n < draw->CmdListsCount; ++n) {
		ImDrawList* list = draw->CmdLists[n];
		for (int v = 0; v < list->VtxBuffer.Size; ++v) {
			ImU32& col = list->VtxBuffer.Data[v].col;
			col        = ((ImU32)linear[(col >> IM_COL32_R_SHIFT) & 0xFF] << IM_COL32_R_SHIFT) |
						 ((ImU32)linear[(col >> IM_COL32_G_SHIFT) & 0xFF] << IM_COL32_G_SHIFT) |
						 ((ImU32)linear[(col >> IM_COL32_B_SHIFT) & 0xFF] << IM_COL32_B_SHIFT) |
						 (col & IM_COL32_A_MASK);
		}
	}
}

extern "C" void Aeron_DebugUiPrepareRender(SDL_GPUCommandBuffer* command_buffer) {
	/* ImGui keeps the draw data of the last frame it built, which mustn't be drawn again. */
	if (!g_debug.frame_built || !command_buffer) {
		return;
	}
	ImDrawData* draw = ImGui::GetDrawData();
	if (!draw) {
		return;
	}
	if (g_aeron.swapchain_composition != SDL_GPU_SWAPCHAINCOMPOSITION_SDR) {
		Aeron_DebugUiLinearizeColors(draw);
	}
	/* Runs its own copy pass; must precede any render pass on the CB. */
	ImGui_ImplSDLGPU3_PrepareDrawData(draw, command_buffer);
}

extern "C" void Aeron_DebugUiRecordDraws(SDL_GPUCommandBuffer* command_buffer,
										 SDL_GPURenderPass*    render_pass) {
	if (!g_debug.frame_built || !command_buffer || !render_pass) {
		return;
	}
	ImDrawData* draw = ImGui::GetDrawData();
	if (!draw || draw->CmdListsCount == 0) {
		return;
	}
	ImGui_ImplSDLGPU3_RenderDrawData(draw, command_buffer, render_pass);
}
