#include "stage.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zstd.h>

#include "files.h"
#include "names.h"
#include "state.h"
#include "tar.h"
#include "verify.h"

/* The package and its archive are both held in memory, so their sizes are
 * limited. */
#define MAX_PACKAGE_SIZE ((uint64_t)1 << 30)
#define MAX_UNPACKED_SIZE ((uint64_t)2 << 30)
/* The drive must have this much free space beside the unpacked build. */
#define FREE_SPACE_MARGIN ((uint64_t)64 << 20)

#define PATH_SIZE 4096

static AeronUpdateResult fail(AeronUpdateResult result, char* error, size_t error_size, const char* format,
							  ...) {
	if (error && error_size > 0) {
		va_list args;
		va_start(args, format);
		vsnprintf(error, error_size, format, args);
		va_end(args);
	}
	return result;
}

static bool is_cancelled(const AeronUpdateProgress* progress) { return progress && progress->cancel; }

static void set_phase(AeronUpdateProgress* progress, AeronUpdatePhase phase, uint64_t total) {
	if (!progress)
		return;
	progress->done = 0;
	progress->total = (int)(total / 1024);
	progress->phase = phase;
}

/* The total is the size that the feed gives, which is known from the
 * start. The server's own total is ignored. */
static bool on_download(void* user, uint64_t received, uint64_t total) {
	AeronUpdateProgress* progress = user;
	(void)total;
	if (!progress)
		return true;
	progress->done = (int)(received / 1024);
	return !progress->cancel;
}

static bool join(char out[PATH_SIZE], const char* folder, const char* name) {
	const int length = snprintf(out, PATH_SIZE, "%s/%s", folder, name);
	return length > 0 && length < PATH_SIZE;
}

/* Adds the first part of `path`, which is its name at the top of the
 * archive, to `names`, once. */
static bool add_top_name(AeronUpdateNames* names, const char* path) {
	char name[AERON_UPDATE_FILE_NAME_SIZE];
	const size_t length = strcspn(path, "/");
	if (length >= sizeof name)
		return false;
	memcpy(name, path, length);
	name[length] = '\0';
	if (AeronUpdateNames_Find(names, name) >= 0)
		return true;
	if (!AeronUpdateNames_IsValid(name) || names->count == AERON_UPDATE_MAX_NAMES)
		return false;
	memcpy(names->names[names->count++], name, length + 1);
	return true;
}

/* Checks package-files.txt against the entries at the top of the archive.
 * The swap moves the names that the file lists and no others, so a name
 * that is missing from the file would stay in new/. The swap also moves
 * them in the file's order, and the program must be moved last (swap.h). */
static bool check_file_list(const AeronUpdateStage* stage, const uint8_t* text, size_t size,
							const AeronUpdateNames* top, char* error, size_t error_size) {
	AeronUpdateNames list;
	const size_t program_length = strcspn(stage->program, "/");
	if (!AeronUpdateNames_Read(text, size, &list)) {
		fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size,
			 "package-files.txt has a name that isn't allowed, or too many names");
		return false;
	}
	for (int i = 0; i < top->count; i++) {
		if (AeronUpdateNames_Find(&list, top->names[i]) < 0) {
			fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size, "%s isn't in package-files.txt",
				 top->names[i]);
			return false;
		}
	}
	const char* last = list.names[list.count - 1];
	if (strlen(last) != program_length || strncmp(last, stage->program, program_length) != 0) {
		fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size,
			 "package-files.txt doesn't end with the program");
		return false;
	}
	return true;
}

/* Reads every entry of the archive without writing anything. Returns false
 * when the archive can't be a package of this game for this system. */
static bool check_archive(const AeronUpdateStage* stage, const uint8_t* archive, size_t size, char* error,
						  size_t error_size) {
	const size_t bundle_length = stage->bundle ? strlen(stage->bundle) : 0;
	const uint8_t* file_list = NULL;
	size_t file_list_size = 0;
	bool has_program = false;
	AeronUpdateNames top = { .count = 0 };
	AeronUpdateTar tar;
	AeronUpdateTarEntry entry;
	int next;

	AeronUpdateTar_Open(&tar, archive, size);
	while ((next = AeronUpdateTar_Next(&tar, &entry, error, error_size)) > 0) {
		if (stage->bundle && (strncmp(entry.path, stage->bundle, bundle_length) != 0 ||
							  (entry.path[bundle_length] != '/' && entry.path[bundle_length] != '\0'))) {
			fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size, "%s is outside %s", entry.path,
				 stage->bundle);
			return false;
		}
#ifdef _WIN32
		if (entry.type == AERON_UPDATE_TAR_LINK) {
			fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size, "%s is a symbolic link", entry.path);
			return false;
		}
		/* Windows runs a file whatever its mode in the archive says. */
		entry.executable = true;
#endif
		if (!stage->bundle && !add_top_name(&top, entry.path)) {
			fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size,
				 "%s has a first part that isn't allowed, or the package has too many entries at its top",
				 entry.path);
			return false;
		}
		if (entry.type == AERON_UPDATE_TAR_FILE) {
			if (strcmp(entry.path, AERON_UPDATE_NAMES_FILE) == 0) {
				file_list = entry.data;
				file_list_size = (size_t)entry.size;
			}
			has_program = has_program || (strcmp(entry.path, stage->program) == 0 && entry.executable);
		}
	}
	if (next < 0)
		return false;
	if (!stage->bundle && !file_list) {
		fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size, "the package has no package-files.txt");
		return false;
	}
	if (!stage->bundle && !check_file_list(stage, file_list, file_list_size, &top, error, error_size))
		return false;
	if (!has_program) {
		fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size,
			 "the package doesn't have the program %s, or the program can't be run", stage->program);
		return false;
	}
	return true;
}

/* Makes the folder that `path` is in. `made` remembers the last folder, so
 * that the files of one folder make it once. */
static bool make_parent(const char* path, char made[PATH_SIZE]) {
	char parent[PATH_SIZE];
	const char* slash = strrchr(path, '/');
	const size_t length = (size_t)(slash - path);
	memcpy(parent, path, length);
	parent[length] = '\0';
	if (strcmp(parent, made) == 0)
		return true;
	if (!AeronUpdateFiles_MakeFolder(parent))
		return false;
	memcpy(made, parent, length + 1);
	return true;
}

/* Extracts an archive that check_archive accepted into the empty folder
 * `folder`. */
static AeronUpdateResult extract(const uint8_t* archive, size_t size, const char* folder,
								 AeronUpdateProgress* progress, char* error, size_t error_size) {
	char path[PATH_SIZE], made[PATH_SIZE] = "";
	AeronUpdateTar tar;
	AeronUpdateTarEntry entry;

	AeronUpdateTar_Open(&tar, archive, size);
	while (AeronUpdateTar_Next(&tar, &entry, error, error_size) > 0) {
		bool ok = join(path, folder, entry.path);
		if (is_cancelled(progress))
			return fail(AERON_UPDATE_CANCELLED, error, error_size, "the update was cancelled");
		if (ok && entry.type == AERON_UPDATE_TAR_FOLDER)
			ok = AeronUpdateFiles_MakeFolder(path);
		else if (ok && entry.type == AERON_UPDATE_TAR_FILE)
			ok = make_parent(path, made) &&
				 AeronUpdateFiles_Write(path, entry.data, entry.size, entry.executable);
		else if (ok)
			ok = make_parent(path, made) && AeronUpdateFiles_Link(path, entry.link);
		if (!ok)
			return fail(AERON_UPDATE_WRITE_FAILED, error, error_size, "%s can't be written", path);
		/* The progress counts the archive's bytes, headers included, so
		   that it ends at the total. */
		if (progress)
			progress->done = (int)(tar.offset / 1024);
	}
	if (progress)
		progress->done = progress->total;
	return AERON_UPDATE_OK;
}

/* Replaces what the staging folder holds with the build of `archive`. */
static AeronUpdateResult replace_staged(const AeronUpdateStage* stage, const AeronUpdateInfo* info,
										const uint8_t* archive, size_t size, AeronUpdateProgress* progress,
										char* error, size_t error_size) {
	char new_folder[PATH_SIZE];
	AeronUpdateState state;
	if (!join(new_folder, stage->folder, "new"))
		return fail(AERON_UPDATE_WRITE_FAILED, error, error_size, "the staging folder's path is too long");

	/* The state must stop saying that a build is staged before new/
	   changes. If the game crashed during the extraction with the old
	   state, the next start would install half a build. */
	AeronUpdateState_Read(stage->folder, &state);
	if (state.kind == AERON_UPDATE_STATE_SWAPPING)
		return fail(AERON_UPDATE_WRITE_FAILED, error, error_size, "an install stopped halfway");
	if (state.kind == AERON_UPDATE_STATE_STAGED) {
		state.kind = AERON_UPDATE_STATE_NONE;
		if (!AeronUpdateState_Write(stage->folder, &state))
			return fail(AERON_UPDATE_WRITE_FAILED, error, error_size, "%s/state.json can't be written",
						stage->folder);
	}
	if (!AeronUpdateFiles_RemoveTree(new_folder))
		return fail(AERON_UPDATE_WRITE_FAILED, error, error_size, "%s can't be deleted", new_folder);
	if (!AeronUpdateFiles_MakeFolder(new_folder))
		return fail(AERON_UPDATE_WRITE_FAILED, error, error_size, "%s can't be made", new_folder);

	set_phase(progress, AERON_UPDATE_PHASE_EXTRACT, size);
	AeronUpdateResult result = extract(archive, size, new_folder, progress, error, error_size);
	if (result == AERON_UPDATE_OK) {
		/* The build in previous/ stays in the state, so that the player can
		   still go back to it. */
		state.kind = AERON_UPDATE_STATE_STAGED;
		memset(&state.staged, 0, sizeof state.staged);
		snprintf(state.staged.channel, sizeof state.staged.channel, "%s", info->channel);
		snprintf(state.staged.version, sizeof state.staged.version, "%s", info->version);
		snprintf(state.staged.commit, sizeof state.staged.commit, "%s", info->commit);
		snprintf(state.staged.date, sizeof state.staged.date, "%s", info->date);
		state.staged.number = info->build;
		state.staged.config_version = info->package.config_version;
		state.starts = 0;
		state.error[0] = '\0';
		if (!AeronUpdateState_Write(stage->folder, &state))
			result = fail(AERON_UPDATE_WRITE_FAILED, error, error_size, "%s/state.json can't be written",
						  stage->folder);
	}
	if (result != AERON_UPDATE_OK)
		AeronUpdateFiles_RemoveTree(new_folder);
	return result;
}

/* Downloads the package and checks its size and its hash. On
 * AERON_UPDATE_OK, the caller frees *package. */
static AeronUpdateResult download(const AeronUpdateStage* stage, const AeronUpdatePackage* expected,
								  AeronUpdateProgress* progress, uint8_t** package, char* error,
								  size_t error_size) {
	uint8_t hash[AERON_UPDATE_SHA512_SIZE];
	size_t size = 0;

	set_phase(progress, AERON_UPDATE_PHASE_DOWNLOAD, expected->size);
	const AeronHttpResult http = stage->fetch(stage->fetch_user, expected->url, (size_t)expected->size,
											  on_download, progress, package, &size, error, error_size);
	switch (http) {
		case AERON_HTTP_OK:
			break;
		case AERON_HTTP_NOT_FOUND:
			return fail(AERON_UPDATE_PACKAGE_GONE, error, error_size, "the server doesn't have %s",
						expected->url);
		case AERON_HTTP_NO_CONNECTION:
			return AERON_UPDATE_NO_CONNECTION;
		case AERON_HTTP_CANCELLED:
			return fail(AERON_UPDATE_CANCELLED, error, error_size, "the update was cancelled");
		default:
			return AERON_UPDATE_DOWNLOAD_FAILED;
	}

	set_phase(progress, AERON_UPDATE_PHASE_CHECK, 0);
	AeronUpdateResult result = AERON_UPDATE_OK;
	if (size != expected->size) {
		result = fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size,
					  "the package has %llu bytes, and the feed says %llu", (unsigned long long)size,
					  (unsigned long long)expected->size);
	} else {
		AeronUpdateVerify_Sha512(*package, size, hash);
		if (memcmp(hash, expected->sha512, sizeof hash) != 0)
			result = fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size,
						  "the package doesn't have the SHA-512 that the feed gives");
	}
	if (result != AERON_UPDATE_OK) {
		free(*package);
		*package = NULL;
	}
	return result;
}

AeronUpdateResult AeronUpdateStage_Run(const AeronUpdateStage* stage, const AeronUpdateInfo* info,
									   AeronUpdateProgress* progress, char* error, size_t error_size) {
	const AeronUpdatePackage* expected = &info->package;
	uint8_t* package = NULL;

	if (error && error_size > 0)
		error[0] = '\0';
	if (!info->has_package)
		return fail(AERON_UPDATE_FEED_INVALID, error, error_size,
					"the build has no package for this platform");
	if (expected->size > MAX_PACKAGE_SIZE || expected->unpacked_size > MAX_UNPACKED_SIZE)
		return fail(AERON_UPDATE_NO_MEMORY, error, error_size,
					"the package is larger than the updater accepts");

	const uint64_t free_space =
		AeronUpdateFiles_MakeFolder(stage->folder) ? AeronUpdateFiles_FreeSpace(stage->folder) : 0;
	if (free_space != 0 && free_space < expected->unpacked_size + FREE_SPACE_MARGIN)
		return fail(AERON_UPDATE_WRITE_FAILED, error, error_size,
					"the drive has %llu MiB free, and the build needs %llu MiB",
					(unsigned long long)(free_space >> 20),
					(unsigned long long)((expected->unpacked_size + FREE_SPACE_MARGIN) >> 20));

	AeronUpdateResult result = download(stage, expected, progress, &package, error, error_size);
	if (result != AERON_UPDATE_OK)
		return result;

	const size_t unpacked_size = (size_t)expected->unpacked_size;
	uint8_t* archive = malloc(unpacked_size);
	if (!archive) {
		result = fail(AERON_UPDATE_NO_MEMORY, error, error_size, "there is no memory to unpack the package");
	} else if (ZSTD_decompress(archive, unpacked_size, package, (size_t)expected->size) != unpacked_size) {
		/* An error of zstd is a number above every size, so it fails this
		   test too. */
		result = fail(AERON_UPDATE_PACKAGE_DAMAGED, error, error_size,
					  "the package doesn't decompress to the %llu bytes that the feed says",
					  (unsigned long long)expected->unpacked_size);
	}
	free(package);

	if (result == AERON_UPDATE_OK && !check_archive(stage, archive, unpacked_size, error, error_size))
		result = AERON_UPDATE_PACKAGE_DAMAGED;
	if (result == AERON_UPDATE_OK && is_cancelled(progress))
		result = fail(AERON_UPDATE_CANCELLED, error, error_size, "the update was cancelled");
	if (result == AERON_UPDATE_OK)
		result = replace_staged(stage, info, archive, unpacked_size, progress, error, error_size);
	free(archive);
	return result;
}

bool AeronUpdateStage_Discard(const char* folder) {
	char new_folder[PATH_SIZE];
	AeronUpdateState state;
	AeronUpdateState_Read(folder, &state);
	if (state.kind == AERON_UPDATE_STATE_SWAPPING)
		return false;
	if (state.kind == AERON_UPDATE_STATE_STAGED) {
		state.kind = AERON_UPDATE_STATE_NONE;
		if (!AeronUpdateState_Write(folder, &state))
			return false;
	}
	if (join(new_folder, folder, "new"))
		AeronUpdateFiles_RemoveTree(new_folder);
	return true;
}
