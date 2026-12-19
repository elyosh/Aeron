/* Asks the system headers for flock, which a strict C compiler otherwise
 * hides. */
#define _DEFAULT_SOURCE
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "lock.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#include "files.h"

struct AeronUpdateLock {
	int fd;
};

AeronUpdateLock* AeronUpdateLock_Open(const char* path) {
	char folder[4096];
	const char* slash = strrchr(path, '/');
	if (slash && (size_t)(slash - path) < sizeof folder) {
		memcpy(folder, path, (size_t)(slash - path));
		folder[slash - path] = '\0';
		AeronUpdateFiles_MakeFolder(folder);
	}
	AeronUpdateLock* lock = malloc(sizeof *lock);
	if (!lock)
		return NULL;
	/* O_CLOEXEC keeps the file out of a program that this one starts. That
	   program would hold the lock without knowing it. */
	lock->fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (lock->fd < 0) {
		free(lock);
		return NULL;
	}
	return lock;
}

bool AeronUpdateLock_Take(AeronUpdateLock* lock, bool exclusive) {
	/* When flock can't change a lock that is held, some systems keep the
	   old lock and others drop it. Releasing it first gives the same
	   result everywhere. */
	flock(lock->fd, LOCK_UN);
	return flock(lock->fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0;
}

void AeronUpdateLock_Release(AeronUpdateLock* lock) { flock(lock->fd, LOCK_UN); }

void AeronUpdateLock_Close(AeronUpdateLock* lock) {
	if (!lock)
		return;
	close(lock->fd);
	free(lock);
}
