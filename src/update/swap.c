#include "swap.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "files.h"
#include "names.h"
#include "state.h"

#define PATH_SIZE 4096

static void set_error(char* error, size_t error_size, const char* format, ...) {
	if (error && error_size > 0) {
		va_list args;
		va_start(args, format);
		vsnprintf(error, error_size, format, args);
		va_end(args);
	}
}

static bool join(char out[PATH_SIZE], const char* folder, const char* name) {
	const int length = snprintf(out, PATH_SIZE, "%s/%s", folder, name);
	return length > 0 && length < PATH_SIZE;
}

static bool move(const AeronUpdateSwap* swap, const char* from, const char* to) {
	if (swap->allow_move && !swap->allow_move(swap->allow_move_user))
		return false;
	return AeronUpdateFiles_Move(from, to);
}

/* Holds the three places where the entry of a move can be. */
typedef struct MovePaths {
	char installed[PATH_SIZE]; /* The entry is in the install folder. */
	char kept[PATH_SIZE];      /* The old entry is in previous/. */
	char staged[PATH_SIZE];    /* The new entry is in new/. */
} MovePaths;

static bool move_paths(const AeronUpdateSwap* swap, const AeronUpdateStateMove* entry, MovePaths* paths) {
	char previous[PATH_SIZE], new_folder[PATH_SIZE];
	return join(previous, swap->staging, "previous") && join(new_folder, swap->staging, "new") &&
		   join(paths->installed, swap->folder, entry->name) && join(paths->kept, previous, entry->name) &&
		   join(paths->staged, new_folder, entry->name);
}

/* Makes the moves of one entry that are still to do: the old entry goes to
 * previous/, then the new entry takes its place. It looks at where the
 * entries are, so it can run again after a swap that stopped anywhere.
 * `moved` counts the moves that it makes. */
static bool move_in(const AeronUpdateSwap* swap, const AeronUpdateStateMove* entry, int* moved) {
	MovePaths paths;
	if (!move_paths(swap, entry, &paths))
		return false;
	const bool is_staged = entry->is_new && AeronUpdateFiles_Exists(paths.staged);
	/* What is installed is the old entry as long as the new one is still in
	   new/. After that, it is the new entry. */
	if (entry->is_old && AeronUpdateFiles_Exists(paths.installed) && (!entry->is_new || is_staged)) {
		if (!move(swap, paths.installed, paths.kept))
			return false;
		++*moved;
	}
	if (is_staged) {
		if (!move(swap, paths.staged, paths.installed))
			return false;
		++*moved;
	}
	return true;
}

/* Undoes the moves of one entry that were made: the new entry goes back to
 * new/, then the old entry goes back to its place. */
static bool move_out(const AeronUpdateSwap* swap, const AeronUpdateStateMove* entry, int* moved) {
	MovePaths paths;
	if (!move_paths(swap, entry, &paths))
		return false;
	const bool is_kept = entry->is_old && AeronUpdateFiles_Exists(paths.kept);
	/* What is installed is the new entry as soon as the old one is in
	   previous/. */
	if (entry->is_new && AeronUpdateFiles_Exists(paths.installed) && (!entry->is_old || is_kept)) {
		if (!move(swap, paths.installed, paths.staged))
			return false;
		++*moved;
	}
	if (is_kept) {
		if (!move(swap, paths.kept, paths.installed))
			return false;
		++*moved;
	}
	return true;
}

static bool move_all_in(const AeronUpdateSwap* swap, const AeronUpdateState* state, int* moved) {
	for (int i = 0; i < state->move_count; i++) {
		if (!move_in(swap, &state->moves[i], moved))
			return false;
	}
	return true;
}

static bool move_all_out(const AeronUpdateSwap* swap, const AeronUpdateState* state, int* moved) {
	for (int i = state->move_count - 1; i >= 0; i--) {
		if (!move_out(swap, &state->moves[i], moved))
			return false;
	}
	return true;
}

static bool read_names(const char* folder, AeronUpdateNames* names) {
	char path[PATH_SIZE];
	uint8_t* text = NULL;
	size_t size = 0;
	if (!join(path, folder, AERON_UPDATE_NAMES_FILE) ||
		!AeronUpdateFiles_Read(path, AERON_UPDATE_NAMES_FILE_MAX_SIZE, &text, &size))
		return false;
	const bool ok = AeronUpdateNames_Read(text, size, names);
	free(text);
	return ok;
}

static void add_move(AeronUpdateState* state, const char* name, bool is_old, bool is_new) {
	AeronUpdateStateMove* entry = &state->moves[state->move_count++];
	snprintf(entry->name, sizeof entry->name, "%s", name);
	entry->is_old = is_old;
	entry->is_new = is_new;
}

/* Writes the moves of the swap into `state`. */
static bool plan_moves(const AeronUpdateSwap* swap, AeronUpdateState* state, char* error, size_t error_size) {
	char new_folder[PATH_SIZE];
	AeronUpdateNames old_names, new_names;
	state->move_count = 0;
	if (swap->bundle) {
		add_move(state, swap->bundle, true, true);
		return true;
	}
	if (!read_names(swap->folder, &old_names)) {
		set_error(error, error_size, "%s/" AERON_UPDATE_NAMES_FILE " can't be read", swap->folder);
		return false;
	}
	if (!join(new_folder, swap->staging, "new") || !read_names(new_folder, &new_names)) {
		set_error(error, error_size, "%s/new/" AERON_UPDATE_NAMES_FILE " can't be read", swap->staging);
		return false;
	}
	for (int i = 0; i < old_names.count; i++) {
		if (AeronUpdateNames_Find(&new_names, old_names.names[i]) < 0)
			add_move(state, old_names.names[i], true, false);
	}
	for (int i = 0; i < new_names.count; i++)
		add_move(state, new_names.names[i], AeronUpdateNames_Find(&old_names, new_names.names[i]) >= 0, true);
	return true;
}

/* Moves what previous/ holds into trash/, under the first free number, and
 * leaves an empty previous/. */
static bool empty_previous(const AeronUpdateSwap* swap) {
	char previous[PATH_SIZE], trash[PATH_SIZE], target[PATH_SIZE], number[16];
	if (!join(previous, swap->staging, "previous") || !join(trash, swap->staging, "trash"))
		return false;
	if (AeronUpdateFiles_Exists(previous)) {
		bool is_moved = false;
		if (!AeronUpdateFiles_MakeFolder(trash))
			return false;
		for (int n = 1; !is_moved && n < 1000; n++) {
			snprintf(number, sizeof number, "%d", n);
			if (join(target, trash, number) && !AeronUpdateFiles_Exists(target))
				is_moved = move(swap, previous, target);
		}
		if (!is_moved)
			return false;
	}
	return AeronUpdateFiles_MakeFolder(previous);
}

static bool is_same_build(const AeronUpdateBuild* a, const AeronUpdateBuild* b) {
	return a->number == b->number && strcmp(a->channel, b->channel) == 0;
}

/* Writes that the swap is done. If the state can't be written, the files
 * are swapped all the same. The next start then finds a swap in progress
 * with nothing left to move, and writes that it is done. */
static void write_applied(const AeronUpdateSwap* swap, AeronUpdateState* state) {
	char installed[PATH_SIZE];
	if (swap->bundle && join(installed, swap->folder, swap->bundle))
		AeronUpdateFiles_Touch(installed);
	state->kind = AERON_UPDATE_STATE_APPLIED;
	state->starts = 0;
	state->move_count = 0;
	AeronUpdateState_Write(swap->staging, state);
}

/* Writes that the build is staged again, after a swap that failed or was
 * undone, with the reason. Once the swap has emptied previous/, there is no
 * build to go back to. */
static void write_staged(const AeronUpdateSwap* swap, AeronUpdateState* state, bool has_previous,
						 const char* error) {
	state->kind = AERON_UPDATE_STATE_STAGED;
	state->has_previous = has_previous;
	state->move_count = 0;
	snprintf(state->error, sizeof state->error, "%s", error);
	AeronUpdateState_Write(swap->staging, state);
}

AeronUpdateSwapResult AeronUpdateSwap_Run(const AeronUpdateSwap* swap, char* error, size_t error_size) {
	char reason[256] = "";
	AeronUpdateState state;
	int moved = 0;
	bool is_undone = true;

	set_error(error, error_size, "%s", "");
	AeronUpdateState_Read(swap->staging, &state);
	if (state.kind != AERON_UPDATE_STATE_STAGED)
		return AERON_UPDATE_SWAP_NOTHING;

	const bool had_previous = state.has_previous;
	const bool is_emptied = empty_previous(swap);
	bool ok = is_emptied;
	if (!ok)
		set_error(reason, sizeof reason, "%s/previous can't be emptied", swap->staging);
	ok = ok && plan_moves(swap, &state, reason, sizeof reason);
	if (ok) {
		state.kind = AERON_UPDATE_STATE_SWAPPING;
		state.has_previous = true;
		state.previous = *swap->installed;
		state.error[0] = '\0';
		ok = AeronUpdateState_Write(swap->staging, &state);
		if (!ok)
			set_error(reason, sizeof reason, "%s/state.json can't be written", swap->staging);
	}
	if (ok) {
		ok = move_all_in(swap, &state, &moved);
		if (!ok) {
			set_error(reason, sizeof reason, "a file of the game can't be moved");
			is_undone = move_all_out(swap, &state, &moved);
		}
	}
	if (ok) {
		write_applied(swap, &state);
		return AERON_UPDATE_SWAP_INSTALLED;
	}
	if (is_undone) {
		write_staged(swap, &state, had_previous && !is_emptied, reason);
		set_error(error, error_size, "%s", reason);
	} else {
		/* The state still says that a swap is in progress, so the next
		   start repairs it. */
		set_error(error, error_size, "%s, and the moves can't be undone", reason);
	}
	return AERON_UPDATE_SWAP_FAILED;
}

AeronUpdateSwapResult AeronUpdateSwap_Repair(const AeronUpdateSwap* swap, char* error, size_t error_size) {
	AeronUpdateState state;
	int moved = 0;

	set_error(error, error_size, "%s", "");
	AeronUpdateState_Read(swap->staging, &state);
	if (state.kind != AERON_UPDATE_STATE_SWAPPING)
		return AERON_UPDATE_SWAP_NOTHING;

	/* The program is the last entry that a swap moves. So when the build
	   that runs is the new one, the swap was almost done, and it is
	   finished. When it is the old one, the swap is undone. */
	const bool is_new = is_same_build(swap->installed, &state.staged);
	const bool ok = is_new ? move_all_in(swap, &state, &moved) : move_all_out(swap, &state, &moved);
	if (!ok) {
		set_error(error, error_size, "a file of the game can't be moved to repair an install that stopped");
		return AERON_UPDATE_SWAP_FAILED;
	}
	if (is_new) {
		write_applied(swap, &state);
		return moved > 0 ? AERON_UPDATE_SWAP_INSTALLED : AERON_UPDATE_SWAP_NOTHING;
	}
	write_staged(swap, &state, false, "the install was stopped");
	return moved > 0 ? AERON_UPDATE_SWAP_RESTORED : AERON_UPDATE_SWAP_NOTHING;
}

int AeronUpdateSwap_CountStart(const char* staging) {
	AeronUpdateState state;
	AeronUpdateState_Read(staging, &state);
	if (state.kind != AERON_UPDATE_STATE_APPLIED)
		return 0;
	state.starts++;
	AeronUpdateState_Write(staging, &state);
	return state.starts;
}

void AeronUpdateSwap_Confirm(const char* staging) {
	AeronUpdateState state;
	AeronUpdateState_Read(staging, &state);
	if (state.kind != AERON_UPDATE_STATE_APPLIED)
		return;
	state.kind = AERON_UPDATE_STATE_NONE;
	state.starts = 0;
	AeronUpdateState_Write(staging, &state);
}

bool AeronUpdateSwap_StagePrevious(const char* staging, char* error, size_t error_size) {
	char previous[PATH_SIZE], new_folder[PATH_SIZE];
	AeronUpdateState state;
	set_error(error, error_size, "%s", "");
	AeronUpdateState_Read(staging, &state);
	if (state.kind == AERON_UPDATE_STATE_SWAPPING || !state.has_previous ||
		!join(previous, staging, "previous") || !join(new_folder, staging, "new")) {
		set_error(error, error_size, "there is no previous build");
		return false;
	}
	/* The state stops naming both builds before their folders change. A
	   crash in the middle then loses the previous build, and installs
	   nothing. */
	const AeronUpdateBuild build = state.previous;
	memset(&state, 0, sizeof state);
	if (!AeronUpdateState_Write(staging, &state) || !AeronUpdateFiles_RemoveTree(new_folder) ||
		!AeronUpdateFiles_Move(previous, new_folder)) {
		set_error(error, error_size, "%s can't be moved to %s", previous, new_folder);
		return false;
	}
	state.kind = AERON_UPDATE_STATE_STAGED;
	state.staged = build;
	if (!AeronUpdateState_Write(staging, &state)) {
		set_error(error, error_size, "%s/state.json can't be written", staging);
		return false;
	}
	return true;
}

void AeronUpdateSwap_EmptyTrash(const char* staging) {
	char trash[PATH_SIZE];
	if (join(trash, staging, "trash"))
		AeronUpdateFiles_RemoveTree(trash);
}
