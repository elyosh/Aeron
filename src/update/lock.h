#ifndef AERON_UPDATE_LOCK_H
#define AERON_UPDATE_LOCK_H

/*
 * Locks a file so that several copies of a game don't update one install
 * at the same time. The system releases a lock when its process ends, so a
 * crash can't leave one behind.
 *
 * An install has two lock files (status.h gives their paths):
 * - Every running copy holds the "run" lock as shared. A copy installs a
 *   build only when it can take this lock as exclusive, which means that
 *   it is the only copy that runs.
 * - A copy holds the "stage" lock as exclusive while it downloads and
 *   extracts a build, so that two copies never write new/ together.
 */

#include <stdbool.h>

typedef struct AeronUpdateLock AeronUpdateLock;

/* Opens the lock file at `path`, and makes the file and its folder when
 * they are missing. It doesn't take the lock. Returns NULL when the file
 * can't be opened. */
AeronUpdateLock* AeronUpdateLock_Open(const char* path);

/* Takes the lock without waiting. Many processes can hold it as shared, or
 * one as exclusive. Returns false when another process holds it in a way
 * that doesn't allow this. If this object already held the lock, it is
 * released first, and it stays released when the call fails. */
bool AeronUpdateLock_Take(AeronUpdateLock* lock, bool exclusive);

void AeronUpdateLock_Release(AeronUpdateLock* lock);

/* Releases the lock and closes the file. `lock` may be NULL. */
void AeronUpdateLock_Close(AeronUpdateLock* lock);

#endif /* AERON_UPDATE_LOCK_H */
