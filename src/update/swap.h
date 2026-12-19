#ifndef AERON_UPDATE_SWAP_H
#define AERON_UPDATE_SWAP_H

/*
 * Installs the staged build: it exchanges the installed files with the
 * files in the staging folder's new/, and keeps the old files in
 * previous/. A game calls it when it starts and when it quits, while it
 * has none of its own files open.
 *
 * Every step is a rename inside one drive, and the state file says how far
 * the swap is. A swap that fails is undone. A swap that is stopped, by a
 * crash or a power cut, is finished or undone when the game starts again.
 *
 * On Windows and Linux, the swap moves the entries at the top of the
 * install folder that package-files.txt names (names.h), one after the
 * other: first those that only the old build has, then those of the new
 * build in the order of its file. The program is the last name of the
 * file, so it is moved last. Other files in the install folder stay.
 *
 * On macOS, the application bundle is the only entry.
 *
 * The caller holds the install's "run" lock as exclusive (lock.h), so that
 * no other copy of the game runs from these files.
 */

#include "aeron/update.h"

typedef struct AeronUpdateSwap {
	/* The three paths come from status.h. `bundle` is NULL on Windows and
	   Linux. */
	const char* folder;
	const char* staging;
	const char* bundle;
	/* Describes the build that runs. It becomes the previous build. */
	const AeronUpdateBuild* installed;
	/* Only a test sets this. It is called before each move, and the move
	   fails when it returns false. */
	bool (*allow_move)(void* user);
	void* allow_move_user;
} AeronUpdateSwap;

typedef enum AeronUpdateSwapResult {
	/* There was nothing to do, and the installed files didn't change. */
	AERON_UPDATE_SWAP_NOTHING,
	/* The installed files are now those of the staged build, and the state
	   says that it is applied. */
	AERON_UPDATE_SWAP_INSTALLED,
	/* A swap that had stopped was undone. The installed files are those of
	   the old build, and the other build is staged again. */
	AERON_UPDATE_SWAP_RESTORED,
	/* A move failed. The installed files are those of the old build, and
	   the build is still staged, unless `error` says that the undo failed
	   too. The game goes on as usual. */
	AERON_UPDATE_SWAP_FAILED,
} AeronUpdateSwapResult;

/* Installs the staged build, if there is one. `error` may be NULL. After
 * AERON_UPDATE_SWAP_INSTALLED, the program that runs is still the old one,
 * so the game starts again. */
AeronUpdateSwapResult AeronUpdateSwap_Run(const AeronUpdateSwap* swap, char* error, size_t error_size);

/* Finishes or undoes a swap that stopped halfway, if the state says that
 * there is one. A game calls it when it starts, before
 * AeronUpdateSwap_Run. It finishes the swap when the build that runs is
 * the one that was being installed, and undoes it when not.
 *
 * *moved tells whether it moved files to do so. The game then starts
 * again, because it may have loaded files of both builds. */
AeronUpdateSwapResult AeronUpdateSwap_Repair(const AeronUpdateSwap* swap, bool* moved, char* error,
											 size_t error_size);

/* Counts one start of an installed build that hasn't confirmed yet, and
 * returns the count. Returns 0 when there is no such build. A game calls
 * it when it starts. A count above 2 means that the new build failed to
 * start twice. */
int AeronUpdateSwap_CountStart(const char* staging);

/* Tells the updater that the installed build works. A game calls it after
 * it ran for a while, or when it quits normally. */
void AeronUpdateSwap_Confirm(const char* staging);

/* Stages the build in previous/, so that the next swap installs it again.
 * A build that was staged is dropped. Returns false when there is no
 * previous build, or when it can't be moved. */
bool AeronUpdateSwap_StagePrevious(const char* staging, char* error, size_t error_size);

/* Deletes trash/, which holds the builds that a swap removed from
 * previous/. It can take a while, so a game calls it from a thread. */
void AeronUpdateSwap_EmptyTrash(const char* staging);

#endif /* AERON_UPDATE_SWAP_H */
