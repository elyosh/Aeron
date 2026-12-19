/* Asks the system headers for the POSIX functions, which a strict C
 * compiler otherwise hides. */
#define _XOPEN_SOURCE 700

#include "files.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define PATH_SIZE 4096

static bool is_folder(const char* path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool AeronUpdateFiles_MakeFolder(const char* path) {
	char parent[PATH_SIZE];
	if (mkdir(path, 0755) == 0) {
		/* The mode given to mkdir loses the bits of the process's umask. */
		chmod(path, 0755);
		return true;
	}
	if (errno != ENOENT)
		return is_folder(path);
	const char* slash = strrchr(path, '/');
	if (!slash || slash == path || (size_t)(slash - path) >= sizeof parent)
		return false;
	memcpy(parent, path, (size_t)(slash - path));
	parent[slash - path] = '\0';
	if (!AeronUpdateFiles_MakeFolder(parent))
		return false;
	if (mkdir(path, 0755) != 0)
		return is_folder(path);
	chmod(path, 0755);
	return true;
}

bool AeronUpdateFiles_Write(const char* path, const uint8_t* data, size_t size, bool executable) {
	const mode_t mode = executable ? 0755 : 0644;
	/* A link at `path` is replaced, and not the file that it points to. */
	if (unlink(path) != 0 && errno != ENOENT)
		return false;
	const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode);
	if (fd < 0)
		return false;
	bool ok = fchmod(fd, mode) == 0;
	size_t written = 0;
	while (ok && written < size) {
		const ssize_t count = write(fd, data + written, size - written);
		if (count < 0 && errno == EINTR)
			continue;
		ok = count > 0;
		if (ok)
			written += (size_t)count;
	}
	ok = ok && fsync(fd) == 0;
	return close(fd) == 0 && ok;
}

bool AeronUpdateFiles_Read(const char* path, size_t max_size, uint8_t** data, size_t* size) {
	struct stat st;
	*data = NULL;
	*size = 0;
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	bool ok =
		fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 && (uint64_t)st.st_size <= max_size;
	uint8_t* bytes = ok ? malloc((size_t)st.st_size + 1) : NULL;
	size_t length = 0;
	ok = bytes != NULL;
	while (ok && length < (size_t)st.st_size) {
		const ssize_t count = read(fd, bytes + length, (size_t)st.st_size - length);
		if (count < 0 && errno == EINTR)
			continue;
		ok = count > 0;
		if (ok)
			length += (size_t)count;
	}
	close(fd);
	if (!ok) {
		free(bytes);
		return false;
	}
	*data = bytes;
	*size = length;
	return true;
}

bool AeronUpdateFiles_Link(const char* path, const char* target) { return symlink(target, path) == 0; }

bool AeronUpdateFiles_Rename(const char* from, const char* to) { return rename(from, to) == 0; }

bool AeronUpdateFiles_Exists(const char* path) {
	struct stat st;
	return lstat(path, &st) == 0;
}

bool AeronUpdateFiles_Move(const char* from, const char* to) {
	return !AeronUpdateFiles_Exists(to) && rename(from, to) == 0;
}

void AeronUpdateFiles_Touch(const char* path) { utimensat(AT_FDCWD, path, NULL, 0); }

uint64_t AeronUpdateFiles_FreeSpace(const char* path) {
	struct statvfs drive;
	if (statvfs(path, &drive) != 0)
		return 0;
	return (uint64_t)drive.f_bavail * drive.f_frsize;
}

bool AeronUpdateFiles_RealPath(const char* path, char* out, size_t out_size) {
	char* real = realpath(path, NULL);
	const bool ok = real && strlen(real) < out_size;
	if (ok)
		memcpy(out, real, strlen(real) + 1);
	free(real);
	return ok;
}

bool AeronUpdateFiles_RemoveTree(const char* path) {
	struct stat st;
	char child[PATH_SIZE];
	if (lstat(path, &st) != 0)
		return errno == ENOENT;
	if (!S_ISDIR(st.st_mode))
		return unlink(path) == 0;
	DIR* folder = opendir(path);
	if (!folder)
		return false;
	bool ok = true;
	struct dirent* entry;
	while (ok && (entry = readdir(folder)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;
		const int length = snprintf(child, sizeof child, "%s/%s", path, entry->d_name);
		ok = length > 0 && (size_t)length < sizeof child && AeronUpdateFiles_RemoveTree(child);
	}
	closedir(folder);
	return ok && rmdir(path) == 0;
}
