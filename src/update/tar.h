#ifndef AERON_UPDATE_TAR_H
#define AERON_UPDATE_TAR_H

/*
 * Reads a tar archive in the ustar format from memory. It only accepts what
 * an update package may hold: files, folders and symbolic links, with paths
 * that stay inside the folder that the archive is extracted to.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A ustar path has a prefix of up to 155 characters, a '/' and a name of up
 * to 100 characters. */
#define AERON_UPDATE_TAR_PATH_SIZE 257
#define AERON_UPDATE_TAR_LINK_SIZE 101

typedef enum AeronUpdateTarType {
	AERON_UPDATE_TAR_FILE,
	AERON_UPDATE_TAR_FOLDER,
	AERON_UPDATE_TAR_LINK,
} AeronUpdateTarType;

typedef struct AeronUpdateTarEntry {
	AeronUpdateTarType type;
	/* The path is relative and uses '/'. It has no "." or ".." part, no
	   '\\', no ':' and no control character, and it doesn't end with '/'. */
	char path[AERON_UPDATE_TAR_PATH_SIZE];
	/* A link's target follows the same rules as a path. It is relative to
	   the link's folder, so a link can't point outside the archive's
	   folder. */
	char link[AERON_UPDATE_TAR_LINK_SIZE];
	/* A file's bytes are in the archive's memory. */
	const uint8_t* data;
	size_t size;
	/* The owner may run the file. */
	bool executable;
} AeronUpdateTarEntry;

typedef struct AeronUpdateTar {
	const uint8_t* data;
	size_t size;
	size_t offset;
} AeronUpdateTar;

/* Starts reading the `size` bytes of an archive. The memory must stay valid
 * while entries are read and used. */
void AeronUpdateTar_Open(AeronUpdateTar* tar, const uint8_t* data, size_t size);

/* Reads the next entry. Returns 1 and fills *entry, or 0 at the end of the
 * archive. Returns -1 when the archive is damaged or has an entry that isn't
 * allowed, and `error` then has the reason. */
int AeronUpdateTar_Next(AeronUpdateTar* tar, AeronUpdateTarEntry* entry, char* error, size_t error_size);

#endif /* AERON_UPDATE_TAR_H */
