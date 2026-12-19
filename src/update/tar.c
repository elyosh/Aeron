#include "tar.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define BLOCK_SIZE 512

/* These give where each field of a ustar header starts, and its size. */
#define NAME_OFFSET 0
#define NAME_SIZE 100
#define MODE_OFFSET 100
#define MODE_SIZE 8
#define SIZE_OFFSET 124
#define SIZE_SIZE 12
#define CHECKSUM_OFFSET 148
#define CHECKSUM_SIZE 8
#define TYPE_OFFSET 156
#define LINK_OFFSET 157
#define LINK_SIZE 100
#define MAGIC_OFFSET 257
#define PREFIX_OFFSET 345
#define PREFIX_SIZE 155

static int fail(char* error, size_t error_size, const char* format, ...) {
	if (error && error_size > 0) {
		va_list args;
		va_start(args, format);
		vsnprintf(error, error_size, format, args);
		va_end(args);
	}
	return -1;
}

/* Reads a number written in octal digits. Spaces may come before it, and
 * only spaces and zero bytes after it. A size that GNU tar writes in binary,
 * for a file over 8 GiB, isn't accepted. */
static bool read_octal(const uint8_t* field, size_t size, uint64_t* out) {
	size_t i = 0;
	uint64_t value = 0;
	bool has_digit = false;
	while (i < size && field[i] == ' ')
		i++;
	for (; i < size && field[i] >= '0' && field[i] <= '7'; i++) {
		value = value * 8 + (uint64_t)(field[i] - '0');
		has_digit = true;
	}
	for (; i < size; i++) {
		if (field[i] != '\0' && field[i] != ' ')
			return false;
	}
	*out = value;
	return has_digit;
}

/* Copies a text field, which ends at its first zero byte or fills the whole
 * field. `out` holds `size` + 1 characters. */
static void read_text(const uint8_t* field, size_t size, char* out) {
	size_t length = 0;
	while (length < size && field[length] != '\0')
		length++;
	memcpy(out, field, length);
	out[length] = '\0';
}

/* Returns true when `path` is relative and stays under the folder that it
 * is relative to. ':' is refused because Windows reads "C:name" as a path
 * on drive C, and "name:other" as a second stream of a file. */
static bool is_safe_path(const char* path) {
	const char* part = path;
	if (path[0] == '\0')
		return false;
	for (const char* c = path;; c++) {
		if (*c == '/' || *c == '\0') {
			const size_t length = (size_t)(c - part);
			if (length == 0 || (length == 1 && part[0] == '.') ||
				(length == 2 && part[0] == '.' && part[1] == '.'))
				return false;
			if (*c == '\0')
				return true;
			part = c + 1;
		} else if ((unsigned char)*c < 0x20 || *c == 0x7F || *c == '\\' || *c == ':') {
			return false;
		}
	}
}

/* Copies `path` for an error message, with '?' for the characters that a
 * log shouldn't get. */
static const char* printable(const char* path, char out[AERON_UPDATE_TAR_PATH_SIZE]) {
	size_t i = 0;
	for (; path[i] != '\0' && i < AERON_UPDATE_TAR_PATH_SIZE - 1; i++)
		out[i] = path[i] >= 0x20 && path[i] <= 0x7E ? path[i] : '?';
	out[i] = '\0';
	return out;
}

void AeronUpdateTar_Open(AeronUpdateTar* tar, const uint8_t* data, size_t size) {
	tar->data = data;
	tar->size = size;
	tar->offset = 0;
}

int AeronUpdateTar_Next(AeronUpdateTar* tar, AeronUpdateTarEntry* entry, char* error, size_t error_size) {
	char name[NAME_SIZE + 1], prefix[PREFIX_SIZE + 1], shown[AERON_UPDATE_TAR_PATH_SIZE];
	uint64_t mode, size, checksum;

	memset(entry, 0, sizeof *entry);
	if (tar->offset == tar->size)
		return 0;
	if (tar->size - tar->offset < BLOCK_SIZE)
		return fail(error, error_size, "the archive ends in the middle of a header");
	const uint8_t* header = tar->data + tar->offset;

	/* The archive ends with blocks of zeros. */
	bool is_zero = true;
	for (size_t i = 0; i < BLOCK_SIZE && is_zero; i++)
		is_zero = header[i] == 0;
	if (is_zero) {
		for (size_t i = tar->offset; i < tar->size; i++) {
			if (tar->data[i] != 0)
				return fail(error, error_size, "the archive has data after its end");
		}
		tar->offset = tar->size;
		return 0;
	}

	/* The checksum is the sum of the header's bytes, with the checksum
	   field counted as spaces. */
	uint64_t sum = 0;
	for (size_t i = 0; i < BLOCK_SIZE; i++)
		sum += i >= CHECKSUM_OFFSET && i < CHECKSUM_OFFSET + CHECKSUM_SIZE ? ' ' : header[i];
	if (memcmp(header + MAGIC_OFFSET, "ustar", 6) != 0 ||
		!read_octal(header + CHECKSUM_OFFSET, CHECKSUM_SIZE, &checksum) || checksum != sum ||
		!read_octal(header + MODE_OFFSET, MODE_SIZE, &mode) ||
		!read_octal(header + SIZE_OFFSET, SIZE_SIZE, &size))
		return fail(error, error_size, "the archive has a header that isn't a ustar header");
	tar->offset += BLOCK_SIZE;

	read_text(header + NAME_OFFSET, NAME_SIZE, name);
	read_text(header + PREFIX_OFFSET, PREFIX_SIZE, prefix);
	snprintf(entry->path, sizeof entry->path, "%s%s%s", prefix, prefix[0] != '\0' ? "/" : "", name);
	size_t length = strlen(entry->path);

	const uint8_t type = header[TYPE_OFFSET];
	if (type == '0' || type == '\0') {
		entry->type = AERON_UPDATE_TAR_FILE;
	} else if (type == '5') {
		entry->type = AERON_UPDATE_TAR_FOLDER;
		/* A folder's path may end with '/'. */
		if (length > 0 && entry->path[length - 1] == '/')
			entry->path[--length] = '\0';
	} else if (type == '2') {
		entry->type = AERON_UPDATE_TAR_LINK;
		read_text(header + LINK_OFFSET, LINK_SIZE, entry->link);
	} else {
		return fail(error, error_size, "%s isn't a file, a folder or a symbolic link",
					printable(entry->path, shown));
	}

	if (!is_safe_path(entry->path))
		return fail(error, error_size, "the path %s isn't allowed", printable(entry->path, shown));
	if (entry->type == AERON_UPDATE_TAR_LINK && !is_safe_path(entry->link))
		return fail(error, error_size, "the link %s has a target that isn't allowed",
					printable(entry->path, shown));
	if (entry->type != AERON_UPDATE_TAR_FILE && size != 0)
		return fail(error, error_size, "%s isn't a file but has data", printable(entry->path, shown));
	if (size > tar->size - tar->offset)
		return fail(error, error_size, "the archive ends in the middle of %s", printable(entry->path, shown));

	entry->data = tar->data + tar->offset;
	entry->size = (size_t)size;
	entry->executable = (mode & 0100) != 0;

	/* A file's data fills whole blocks. The last entry's padding may be
	   missing. */
	const size_t padded = (entry->size + BLOCK_SIZE - 1) / BLOCK_SIZE * BLOCK_SIZE;
	tar->offset += padded < tar->size - tar->offset ? padded : tar->size - tar->offset;
	return 1;
}
