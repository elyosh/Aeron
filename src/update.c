#include "internal.h"

#include "aeron/http.h"
#include "aeron/update.h"

#include "update/feed.h"
#include "update/files.h"
#include "update/lock.h"
#include "update/stage.h"
#include "update/state.h"
#include "update/status.h"
#include "update/swap.h"

#include <stdlib.h>

#define LOG "aeron.update"
#define PATH_SIZE 4096

/* Kept outside g_aeron, which Aeron_Init and Aeron_Shutdown clear. */
static struct {
	/* The game gave a config. */
	bool has_config;
	/* The game runs from an install that the updater found, and holds its
	   run lock. */
	bool can_install;
	AeronUpdateConfig config;
	AeronUpdateInstall install;
	char user_folder[AERON_MAX_PATH];
	/* Every copy of the game holds this lock as shared while it runs. A
	   copy installs a build only while it holds it as exclusive. */
	AeronUpdateLock* run_lock;
	AeronThread* trash_thread;
	int relaunched;
} s_update;

static AeronUpdateSwap swap_config(void) {
	const AeronUpdateSwap swap = { s_update.install.folder,
								   s_update.install.staging,
								   s_update.install.bundle[0] ? s_update.install.bundle : NULL,
								   &s_update.config.build,
								   NULL,
								   NULL };
	return swap;
}

/* Takes the install's stage lock, which a copy holds while it changes what
 * is staged. Returns NULL when another copy or another thread holds it. */
static AeronUpdateLock* take_stage_lock(void) {
	char path[PATH_SIZE];
	AeronUpdateLock* lock =
		AeronUpdateStatus_LockPath(s_update.user_folder, &s_update.install, "stage", path, sizeof path)
			? AeronUpdateLock_Open(path)
			: NULL;
	if (lock && !AeronUpdateLock_Take(lock, true)) {
		AeronUpdateLock_Close(lock);
		lock = NULL;
	}
	return lock;
}

static bool is_local_feed(void) { return SDL_strncmp(s_update.config.feed_url, "https://", 8) != 0; }

/* Downloads `url`. With a feed in a folder of the computer, it reads the
 * file of that folder that has the name at the end of `url`. */
static AeronHttpResult fetch(void* user, const char* url, size_t max_size, AeronHttpProgress progress,
							 void* progress_user, uint8_t** out, size_t* out_size, char* error,
							 size_t error_size) {
	char path[PATH_SIZE];
	const char* name = SDL_strrchr(url, '/');
	(void)user;
	if (!is_local_feed()) {
		return Aeron_HttpGet(url, max_size, progress, progress_user, out, out_size, error, error_size);
	}
	name = name ? name + 1 : url;
	if (SDL_snprintf(path, sizeof path, "%s%s", s_update.config.feed_url, name) >= (int)sizeof path ||
		!AeronUpdateFiles_Read(path, max_size, out, out_size)) {
		return AERON_HTTP_NOT_FOUND;
	}
	return AERON_HTTP_OK;
}

/* Repairs an install that stopped halfway, or installs the staged build.
 * The caller holds the run lock as exclusive. Returns true when it moved
 * installed files. */
static bool install_pending(void) {
	const AeronUpdateSwap swap = swap_config();
	char error[256];
	bool moved = false;
	AeronUpdateSwapResult result = AeronUpdateSwap_Repair(&swap, &moved, error, sizeof error);

	if (result == AERON_UPDATE_SWAP_INSTALLED) {
		Aeron_LogInfo(LOG, "finished an install that had stopped");
	} else if (result == AERON_UPDATE_SWAP_RESTORED) {
		Aeron_LogWarn(LOG, "undid an install that had stopped");
	} else if (result == AERON_UPDATE_SWAP_NOTHING) {
		result = AeronUpdateSwap_Run(&swap, error, sizeof error);
		if (result == AERON_UPDATE_SWAP_INSTALLED) {
			Aeron_LogInfo(LOG, "installed the staged build");
			moved = true;
		}
	}
	if (result == AERON_UPDATE_SWAP_FAILED) {
		Aeron_LogWarn(LOG, "the staged build isn't installed: %s", error);
	}
	return moved;
}

/* Installs what is waiting, if no other copy of the game runs. Returns true
 * when it moved installed files. */
static bool install_if_alone(void) {
	AeronUpdateState state;
	bool moved = false;
	AeronUpdateState_Read(s_update.install.staging, &state);
	if (state.kind != AERON_UPDATE_STATE_STAGED && state.kind != AERON_UPDATE_STATE_SWAPPING) {
		return false;
	}
	if (AeronUpdateLock_Take(s_update.run_lock, true)) {
		moved = install_pending();
	} else {
		Aeron_LogInfo(LOG, "another copy of %s runs, so the staged build isn't installed yet",
					  g_aeron.app_name);
	}
	AeronUpdateLock_Take(s_update.run_lock, false);
	return moved;
}

/* Asks the player whether to go back to the build before, and does it.
 * Returns true when it moved installed files. */
static bool offer_previous(void) {
	const SDL_MessageBoxButtonData buttons[] = {
		{ SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 0, "Try Again" },
		{ 0, 1, "Go Back" },
	};
	char text[512], error[256];
	SDL_MessageBoxData box;
	AeronUpdateState state;
	int button = 0;

	AeronUpdateState_Read(s_update.install.staging, &state);
	if (state.kind != AERON_UPDATE_STATE_APPLIED || !state.has_previous) {
		return false;
	}
	SDL_snprintf(text, sizeof text, "%s %s didn't start correctly. Go back to %s?", g_aeron.app_name,
				 state.staged.version, state.previous.version);
	SDL_zero(box);
	box.flags = SDL_MESSAGEBOX_WARNING;
	box.title = g_aeron.app_name;
	box.message = text;
	box.numbuttons = SDL_arraysize(buttons);
	box.buttons = buttons;
	if (!SDL_ShowMessageBox(&box, &button) || button != 1) {
		return false;
	}
	if (!AeronUpdateSwap_StagePrevious(s_update.install.staging, error, sizeof error)) {
		Aeron_LogWarn(LOG, "can't go back to %s: %s", state.previous.version, error);
		return false;
	}
	return install_if_alone();
}

static int empty_trash(void* user) {
	(void)user;
	AeronUpdateSwap_EmptyTrash(s_update.install.staging);
	return 0;
}

/* Finds the install and takes its run lock. */
static bool find_install(void) {
	char path[PATH_SIZE];
	char* user_folder;
	size_t length;

	if (!Aeron_ExecutablePath(path, sizeof path) || !AeronUpdateStatus_Locate(path, &s_update.install)) {
		Aeron_LogInfo(LOG, "the program isn't in an install that it can update");
		return false;
	}
	user_folder = SDL_GetPrefPath(g_aeron.org_name, g_aeron.app_name);
	length = user_folder ? SDL_strlcpy(s_update.user_folder, user_folder, sizeof s_update.user_folder) : 0;
	SDL_free(user_folder);
	if (length == 0 || length >= sizeof s_update.user_folder ||
		!AeronUpdateStatus_LockPath(s_update.user_folder, &s_update.install, "run", path, sizeof path)) {
		Aeron_LogWarn(LOG, "there is no user folder for the updater's locks");
		return false;
	}
	s_update.run_lock = AeronUpdateLock_Open(path);
	/* Another copy holds the lock as exclusive for the moment that it
	   installs a build. */
	for (int attempt = 0; s_update.run_lock && attempt < 30; ++attempt) {
		if (AeronUpdateLock_Take(s_update.run_lock, false)) {
			return true;
		}
		SDL_Delay(100);
	}
	Aeron_LogWarn(LOG, "can't take the lock %s", path);
	AeronUpdateLock_Close(s_update.run_lock);
	s_update.run_lock = NULL;
	return false;
}

/* Stops the trash thread and releases the run lock. */
static void release(void) {
	if (s_update.trash_thread) {
		Aeron_ThreadJoin(s_update.trash_thread);
	}
	AeronUpdateLock_Close(s_update.run_lock);
	SDL_zero(s_update);
}

int Aeron_UpdateStartup(const AeronConfig* config) {
	const AeronUpdateConfig* update = config ? config->update : NULL;
	char trash[PATH_SIZE];
	bool moved;

	/* Releases what an Aeron_Init that failed later left behind. */
	release();
	if (!update) {
		return 0;
	}
	if (!update->feed_url || !update->feed_url[0] || !update->channels || update->channel_count <= 0 ||
		!update->build.channel[0] || !update->build.version[0] || update->build.number < 1) {
		Aeron_LogWarn(LOG, "the update config lacks a feed address, a channel or the build");
		return 0;
	}
	s_update.config = *update;
	s_update.has_config = true;
	if (!find_install()) {
		return 0;
	}
	s_update.can_install = true;

	moved = install_if_alone();
	if (!moved) {
		/* Another copy may be staging a build at this moment, and both
		   write the state. */
		AeronUpdateLock* stage_lock = take_stage_lock();
		const int starts = stage_lock ? AeronUpdateSwap_CountStart(s_update.install.staging) : 0;
		AeronUpdateLock_Close(stage_lock);
		if (starts > 2) {
			Aeron_LogWarn(LOG, "this build started %d times without confirming", starts);
			moved = offer_previous();
		}
	}
	if (moved) {
		/* The program that runs is no longer the one that is installed. */
		AeronUpdateLock_Close(s_update.run_lock);
		s_update.run_lock = NULL;
		s_update.can_install = false;
		s_update.relaunched = 1;
		Aeron_RelaunchNow(s_update.config.args, s_update.config.arg_count);
		return 1;
	}

	if (SDL_snprintf(trash, sizeof trash, "%s/trash", s_update.install.staging) < (int)sizeof trash &&
		AeronUpdateFiles_Exists(trash)) {
		s_update.trash_thread = Aeron_ThreadCreate("update trash", empty_trash, NULL);
	}
	return 0;
}

void Aeron_UpdateShutdown(void) {
	if (s_update.trash_thread) {
		/* The install puts the old build's files in the trash. */
		Aeron_ThreadJoin(s_update.trash_thread);
		s_update.trash_thread = NULL;
	}
	if (s_update.can_install) {
		install_if_alone();
	}
	release();
}

int Aeron_UpdateRelaunched(void) { return s_update.relaunched; }

AeronUpdateInstallStatus AeronUpdate_InstallStatus(const AeronUpdateInfo* info) {
	AeronUpdateInstallStatus status;
	if (!s_update.can_install) {
		return AERON_UPDATE_INSTALL_NO_UPDATER;
	}
	status = AeronUpdateStatus_Install(&s_update.install);
	if (status == AERON_UPDATE_INSTALL_OK && info && info->has_package) {
		status = AeronUpdateStatus_Package(&info->package);
	}
	return status;
}

static bool check_goes_on(void* user, uint64_t received, uint64_t total) {
	const AeronUpdateProgress* progress = (const AeronUpdateProgress*)user;
	(void)received;
	(void)total;
	return !progress || !progress->cancel;
}

AeronUpdateResult AeronUpdate_Check(const char* channel, AeronUpdateInfo* out,
									AeronUpdateProgress* progress) {
	char url[AERON_UPDATE_URL_SIZE], error[256] = "";
	const AeronUpdateChannel* keys = NULL;
	uint8_t* feed = NULL;
	size_t size = 0;
	AeronUpdateResult result;
	AeronHttpResult http;

	SDL_zerop(out);
	for (int i = 0; s_update.has_config && channel && i < s_update.config.channel_count; ++i) {
		if (SDL_strcmp(s_update.config.channels[i].name, channel) == 0) {
			keys = &s_update.config.channels[i];
		}
	}
	if (!keys ||
		SDL_snprintf(url, sizeof url, "%s%s", s_update.config.feed_url, channel) >= (int)sizeof url) {
		Aeron_LogWarn(LOG, "can't check for updates: the game doesn't follow this channel");
		return AERON_UPDATE_FEED_INVALID;
	}
	http = fetch(NULL, url, AERON_UPDATE_FEED_MAX_SIZE, check_goes_on, progress, &feed, &size, error,
				 sizeof error);
	if (http == AERON_HTTP_CANCELLED) {
		return AERON_UPDATE_CANCELLED;
	}
	if (http != AERON_HTTP_OK) {
		Aeron_LogWarn(LOG, "can't download %s: %s", url, error[0] ? error : "the server doesn't have it");
		return http == AERON_HTTP_NO_CONNECTION ? AERON_UPDATE_NO_CONNECTION : AERON_UPDATE_DOWNLOAD_FAILED;
	}
	result = AeronUpdateFeed_Read(feed, size, keys, AeronUpdate_Platform(), out, error, sizeof error);
	/* Aeron_HttpGet and AeronUpdateFiles_Read allocate with malloc. */
	free(feed);
	if (result != AERON_UPDATE_OK) {
		Aeron_LogWarn(LOG, "the feed %s is refused: %s", url, error);
	}
	return result;
}

AeronUpdateResult AeronUpdate_Stage(const AeronUpdateInfo* info, AeronUpdateProgress* progress) {
	const AeronUpdateStage stage = { s_update.install.staging,
									 s_update.install.bundle[0] ? s_update.install.bundle : NULL,
									 s_update.install.program, fetch, NULL };
	char error[512] = "";
	AeronUpdateLock* lock;
	AeronUpdateResult result;

	if (AeronUpdate_InstallStatus(info) != AERON_UPDATE_INSTALL_OK) {
		return AERON_UPDATE_CANT_INSTALL;
	}
	lock = take_stage_lock();
	if (!lock) {
		return AERON_UPDATE_BUSY;
	}
	result = AeronUpdateStage_Run(&stage, info, progress, error, sizeof error);
	AeronUpdateLock_Close(lock);
	if (result == AERON_UPDATE_OK) {
		Aeron_LogInfo(LOG, "staged %s (build %lld)", info->version, (long long)info->build);
	} else if (result != AERON_UPDATE_CANCELLED) {
		Aeron_LogWarn(LOG, "can't stage %s: %s", info->version, error);
	}
	return result;
}

bool AeronUpdate_Staged(AeronUpdateBuild* out) {
	AeronUpdateState state;
	if (!s_update.can_install) {
		return false;
	}
	AeronUpdateState_Read(s_update.install.staging, &state);
	if (state.kind != AERON_UPDATE_STATE_STAGED) {
		return false;
	}
	*out = state.staged;
	return true;
}

bool AeronUpdate_Previous(AeronUpdateBuild* out) {
	AeronUpdateState state;
	if (!s_update.can_install) {
		return false;
	}
	AeronUpdateState_Read(s_update.install.staging, &state);
	if (state.kind == AERON_UPDATE_STATE_SWAPPING || !state.has_previous) {
		return false;
	}
	*out = state.previous;
	return true;
}

AeronUpdateResult AeronUpdate_StagePrevious(void) {
	char error[512] = "";
	AeronUpdateLock* lock;
	bool ok;

	if (!s_update.can_install) {
		return AERON_UPDATE_CANT_INSTALL;
	}
	lock = take_stage_lock();
	if (!lock) {
		return AERON_UPDATE_BUSY;
	}
	ok = AeronUpdateSwap_StagePrevious(s_update.install.staging, error, sizeof error);
	AeronUpdateLock_Close(lock);
	if (!ok) {
		Aeron_LogWarn(LOG, "can't stage the previous build: %s", error);
	}
	return ok ? AERON_UPDATE_OK : AERON_UPDATE_WRITE_FAILED;
}

void AeronUpdate_DiscardStaged(void) {
	AeronUpdateLock* lock = s_update.can_install ? take_stage_lock() : NULL;
	if (lock) {
		AeronUpdateStage_Discard(s_update.install.staging);
	}
	AeronUpdateLock_Close(lock);
}

void AeronUpdate_Confirm(void) {
	/* While another thread or copy stages a build, the lock isn't free and
	   this does nothing. The game calls it again when the player quits. */
	AeronUpdateLock* lock = s_update.can_install ? take_stage_lock() : NULL;
	if (lock) {
		AeronUpdateSwap_Confirm(s_update.install.staging);
	}
	AeronUpdateLock_Close(lock);
}
