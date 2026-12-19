#ifndef AERON_UPDATE_FILES_H
#define AERON_UPDATE_FILES_H

/*
 * Does the updater's file operations. Paths are the computer's own paths,
 * in UTF-8.
 *
 * The updater doesn't use AeronVfs for them. AeronVfs can't make a symbolic
 * link or let a file be run, the folders that it makes can't be opened by
 * other users on Linux and macOS, and deleting a folder through it also
 * deletes what a link in that folder points to.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Makes a folder and its missing parents. Returns true when the folder is
 * there at the end. */
bool AeronUpdateFiles_MakeFolder(const char* path);

/* Writes a file and waits until its bytes are on the drive. A file that is
 * already there is replaced. `executable` lets every user run the file on
 * Linux and macOS, and does nothing on Windows. */
bool AeronUpdateFiles_Write(const char* path, const uint8_t* data, size_t size, bool executable);

/* Reads a whole file of at most `max_size` bytes. The caller frees *data. */
bool AeronUpdateFiles_Read(const char* path, size_t max_size, uint8_t** data, size_t* size);

/* Makes a symbolic link at `path` that points to `target`. Windows has no
 * links in its packages, so there this returns false. */
bool AeronUpdateFiles_Link(const char* path, const char* target);

/* Renames a file. A file that is already at `to` is replaced. */
bool AeronUpdateFiles_Rename(const char* from, const char* to);

/* Returns true when something is at `path`: a file, a folder, or a link,
 * even a link that points to nothing. */
bool AeronUpdateFiles_Exists(const char* path);

/* Moves a file or a folder to `to`, on the same drive. It fails when
 * something is already at `to`.
 *
 * On Windows, a program such as an antivirus can hold a file open for a
 * moment, and the move then fails. So a move that Windows refuses for this
 * reason is tried again for up to 5 seconds. */
bool AeronUpdateFiles_Move(const char* from, const char* to);

/* Sets the modification time of `path` to now. It does nothing on Windows.
 * Only a macOS bundle needs it, so that the system reads the bundle's
 * Info.plist again. */
void AeronUpdateFiles_Touch(const char* path);

/* Returns the free space of the drive that `path` is on, in bytes. Returns
 * 0 when it can't tell. */
uint64_t AeronUpdateFiles_FreeSpace(const char* path);

/* Writes the path that `path` has when every link in it is followed. Two
 * paths of one file then give the same text. On Windows the result has the
 * letter case that the drive stores. `path` must exist. */
bool AeronUpdateFiles_RealPath(const char* path, char* out, size_t out_size);

/* Deletes a file, or a folder and all that it holds. A link is deleted, and
 * not what it points to. Returns true when nothing is left at `path`, also
 * when nothing was there. */
bool AeronUpdateFiles_RemoveTree(const char* path);

#endif /* AERON_UPDATE_FILES_H */
