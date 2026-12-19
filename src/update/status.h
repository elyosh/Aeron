#ifndef AERON_UPDATE_STATUS_H
#define AERON_UPDATE_STATUS_H

/*
 * Finds where a game is installed, and tells whether the game can replace
 * its own files there.
 */

#include "aeron/update.h"

typedef struct AeronUpdateInstall {
	/* The install folder holds the program. On macOS it holds the
	   application bundle. */
	char folder[4096];
	/* The staging folder is in the install folder, so that a file moves
	   between them without being copied: ".update", or ".Game-update" for
	   the bundle "Game.app". */
	char staging[4096];
	/* `bundle` is the bundle's name on macOS, such as "Game.app", and ""
	   elsewhere. */
	char bundle[256];
	/* `program` is the program's path from the install folder, such as
	   "Game.exe" or "Game.app/Contents/MacOS/Game". An update package has
	   the program at the same path. */
	char program[512];
} AeronUpdateInstall;

/* Fills `out` from the full path of the running program. Returns false
 * when the path can't be an install: on macOS, the program must be in
 * "<name>.app/Contents/MacOS". */
bool AeronUpdateStatus_Locate(const char* program_path, AeronUpdateInstall* out);

/* Tells whether the game can replace its files. It makes the staging
 * folder to find out. */
AeronUpdateInstallStatus AeronUpdateStatus_Install(const AeronUpdateInstall* install);

/* Tells whether this computer and this updater can install `package`. */
AeronUpdateInstallStatus AeronUpdateStatus_Package(const AeronUpdatePackage* package);

/* Writes the system's version, in the form that a package's `min_os` has:
 * "10.0.19045" on Windows, "15.2" on macOS, and the version of glibc on
 * Linux, such as "2.36". Returns false when it can't tell. */
bool AeronUpdateStatus_SystemVersion(char* out, size_t out_size);

/* Writes the path of one of the install's two lock files (lock.h). `kind`
 * is "run" or "stage". The files are in `user_folder`/update, and their
 * name has a hash of the staging folder's path, so that two installs don't
 * share them. */
bool AeronUpdateStatus_LockPath(const char* user_folder, const AeronUpdateInstall* install, const char* kind,
								char* out, size_t out_size);

#endif /* AERON_UPDATE_STATUS_H */
