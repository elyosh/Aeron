/* Asks the system headers for the functions that give the system's
 * version, which a strict C compiler otherwise hides. */
#define _DEFAULT_SOURCE
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "status.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#elif defined(__GLIBC__)
#include <gnu/libc-version.h>
#endif

#include "files.h"
#include "names.h"
#include "verify.h"

static char* last_separator(char* path) {
	char* last = strrchr(path, '/');
#ifdef _WIN32
	char* backslash = strrchr(path, '\\');
	if (backslash && (!last || backslash > last))
		last = backslash;
#endif
	return last;
}

/* Writes the four strings one after the other. Returns false when they
 * don't fit. */
static bool format(char* out, size_t out_size, const char* a, const char* b, const char* c, const char* d) {
	const int length = snprintf(out, out_size, "%s%s%s%s", a, b, c, d);
	return length > 0 && (size_t)length < out_size;
}

bool AeronUpdateStatus_Locate(const char* program_path, AeronUpdateInstall* out) {
	char folder[sizeof out->folder];
	memset(out, 0, sizeof *out);
	if (!AeronUpdateFiles_RealPath(program_path, folder, sizeof folder))
		return false;
	char* name = last_separator(folder);
	if (!name || name == folder)
		return false;
	*name++ = '\0';
#ifdef __APPLE__
	static const char inside[] = "/Contents/MacOS";
	const size_t length = strlen(folder);
	if (length <= sizeof inside - 1 || strcmp(folder + length - (sizeof inside - 1), inside) != 0)
		return false;
	folder[length - (sizeof inside - 1)] = '\0';
	char* bundle = last_separator(folder);
	const size_t bundle_length = bundle ? strlen(bundle + 1) : 0;
	if (!bundle || bundle == folder || bundle_length <= 4 ||
		strcmp(bundle + 1 + bundle_length - 4, ".app") != 0)
		return false;
	*bundle++ = '\0';
	if (!format(out->bundle, sizeof out->bundle, bundle, "", "", "") ||
		!format(out->program, sizeof out->program, bundle, "/Contents/MacOS/", name, ""))
		return false;
	/* The staging folder of "Game.app" is ".Game-update". */
	bundle[bundle_length - 4] = '\0';
	return format(out->folder, sizeof out->folder, folder, "", "", "") &&
		   format(out->staging, sizeof out->staging, folder, "/.", bundle, "-update");
#else
	return format(out->program, sizeof out->program, name, "", "", "") &&
		   format(out->folder, sizeof out->folder, folder, "", "", "") &&
		   format(out->staging, sizeof out->staging, folder, "/.update", "", "");
#endif
}

/* Makes a file in `folder` and deletes it. */
static bool can_write(const char* folder) {
	char path[sizeof((AeronUpdateInstall*)0)->staging + 32];
	if (!format(path, sizeof path, folder, "/.update-write-test", "", "") ||
		!AeronUpdateFiles_Write(path, NULL, 0, false))
		return false;
	AeronUpdateFiles_RemoveTree(path);
	return true;
}

AeronUpdateInstallStatus AeronUpdateStatus_Install(const AeronUpdateInstall* install) {
	char path[sizeof install->staging + 32];
#ifdef __APPLE__
	/* A program that runs from a disk image is on a drive that can't be
	   written. macOS runs a program that was just downloaded, and wasn't
	   moved yet, from a temporary copy in a folder named AppTranslocation. */
	struct statvfs drive;
	if (strstr(install->folder, "/AppTranslocation/") ||
		(statvfs(install->folder, &drive) == 0 && (drive.f_flag & ST_RDONLY)))
		return AERON_UPDATE_INSTALL_NOT_MOVED;
#endif
	/* Without package-files.txt, the updater doesn't know which files of
	   the folder are the game's. */
	if (install->bundle[0] == '\0' &&
		(!format(path, sizeof path, install->folder, "/", AERON_UPDATE_NAMES_FILE, "") ||
		 !AeronUpdateFiles_Exists(path)))
		return AERON_UPDATE_INSTALL_NO_UPDATER;
	/* The swap renames entries of the install folder and of the staging
	   folder, so the game must be able to write in both. */
	return can_write(install->folder) && AeronUpdateFiles_MakeFolder(install->staging) &&
				   can_write(install->staging)
			   ? AERON_UPDATE_INSTALL_OK
			   : AERON_UPDATE_INSTALL_CANT_WRITE;
}

bool AeronUpdateStatus_SystemVersion(char* out, size_t out_size) {
#if defined(_WIN32)
	/* GetVersionEx gives the version of Windows 8 to a program that doesn't
	   declare a newer one. RtlGetVersion gives the real version. */
	typedef LONG(WINAPI * VersionFunction)(OSVERSIONINFOW*);
	const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	const FARPROC function = ntdll ? GetProcAddress(ntdll, "RtlGetVersion") : NULL;
	VersionFunction get_version;
	OSVERSIONINFOW version;
	memset(&version, 0, sizeof version);
	version.dwOSVersionInfoSize = sizeof version;
	if (!function)
		return false;
	memcpy(&get_version, &function, sizeof get_version);
	if (get_version(&version) != 0)
		return false;
	const int length = snprintf(out, out_size, "%lu.%lu.%lu", (unsigned long)version.dwMajorVersion,
								(unsigned long)version.dwMinorVersion, (unsigned long)version.dwBuildNumber);
	return length > 0 && (size_t)length < out_size;
#elif defined(__APPLE__)
	size_t size = out_size;
	return sysctlbyname("kern.osproductversion", out, &size, NULL, 0) == 0 && size > 1;
#elif defined(__GLIBC__)
	return format(out, out_size, gnu_get_libc_version(), "", "", "");
#else
	(void)out;
	(void)out_size;
	return false;
#endif
}

/* Compares two versions that are numbers with dots between them, such as
 * "10.0.19045". A part that is missing counts as 0. Returns a negative
 * number when `a` is older than `b`. */
static int compare_versions(const char* a, const char* b) {
	while (*a != '\0' || *b != '\0') {
		char* a_end = (char*)a;
		char* b_end = (char*)b;
		const unsigned long a_part = strtoul(a, &a_end, 10);
		const unsigned long b_part = strtoul(b, &b_end, 10);
		if (a_part != b_part)
			return a_part < b_part ? -1 : 1;
		/* Text that isn't a number ends the comparison. */
		if ((a_end == a && *a != '\0') || (b_end == b && *b != '\0'))
			return 0;
		a = *a_end == '.' ? a_end + 1 : a_end;
		b = *b_end == '.' ? b_end + 1 : b_end;
	}
	return 0;
}

AeronUpdateInstallStatus AeronUpdateStatus_Package(const AeronUpdatePackage* package) {
	char system[64];
	if (package->updater > AERON_UPDATE_UPDATER_VERSION)
		return AERON_UPDATE_INSTALL_UPDATER_TOO_OLD;
	/* A system that doesn't tell its version isn't refused. */
	if (package->min_os[0] != '\0' && AeronUpdateStatus_SystemVersion(system, sizeof system) &&
		compare_versions(system, package->min_os) < 0)
		return AERON_UPDATE_INSTALL_SYSTEM_TOO_OLD;
	return AERON_UPDATE_INSTALL_OK;
}

bool AeronUpdateStatus_LockPath(const char* user_folder, const AeronUpdateInstall* install, const char* kind,
								char* out, size_t out_size) {
	uint8_t hash[AERON_UPDATE_SHA512_SIZE];
	char folder[sizeof install->staging];
	/* Windows and macOS ignore the case of the letters in a path, so the
	   hash ignores it too. */
	for (size_t i = 0; i < sizeof folder; i++) {
		const char c = install->staging[i];
		folder[i] = c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
	}
	AeronUpdateVerify_Sha512((const uint8_t*)folder, strlen(folder), hash);
	const int length = snprintf(out, out_size, "%s/update/%02x%02x%02x%02x%02x%02x%02x%02x.%s", user_folder,
								hash[0], hash[1], hash[2], hash[3], hash[4], hash[5], hash[6], hash[7], kind);
	return length > 0 && (size_t)length < out_size;
}
