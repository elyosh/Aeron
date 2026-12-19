#ifndef AERON_UPDATE_STAGE_H
#define AERON_UPDATE_STAGE_H

/*
 * Downloads an update package and extracts it into the staging folder,
 * beside the installed files. It doesn't touch the installed files. The
 * swap installs the build later (swap.h).
 *
 * In the staging folder, state.json tells what the folder holds (state.h),
 * and new/ holds the staged build, laid out as in the package.
 */

#include "aeron/http.h"
#include "aeron/update.h"

/* Downloads `url` into memory. It has the arguments and the results of
 * Aeron_HttpGet, after `user`. A test gives a function that reads a file
 * instead. */
typedef AeronHttpResult (*AeronUpdateFetch)(void* user, const char* url, size_t max_size,
											AeronHttpProgress progress, void* progress_user, uint8_t** out,
											size_t* out_size, char* error, size_t error_size);

typedef struct AeronUpdateStage {
	/* This is the staging folder's path on the computer. The folder is made
	   when it is missing. */
	const char* folder;
	/* On macOS, this is the name of the application bundle, such as
	   "Game.app", and every entry of the package must be inside it. On the
	   other systems it is NULL. The package must then have
	   package-files.txt at its top, which names every entry at the top of
	   the package and ends with the program (names.h). */
	const char* bundle;
	/* This is the program's path in the package, such as "Game.exe" or
	   "Game.app/Contents/MacOS/Game". The package must have this file. */
	const char* program;
	AeronUpdateFetch fetch;
	void* fetch_user;
} AeronUpdateStage;

/* Stages the build that `info` describes. It blocks, so call it from a
 * worker thread. `progress` and `error` may be NULL.
 *
 * It downloads the package, checks its size and its SHA-512, decompresses
 * it and checks every entry of its archive. Up to there it only makes the
 * staging folder: a build that was staged before is still there after a
 * failure. Then it deletes new/, extracts the archive into it, and writes
 * the state. A failure in this last part leaves no build staged.
 *
 * On any other result than AERON_UPDATE_OK, `error` has the reason, for
 * the log.
 *
 * The caller holds the install's "stage" lock (lock.h). */
AeronUpdateResult AeronUpdateStage_Run(const AeronUpdateStage* stage, const AeronUpdateInfo* info,
									   AeronUpdateProgress* progress, char* error, size_t error_size);

/* Forgets the staged build and deletes new/. Returns false when the state
 * can't be written, and the build is then still staged. It also returns
 * false when an install stopped halfway. */
bool AeronUpdateStage_Discard(const char* folder);

#endif /* AERON_UPDATE_STAGE_H */
