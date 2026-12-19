#include "lock.h"

#include <stdlib.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "files.h"

struct AeronUpdateLock {
	HANDLE file;
};

AeronUpdateLock* AeronUpdateLock_Open(const char* path) {
	char folder[4096];
	const char* slash = strrchr(path, '/');
	if (slash && (size_t)(slash - path) < sizeof folder) {
		memcpy(folder, path, (size_t)(slash - path));
		folder[slash - path] = '\0';
		AeronUpdateFiles_MakeFolder(folder);
	}
	const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
	wchar_t* wide = count > 0 ? malloc((size_t)count * sizeof *wide) : NULL;
	AeronUpdateLock* lock = malloc(sizeof *lock);
	if (wide && lock && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, count) == count)
		lock->file = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE,
								 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
								 FILE_ATTRIBUTE_NORMAL, NULL);
	else if (lock)
		lock->file = INVALID_HANDLE_VALUE;
	free(wide);
	if (!lock || lock->file == INVALID_HANDLE_VALUE) {
		free(lock);
		return NULL;
	}
	return lock;
}

/* The lock is on the first byte of the file. Windows allows a lock on a
 * byte that the file doesn't have. */
bool AeronUpdateLock_Take(AeronUpdateLock* lock, bool exclusive) {
	OVERLAPPED where;
	/* Windows refuses an exclusive lock on a byte that the same file handle
	   already holds as shared. */
	AeronUpdateLock_Release(lock);
	memset(&where, 0, sizeof where);
	return LockFileEx(lock->file, LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0, 1,
					  0, &where) != 0;
}

void AeronUpdateLock_Release(AeronUpdateLock* lock) {
	OVERLAPPED where;
	memset(&where, 0, sizeof where);
	UnlockFileEx(lock->file, 0, 1, 0, &where);
}

void AeronUpdateLock_Close(AeronUpdateLock* lock) {
	if (!lock)
		return;
	CloseHandle(lock->file);
	free(lock);
}
