#ifndef AERON_UPDATE_NAMES_H
#define AERON_UPDATE_NAMES_H

/*
 * Reads package-files.txt, which a build has at its top on Windows and
 * Linux. It lists the names of the files and folders at the top of the
 * build, one on each line, such as "resources" and "Game.exe". Those are
 * the entries that the updater moves when it installs a build. It leaves
 * alone every other file in the install folder.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AERON_UPDATE_NAMES_FILE "package-files.txt"
#define AERON_UPDATE_NAMES_FILE_MAX_SIZE (1024 * 1024)
#define AERON_UPDATE_MAX_NAMES 64
/* The size includes the terminator. */
#define AERON_UPDATE_FILE_NAME_SIZE 100

typedef struct AeronUpdateNames {
	char names[AERON_UPDATE_MAX_NAMES][AERON_UPDATE_FILE_NAME_SIZE];
	int count;
} AeronUpdateNames;

/* Returns true when `name` can be at the top of a build. It has no '/',
 * '\\', ':' or control character, and it doesn't start with '.', so it
 * can't name the staging folder or a folder above. */
bool AeronUpdateNames_IsValid(const char* name);

/* Reads the text of a package-files.txt. The names come in the order of
 * the file, each one once. package-files.txt is itself a file of the build,
 * so it is always the first name, and the file doesn't have to list it.
 * Empty lines are skipped. Returns false when a name isn't valid or when
 * there are too many. */
bool AeronUpdateNames_Read(const uint8_t* text, size_t size, AeronUpdateNames* out);

/* Returns the index of `name`, or -1. */
int AeronUpdateNames_Find(const AeronUpdateNames* names, const char* name);

#endif /* AERON_UPDATE_NAMES_H */
