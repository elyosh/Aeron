#ifndef AERON_DEBUG_H
#define AERON_DEBUG_H

/*
 * Aeron debug UI: an optional Dear ImGui overlay.
 *
 * Aeron owns the ImGui context, the SDL3 and SDL_GPU backends, the input
 * routing and the drawing into the swapchain pass after layer composition.
 * Games add windows and menu items to the overlay's menu bar. Their code may
 * include <imgui.h>, which the aeron target exports when the feature is on,
 * but never SDL.
 *
 * Built only when the aeron CMake option AERON_DEBUG_UI is ON, which defines
 * AERON_DEBUG_UI for aeron's users. Without it, the inline stubs below do
 * nothing and no ImGui code is linked.
 *
 * While the overlay is visible:
 *   - the game gets no mouse input, so clicks outside the windows don't fire
 *     weapons or move the game's cursor.
 *   - the game still gets the keyboard, except while an ImGui text field
 *     has the focus. So game hotkeys, including the key that toggles the
 *     overlay, keep working.
 *
 * While the overlay is hidden, ImGui gets no input and builds no frames, so
 * the overlay costs nothing.
 *
 * The window positions and sizes, and which windows are open, are saved in
 * debug_ui.ini in the user folder, once the overlay has been shown.
 */

#ifdef __cplusplus
extern "C" {
#endif

struct AeronTexture;

/* Draws a tool registered with Aeron_DebugRegisterTool, from ImGui::Begin to
 * ImGui::End. Pass `open` to ImGui::Begin, so the window's close button
 * clears it. Called every frame while the tool is open and the overlay is
 * visible. */
typedef void (*AeronDebugToolFn)(int* open, void* user);
typedef void (*AeronDebugApplicationFn)(void* user);
/* Draws the widgets of a window, or the items of a menu. */
typedef void (*AeronDebugWindowFn)(void* user);
typedef void (*AeronDebugMenuFn)(void* user);

typedef struct AeronDebugWindowDesc {
	const char* menu;  /* the menu bar menu that lists the window */
	const char* title; /* the menu item and the window's title */
	/* Draws the window's widgets. Aeron calls ImGui::Begin and ImGui::End. */
	AeronDebugWindowFn draw;
	/* Optional: called once when the window closes. */
	AeronDebugWindowFn closed;
	void*              user;
	/* The window's size the first time it opens, in points at 100% display
	 * scaling. 0 fits the window to its contents on that axis. */
	float width;
	float height;
} AeronDebugWindowDesc;

#ifdef AERON_DEBUG_UI

/* Nonzero when the debug UI was compiled in and initialized. */
int Aeron_DebugUiAvailable(void);

/* Adds a tool to the Tools menu. The tool calls ImGui::Begin and End itself.
 * `menu_label` must stay valid (a string literal in practice). Tools start
 * closed. Can be called before or after Aeron_Init. */
void Aeron_DebugRegisterTool(const char* menu_label, AeronDebugToolFn draw, void* user);

/* Adds a window to a menu of the menu bar. The strings must stay valid.
 * Can be called before or after Aeron_Init. */
void Aeron_DebugAddWindow(const AeronDebugWindowDesc* desc);

/* Adds items to a menu of the menu bar, after its windows. `draw` runs while
 * the menu is open, and emits ImGui::MenuItem and similar widgets. */
void Aeron_DebugAddMenuItems(const char* menu, AeronDebugMenuFn draw, void* user);

/* The order of the menus in the menu bar. The menus not in the list follow,
 * in the order they were added. The strings must stay valid. */
void Aeron_DebugSetMenuOrder(const char* const* menus, int count);

/* Draws the whole UI with one callback, for developer tools that use Aeron
 * for their window and renderer. The menu bar and the registered windows
 * aren't drawn. */
void Aeron_DebugSetApplication(AeronDebugApplicationFn draw, void* user);

/* Draws an Aeron texture as an ImGui image. Call it from a debug UI
 * callback. */
void Aeron_DebugImage(struct AeronTexture* texture, float width, float height);

/* Shows and hides the overlay. The game chooses the key that toggles it. */
void Aeron_DebugUiToggle(void);
void Aeron_DebugUiSetVisible(int visible);
int  Aeron_DebugUiVisible(void);

#else /* !AERON_DEBUG_UI — inline no-op stubs */

static inline int Aeron_DebugUiAvailable(void) { return 0; }

static inline void Aeron_DebugRegisterTool(const char* menu_label, AeronDebugToolFn draw, void* user) {
	(void)menu_label;
	(void)draw;
	(void)user;
}

static inline void Aeron_DebugAddWindow(const AeronDebugWindowDesc* desc) { (void)desc; }

static inline void Aeron_DebugAddMenuItems(const char* menu, AeronDebugMenuFn draw, void* user) {
	(void)menu;
	(void)draw;
	(void)user;
}

static inline void Aeron_DebugSetMenuOrder(const char* const* menus, int count) {
	(void)menus;
	(void)count;
}

static inline void Aeron_DebugSetApplication(AeronDebugApplicationFn draw, void* user) {
	(void)draw;
	(void)user;
}

static inline void Aeron_DebugImage(struct AeronTexture* texture, float width, float height) {
	(void)texture;
	(void)width;
	(void)height;
}

static inline void Aeron_DebugUiToggle(void) {}

static inline void Aeron_DebugUiSetVisible(int visible) { (void)visible; }

static inline int Aeron_DebugUiVisible(void) { return 0; }

#endif /* AERON_DEBUG_UI */

#ifdef __cplusplus
}
#endif

#endif /* AERON_DEBUG_H */
