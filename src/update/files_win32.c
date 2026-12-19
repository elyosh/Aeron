#include "files.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

/* Returns `path` as the UTF-16 text that the Windows functions take. The
 * caller frees it. */
static wchar_t* widen(const char* path) {
	const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
	wchar_t* wide = count > 0 ? malloc((size_t)count * sizeof *wide) : NULL;
	if (wide && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, count) != count) {
		free(wide);
		wide = NULL;
	}
	return wide;
}

/* Writes `wide` to `out` as UTF-8. */
static bool narrow(const wchar_t* wide, char* out, size_t out_size) {
	return out_size <= INT_MAX &&
		   WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)out_size, NULL, NULL) > 0;
}

static bool is_folder(const wchar_t* path) {
	const DWORD attributes = GetFileAttributesW(path);
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

/* Makes a folder and its missing parents. It writes to `path` while it
 * works, and leaves it as it was. */
static bool make_folder(wchar_t* path) {
	if (CreateDirectoryW(path, NULL))
		return true;
	if (GetLastError() != ERROR_PATH_NOT_FOUND)
		return is_folder(path);
	wchar_t* slash = NULL;
	for (wchar_t* c = path; *c != L'\0'; c++) {
		if (*c == L'/' || *c == L'\\')
			slash = c;
	}
	if (!slash || slash == path)
		return false;
	const wchar_t separator = *slash;
	*slash = L'\0';
	const bool has_parent = make_folder(path);
	*slash = separator;
	return has_parent && (CreateDirectoryW(path, NULL) || is_folder(path));
}

bool AeronUpdateFiles_MakeFolder(const char* path) {
	wchar_t* wide = widen(path);
	const bool ok = wide && make_folder(wide);
	free(wide);
	return ok;
}

bool AeronUpdateFiles_Write(const char* path, const uint8_t* data, size_t size, bool executable) {
	(void)executable;
	wchar_t* wide = widen(path);
	if (!wide)
		return false;
	const HANDLE file = CreateFileW(wide, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	free(wide);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	bool ok = true;
	size_t written = 0;
	while (ok && written < size) {
		/* WriteFile takes a 32-bit size. */
		const DWORD chunk = size - written > 0x40000000u ? 0x40000000u : (DWORD)(size - written);
		DWORD count = 0;
		ok = WriteFile(file, data + written, chunk, &count, NULL) && count > 0;
		written += count;
	}
	ok = ok && FlushFileBuffers(file);
	return CloseHandle(file) && ok;
}

bool AeronUpdateFiles_Read(const char* path, size_t max_size, uint8_t** data, size_t* size) {
	*data = NULL;
	*size = 0;
	wchar_t* wide = widen(path);
	if (!wide)
		return false;
	const HANDLE file =
		CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	free(wide);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER file_size;
	bool ok = GetFileSizeEx(file, &file_size) && file_size.QuadPart >= 0 &&
			  (uint64_t)file_size.QuadPart <= max_size && file_size.QuadPart <= 0x7FFFFFFF;
	uint8_t* bytes = ok ? malloc((size_t)file_size.QuadPart + 1) : NULL;
	DWORD count = 0;
	ok = bytes && ReadFile(file, bytes, (DWORD)file_size.QuadPart, &count, NULL) &&
		 count == (DWORD)file_size.QuadPart;
	CloseHandle(file);
	if (!ok) {
		free(bytes);
		return false;
	}
	*data = bytes;
	*size = count;
	return true;
}

bool AeronUpdateFiles_Link(const char* path, const char* target) {
	(void)path;
	(void)target;
	return false;
}

bool AeronUpdateFiles_Rename(const char* from, const char* to) {
	wchar_t* wide_from = widen(from);
	wchar_t* wide_to = widen(to);
	const bool ok = wide_from && wide_to &&
					MoveFileExW(wide_from, wide_to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
	free(wide_from);
	free(wide_to);
	return ok;
}

bool AeronUpdateFiles_Exists(const char* path) {
	wchar_t* wide = widen(path);
	const bool ok = wide && GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES;
	free(wide);
	return ok;
}

bool AeronUpdateFiles_Move(const char* from, const char* to) {
	wchar_t* wide_from = widen(from);
	wchar_t* wide_to = widen(to);
	bool ok = false;
	for (int attempt = 0; wide_from && wide_to && !ok && attempt < 50; attempt++) {
		if (attempt > 0)
			Sleep(100);
		ok = MoveFileExW(wide_from, wide_to, MOVEFILE_WRITE_THROUGH) != 0;
		/* Windows gives these errors while another program has the file,
		   or a file of the folder, open. */
		const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
		if (!ok && error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION &&
			error != ERROR_LOCK_VIOLATION)
			break;
	}
	free(wide_from);
	free(wide_to);
	return ok;
}

void AeronUpdateFiles_Touch(const char* path) { (void)path; }

uint64_t AeronUpdateFiles_FreeSpace(const char* path) {
	wchar_t* wide = widen(path);
	ULARGE_INTEGER available;
	const bool ok = wide && GetDiskFreeSpaceExW(wide, &available, NULL, NULL);
	free(wide);
	return ok ? available.QuadPart : 0;
}

bool AeronUpdateFiles_RealPath(const char* path, char* out, size_t out_size) {
	wchar_t real[4096];
	wchar_t* wide = widen(path);
	if (!wide)
		return false;
	/* FILE_FLAG_BACKUP_SEMANTICS lets CreateFileW open a folder. */
	const HANDLE file = CreateFileW(wide, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
									OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	free(wide);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	const DWORD length = GetFinalPathNameByHandleW(file, real, 4096, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
	CloseHandle(file);
	if (length == 0 || length >= 4096)
		return false;
	/* The path comes as "\\?\C:\folder", or "\\?\UNC\server\folder" for
	   a network drive. The other functions here join paths with '/', which
	   Windows doesn't accept after "\\?\", so the prefix is removed. */
	const wchar_t* start = real;
	if (wcsncmp(real, L"\\\\?\\UNC\\", 8) == 0) {
		real[6] = L'\\';
		start = real + 6;
	} else if (wcsncmp(real, L"\\\\?\\", 4) == 0) {
		start = real + 4;
	}
	return narrow(start, out, out_size);
}

static bool remove_tree(const wchar_t* path) {
	const DWORD attributes = GetFileAttributesW(path);
	if (attributes == INVALID_FILE_ATTRIBUTES) {
		const DWORD error = GetLastError();
		return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
	}
	/* Windows refuses to delete a read-only file. */
	if (attributes & FILE_ATTRIBUTE_READONLY)
		SetFileAttributesW(path, attributes & ~(DWORD)FILE_ATTRIBUTE_READONLY);
	if (!(attributes & FILE_ATTRIBUTE_DIRECTORY))
		return DeleteFileW(path) != 0;
	/* A junction or a link to a folder is deleted without looking inside,
	   so that what it points to stays. */
	if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
		return RemoveDirectoryW(path) != 0;

	const size_t length = wcslen(path);
	wchar_t* child = malloc((length + MAX_PATH + 2) * sizeof *child);
	if (!child)
		return false;
	memcpy(child, path, length * sizeof *child);
	memcpy(child + length, L"/*", 3 * sizeof *child);
	WIN32_FIND_DATAW found;
	const HANDLE search = FindFirstFileW(child, &found);
	bool ok = search != INVALID_HANDLE_VALUE;
	while (ok) {
		if (wcscmp(found.cFileName, L".") != 0 && wcscmp(found.cFileName, L"..") != 0) {
			/* cFileName has at most MAX_PATH characters, with its terminator. */
			wcscpy(child + length + 1, found.cFileName);
			ok = remove_tree(child);
		}
		if (ok && !FindNextFileW(search, &found))
			break;
	}
	if (search != INVALID_HANDLE_VALUE)
		FindClose(search);
	free(child);
	return ok && RemoveDirectoryW(path) != 0;
}

bool AeronUpdateFiles_RemoveTree(const char* path) {
	wchar_t* wide = widen(path);
	const bool ok = wide && remove_tree(wide);
	free(wide);
	return ok;
}
