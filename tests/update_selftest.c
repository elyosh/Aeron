/*
 * Tests a whole update on the real system: a program that runs replaces
 * its own files, with a library that it has loaded, and starts again as
 * the new build from the same path. The unit test can't show this, and it
 * is what differs most between Windows, Linux and macOS.
 *
 * Built with AERON_ENABLE_UPDATE as aeron_update_selftest. Run it with no
 * argument, beside the library that is built with it. It exits with a
 * non-zero status when the update fails.
 *
 * 1. It makes a folder update_selftest.tmp beside itself, with:
 *    - install/: build 1, which is a copy of this program and its library.
 *      On macOS the copy is in a bundle, and it is started with `open`;
 *    - feed/: a signed feed and the update package of build 2. The package
 *      has the same program, and a symbolic link on Linux and macOS.
 * 2. It starts build 1 and waits for result.txt.
 * 3. Build 1 reads the feed, stages build 2, installs it as a game does
 *    when it quits, and starts the program again from the path it had.
 * 4. Build 2 checks that it runs from that path, that the old files are in
 *    previous/, and writes the result.
 *
 * A build knows its number from the file build.txt beside it.
 */

/* Asks the system headers for the POSIX functions, which a strict C
 * compiler otherwise hides. */
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zstd.h>

#include "feed.h"
#include "files.h"
#include "lock.h"
#include "monocypher-ed25519.h"
#include "stage.h"
#include "state.h"
#include "status.h"
#include "swap.h"
#include "verify.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

/* shellapi.h only compiles after windows.h. */
#include <shellapi.h>
#else
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#define PATH_SIZE 4096
#define MAX_FILE_SIZE (64u << 20)

#if defined(__APPLE__)
#define BUNDLE "Selftest.app"
#define PROGRAM_FOLDER BUNDLE "/Contents/MacOS/"
#define PROGRAM "selftest"
#elif defined(_WIN32)
#define PROGRAM_FOLDER ""
#define PROGRAM "selftest.exe"
#else
#define PROGRAM_FOLDER ""
#define PROGRAM "selftest"
#endif

static char g_work[PATH_SIZE];

static const char* join(char out[PATH_SIZE], const char* folder, const char* name) {
	snprintf(out, PATH_SIZE, "%s/%s", folder, name);
	return out;
}

/* Writes a line to log.txt in the work folder. A build that `open` starts
 * has no terminal, so the first program prints this file at the end. */
static void note(const char* format, ...) {
	char path[PATH_SIZE];
	va_list args;
	FILE* file = fopen(join(path, g_work, "log.txt"), "a");
	if (!file)
		return;
	va_start(args, format);
	vfprintf(file, format, args);
	va_end(args);
	fputc('\n', file);
	fclose(file);
}

/* Writes the folder that `path` is in. */
static void parent(char out[PATH_SIZE], const char* path) {
	size_t length = strlen(path);
	while (length > 0 && path[length - 1] != '/' && path[length - 1] != '\\')
		length--;
	snprintf(out, PATH_SIZE, "%.*s", length > 0 ? (int)length - 1 : 0, path);
}

static bool write_file(const char* path, const void* data, size_t size, bool executable) {
	char folder[PATH_SIZE];
	parent(folder, path);
	return AeronUpdateFiles_MakeFolder(folder) && AeronUpdateFiles_Write(path, data, size, executable);
}

/* Reads a small text file. Returns "" when it is missing. */
static const char* read_text(const char* path, char out[PATH_SIZE]) {
	uint8_t* data = NULL;
	size_t size = 0;
	out[0] = '\0';
	if (AeronUpdateFiles_Read(path, PATH_SIZE - 1, &data, &size)) {
		memcpy(out, data, size);
		out[size] = '\0';
	}
	free(data);
	return out;
}

/* ---- What each system does in its own way ---- */

/* Writes the full path of the program that runs. */
static bool program_path(char out[PATH_SIZE]) {
#if defined(_WIN32)
	wchar_t wide[PATH_SIZE];
	const DWORD length = GetModuleFileNameW(NULL, wide, PATH_SIZE);
	return length > 0 && length < PATH_SIZE &&
		   WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, PATH_SIZE, NULL, NULL) > 0;
#elif defined(__APPLE__)
	uint32_t size = PATH_SIZE;
	return _NSGetExecutablePath(out, &size) == 0;
#else
	const ssize_t length = readlink("/proc/self/exe", out, PATH_SIZE - 1);
	if (length <= 0)
		return false;
	out[length] = '\0';
	return true;
#endif
}

/* Starts the program of the install with "--installed <work folder>", and
 * doesn't wait for it. */
static bool start_install(const AeronUpdateInstall* install) {
	char program[PATH_SIZE];
	join(program, install->folder, install->program);
#if defined(_WIN32)
	wchar_t command[3 * PATH_SIZE];
	wchar_t wide_program[PATH_SIZE], wide_work[PATH_SIZE];
	STARTUPINFOW startup;
	PROCESS_INFORMATION process;
	memset(&startup, 0, sizeof startup);
	startup.cb = sizeof startup;
	MultiByteToWideChar(CP_UTF8, 0, program, -1, wide_program, PATH_SIZE);
	MultiByteToWideChar(CP_UTF8, 0, g_work, -1, wide_work, PATH_SIZE);
	_snwprintf(command, 3 * PATH_SIZE, L"\"%ls\" --installed \"%ls\"", wide_program, wide_work);
	if (!CreateProcessW(wide_program, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process))
		return false;
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return true;
#else
	const pid_t child = fork();
	if (child != 0)
		return child > 0;
#ifdef __APPLE__
	/* A game on macOS starts again with `open`, so the self-test does the
	   same. -n starts a new copy while this one still runs. */
	char bundle[PATH_SIZE];
	join(bundle, install->folder, install->bundle);
	execl("/usr/bin/open", "open", "-n", bundle, "--args", "--installed", g_work, (char*)NULL);
#else
	execl(program, program, "--installed", g_work, (char*)NULL);
#endif
	_exit(127);
#endif
}

/* Loads the library that is beside the program and calls it. The library
 * stays loaded. */
static bool load_library(const char* folder) {
	char path[PATH_SIZE];
	join(path, folder, SELFTEST_LIBRARY);
#ifdef _WIN32
	wchar_t wide[PATH_SIZE];
	MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, PATH_SIZE);
	const HMODULE library = LoadLibraryW(wide);
	const FARPROC symbol = library ? GetProcAddress(library, "aeron_update_selftest_value") : NULL;
#else
	void* library = dlopen(path, RTLD_NOW);
	void* symbol = library ? dlsym(library, "aeron_update_selftest_value") : NULL;
#endif
	int (*value)(void) = NULL;
	if (!symbol)
		return false;
	memcpy(&value, &symbol, sizeof value);
	return value() == 42;
}

static void sleep_ms(int ms) {
#ifdef _WIN32
	Sleep((DWORD)ms);
#else
	const struct timespec time = { ms / 1000, (long)(ms % 1000) * 1000000 };
	nanosleep(&time, NULL);
#endif
}

/* ---- The install and the update package ---- */

typedef struct Buffer {
	uint8_t* data;
	size_t size;
} Buffer;

static void append(Buffer* buffer, const void* data, size_t size) {
	if (size == 0)
		return;
	buffer->data = realloc(buffer->data, buffer->size + size);
	if (!buffer->data)
		exit(EXIT_FAILURE);
	memcpy(buffer->data + buffer->size, data, size);
	buffer->size += size;
}

/* Adds one entry to a ustar archive. `link` is the target of a symbolic
 * link, or NULL for a file. */
static void tar_add(Buffer* tar, const char* path, const void* data, size_t size, bool executable,
					const char* link) {
	static const uint8_t zeros[512];
	uint8_t header[512] = { 0 };
	unsigned sum = 0;
	snprintf((char*)header, 100, "%s", path);
	snprintf((char*)header + 100, 8, "%07o", executable ? 0755u : 0644u);
	snprintf((char*)header + 108, 8, "%07o", 0u);
	snprintf((char*)header + 116, 8, "%07o", 0u);
	snprintf((char*)header + 124, 12, "%011lo", (unsigned long)size);
	snprintf((char*)header + 136, 12, "%011o", 0u);
	memset(header + 148, ' ', 8);
	header[156] = link ? '2' : '0';
	if (link)
		snprintf((char*)header + 157, 100, "%s", link);
	memcpy(header + 257,
		   "ustar\0"
		   "00",
		   8);
	for (int i = 0; i < 512; i++)
		sum += header[i];
	snprintf((char*)header + 148, 8, "%06o", sum);
	append(tar, header, sizeof header);
	append(tar, data, size);
	append(tar, zeros, (512 - size % 512) % 512);
}

/* Makes build number `build`, as an install in `folder` when it is given,
 * and as an archive when `tar` is given. */
static bool make_build(int build, const Buffer* program, const Buffer* library, const char* folder,
					   Buffer* tar) {
	static const uint8_t zeros[1024];
	static const char plist[] =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>\n"
		"<key>CFBundleExecutable</key><string>" PROGRAM "</string>\n"
		"<key>CFBundleIdentifier</key><string>org.totallyopen.aeron.update-selftest</string>\n"
		"<key>CFBundlePackageType</key><string>APPL</string>\n</dict></plist>\n";
	/* The swap moves the names in this order, and the program is last. */
	static const char names[] = "build.txt\nlink\n" SELFTEST_LIBRARY "\n" PROGRAM "\n";
	const char number[2] = { (char)('0' + build), '\0' };

	const struct {
		const char* path;
		const void* data;
		size_t size;
		bool executable;
		const char* link;
		bool is_used;
	} files[] = {
		{ PROGRAM_FOLDER "build.txt", number, 1, false, NULL, true },
		{ PROGRAM_FOLDER SELFTEST_LIBRARY, library->data, library->size, true, NULL, true },
		{ PROGRAM_FOLDER PROGRAM, program->data, program->size, true, NULL, true },
#if defined(__APPLE__)
		{ BUNDLE "/Contents/Info.plist", plist, sizeof plist - 1, false, NULL, true },
		{ PROGRAM_FOLDER "link", NULL, 0, false, "build.txt", true },
#elif defined(_WIN32)
		{ "package-files.txt", names, sizeof names - 1, false, NULL, true },
		{ "link", number, 1, false, NULL, true },
#else
		{ "package-files.txt", names, sizeof names - 1, false, NULL, true },
		{ "link", NULL, 0, false, "build.txt", true },
#endif
	};
	(void)plist;
	(void)names;
	for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
		char path[PATH_SIZE];
		if (tar) {
			tar_add(tar, files[i].path, files[i].data, files[i].size, files[i].executable, files[i].link);
			continue;
		}
		join(path, folder, files[i].path);
		if (files[i].link ? !AeronUpdateFiles_Link(path, files[i].link)
						  : !write_file(path, files[i].data, files[i].size, files[i].executable))
			return false;
	}
	if (tar)
		append(tar, zeros, sizeof zeros);
	return true;
}

/* The feed is signed with a key that is made from this seed. */
static void test_key(uint8_t secret[64], uint8_t public_key[AERON_UPDATE_KEY_SIZE]) {
	uint8_t seed[32];
	memset(seed, 0x5E, sizeof seed);
	crypto_ed25519_key_pair(secret, public_key, seed);
}

/* Writes the package of build 2 and its signed feed into feed/. */
static bool make_feed(const Buffer* tar) {
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char path[PATH_SIZE], feed[89 + 1024], hex[2 * AERON_UPDATE_SHA512_SIZE + 1];
	uint8_t hash[AERON_UPDATE_SHA512_SIZE], secret[64], public_key[AERON_UPDATE_KEY_SIZE];
	uint8_t signature[AERON_UPDATE_SIGNATURE_SIZE + 2] = { 0 };
	char* text = feed + 89;

	const size_t bound = ZSTD_compressBound(tar->size);
	uint8_t* package = malloc(bound);
	const size_t size = package ? ZSTD_compress(package, bound, tar->data, tar->size, 3) : 0;
	if (!package || ZSTD_isError(size))
		return false;
	AeronUpdateVerify_Sha512(package, size, hash);
	for (size_t i = 0; i < sizeof hash; i++)
		snprintf(hex + 2 * i, 3, "%02x", hash[i]);
	const bool is_written = write_file(join(path, g_work, "feed/package.tar.zst"), package, size, false);
	free(package);

	snprintf(text, 1024,
			 "{\"format\": 1, \"channel\": \"development\", \"build\": 2, \"version\": \"selftest-2\","
			 " \"packages\": {\"%s\": {\"url\": \"https://selftest.invalid/package.tar.zst\","
			 " \"size\": %lu, \"unpacked_size\": %lu, \"updater\": 1, \"sha512\": \"%s\"}}}",
			 AeronUpdate_Platform(), (unsigned long)size, (unsigned long)tar->size, hex);
	test_key(secret, public_key);
	crypto_ed25519_sign(signature, secret, (const uint8_t*)text, strlen(text));
	/* The first line of a feed is the signature in base64. Its last group
	   has one byte, so it ends with "==". */
	for (int i = 0; i < 22; i++) {
		const uint8_t* in = signature + i * 3;
		char* out = feed + i * 4;
		out[0] = alphabet[in[0] >> 2];
		out[1] = alphabet[(in[0] & 0x03) << 4 | in[1] >> 4];
		out[2] = alphabet[(in[1] & 0x0F) << 2 | in[2] >> 6];
		out[3] = alphabet[in[2] & 0x3F];
	}
	feed[86] = '=';
	feed[87] = '=';
	feed[88] = '\n';
	return is_written && write_file(join(path, g_work, "feed/development"), feed, 89 + strlen(text), false);
}

/* Gives the file of feed/ that has the name at the end of `url`, as a
 * download would. */
static AeronHttpResult fetch_file(void* user, const char* url, size_t max_size, AeronHttpProgress progress,
								  void* progress_user, uint8_t** out, size_t* out_size, char* error,
								  size_t error_size) {
	char name[PATH_SIZE], path[PATH_SIZE];
	(void)user;
	(void)progress;
	(void)progress_user;
	(void)error;
	(void)error_size;
	snprintf(name, sizeof name, "feed/%s", strrchr(url, '/') + 1);
	return AeronUpdateFiles_Read(join(path, g_work, name), max_size, out, out_size) ? AERON_HTTP_OK
																					: AERON_HTTP_NOT_FOUND;
}

/* ---- The first program ---- */

static int run_first(const char* program) {
	char folder[PATH_SIZE], path[PATH_SIZE], text[PATH_SIZE];
	Buffer self = { 0 }, library = { 0 }, tar = { 0 };
	AeronUpdateInstall install;

	if (AeronUpdate_Platform()[0] == '\0') {
		printf("skipped: the updater has no packages for this platform\n");
		return EXIT_SUCCESS;
	}
	parent(folder, program);
	join(g_work, folder, "update_selftest.tmp");
	if (!AeronUpdateFiles_RemoveTree(g_work) || !AeronUpdateFiles_MakeFolder(g_work) ||
		!AeronUpdateFiles_Read(program, MAX_FILE_SIZE, &self.data, &self.size) ||
		!AeronUpdateFiles_Read(join(path, folder, SELFTEST_LIBRARY), MAX_FILE_SIZE, &library.data,
							   &library.size)) {
		printf("FAILED: can't make %s, or can't read the program and " SELFTEST_LIBRARY " beside it\n",
			   g_work);
		return EXIT_FAILURE;
	}
	const bool is_started =
		make_build(1, &self, &library, join(path, g_work, "install"), NULL) &&
		make_build(2, &self, &library, NULL, &tar) && make_feed(&tar) &&
		AeronUpdateStatus_Locate(join(path, g_work, "install/" PROGRAM_FOLDER PROGRAM), &install) &&
		start_install(&install);
	free(self.data);
	free(library.data);
	free(tar.data);
	if (!is_started) {
		printf("FAILED: can't make or start the install in %s\n", g_work);
		return EXIT_FAILURE;
	}

	join(path, g_work, "result.txt");
	for (int waited = 0; waited < 60000 && !AeronUpdateFiles_Exists(path); waited += 100)
		sleep_ms(100);
	/* The file is written in one step, but Windows may still hold it. */
	sleep_ms(200);
	const bool ok = strcmp(read_text(path, text), "ok") == 0;
	FILE* log = fopen(join(path, g_work, "log.txt"), "r");
	while (log && fgets(text, sizeof text, log))
		fputs(text, stdout);
	if (log)
		fclose(log);
	printf("%s\n", ok ? "ok: build 1 updated itself to build 2" : "FAILED: see the lines above");
	if (ok)
		AeronUpdateFiles_RemoveTree(g_work);
	return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* ---- An installed build ---- */

/* Notes a check, and returns whether it passed. */
static bool expect(bool ok, const char* what) {
	note("%s %s", ok ? "ok" : "FAILED", what);
	return ok;
}

/* Does what build 1 does: it stages build 2, installs it, and starts the
 * program again. */
static bool update_from_1(const AeronUpdateInstall* install, const AeronUpdateSwap* swap,
						  AeronUpdateLock* run_lock, const char* program) {
	char path[PATH_SIZE], error[256] = "";
	uint8_t secret[64], public_key[AERON_UPDATE_KEY_SIZE];
	uint8_t* feed = NULL;
	size_t feed_size = 0;
	AeronUpdateInfo info;
	AeronUpdateState state;

	test_key(secret, public_key);
	const AeronUpdateChannel channel = { "development", (const uint8_t (*)[AERON_UPDATE_KEY_SIZE])public_key,
										 1 };
	const AeronUpdateStage stage = { install->staging, install->bundle[0] ? install->bundle : NULL,
									 install->program, fetch_file, NULL };

	write_file(join(path, g_work, "program-path.txt"), program, strlen(program), false);
	bool ok = AeronUpdateFiles_Read(join(path, g_work, "feed/development"), AERON_UPDATE_FEED_MAX_SIZE, &feed,
									&feed_size) &&
			  AeronUpdateFeed_Read(feed, feed_size, &channel, AeronUpdate_Platform(), &info, error,
								   sizeof error) == AERON_UPDATE_OK;
	free(feed);
	if (!expect(ok && AeronUpdateFeed_IsNewer(&info, 1), "build 1 reads the feed, which offers build 2") ||
		!expect(AeronUpdateStatus_Package(&info.package) == AERON_UPDATE_INSTALL_OK,
				"this computer can install the package"))
		return false;

	AeronUpdateLock* stage_lock =
		AeronUpdateStatus_LockPath(join(path, g_work, "user"), install, "stage", error, sizeof error)
			? AeronUpdateLock_Open(error)
			: NULL;
	ok = stage_lock && AeronUpdateLock_Take(stage_lock, true) &&
		 AeronUpdateStage_Run(&stage, &info, NULL, error, sizeof error) == AERON_UPDATE_OK;
	AeronUpdateLock_Close(stage_lock);
	if (!expect(ok, "build 1 stages build 2")) {
		note("   %s", error);
		return false;
	}

	/* A game installs the staged build when it quits, if no other copy of
	   it runs. */
	ok = AeronUpdateLock_Take(run_lock, true) &&
		 AeronUpdateSwap_Run(swap, error, sizeof error) == AERON_UPDATE_SWAP_INSTALLED;
	AeronUpdateLock_Release(run_lock);
	AeronUpdateState_Read(install->staging, &state);
	if (!expect(ok && state.kind == AERON_UPDATE_STATE_APPLIED,
				"build 1 moves its own program and its loaded library away, and puts build 2 in place")) {
		note("   %s", error);
		return false;
	}
	return expect(start_install(install), "build 1 starts the program again");
}

/* Does what build 2 does: it checks that the update worked. */
static bool check_from_2(const AeronUpdateInstall* install, const char* program, const char* folder) {
	char path[PATH_SIZE], previous[PATH_SIZE], text[PATH_SIZE];
	AeronUpdateState state;
	AeronUpdateState_Read(install->staging, &state);
	bool ok = expect(state.kind == AERON_UPDATE_STATE_APPLIED && state.staged.number == 2 &&
						 state.has_previous && state.previous.number == 1,
					 "the state says that build 2 replaced build 1");
	ok = expect(strcmp(read_text(join(path, g_work, "program-path.txt"), text), program) == 0,
				"build 2 runs from the path that build 1 had") &&
		 ok;
	ok = expect(strcmp(read_text(join(path, folder, "link"), text), "2") == 0,
				"the symbolic link of the package is installed, where the system has links") &&
		 ok;
	join(previous, install->staging, "previous");
	ok = expect(strcmp(read_text(join(path, previous, PROGRAM_FOLDER "build.txt"), text), "1") == 0 &&
					AeronUpdateFiles_Exists(join(path, previous, PROGRAM_FOLDER PROGRAM)) &&
					AeronUpdateFiles_Exists(join(path, previous, PROGRAM_FOLDER SELFTEST_LIBRARY)),
				"previous/ holds the files of build 1") &&
		 ok;
	ok =
		expect(AeronUpdateSwap_CountStart(install->staging) == 1, "this is the first start of build 2") && ok;
	AeronUpdateSwap_Confirm(install->staging);
	AeronUpdateState_Read(install->staging, &state);
	return expect(state.kind == AERON_UPDATE_STATE_NONE && state.has_previous,
				  "build 2 confirms, and the player can still go back to build 1") &&
		   ok;
}

static int run_installed(const char* program) {
	char folder[PATH_SIZE], path[PATH_SIZE], text[PATH_SIZE];
	AeronUpdateInstall install;
	AeronUpdateBuild installed;
	bool ok = false, moved = false;

	parent(folder, program);
	const int build = atoi(read_text(join(path, folder, "build.txt"), text));
	note("build %d runs from %s", build, program);
	memset(&installed, 0, sizeof installed);
	snprintf(installed.channel, sizeof installed.channel, "development");
	snprintf(installed.version, sizeof installed.version, "selftest-%d", build);
	installed.number = build;

	if (expect(AeronUpdateStatus_Locate(program, &install), "the program finds its install") &&
		expect(load_library(folder), "the program loads the library that is beside it") &&
		expect(AeronUpdateStatus_Install(&install) == AERON_UPDATE_INSTALL_OK,
			   "the program can replace its own files")) {
		const AeronUpdateSwap swap = {
			install.folder, install.staging, install.bundle[0] ? install.bundle : NULL, &installed, NULL, NULL
		};
		/* Every copy of a game holds this lock while it runs. */
		AeronUpdateLock* run_lock =
			AeronUpdateStatus_LockPath(join(path, g_work, "user"), &install, "run", text, sizeof text)
				? AeronUpdateLock_Open(text)
				: NULL;
		ok = expect(run_lock && AeronUpdateLock_Take(run_lock, false), "the program takes the run lock") &&
			 expect(AeronUpdateSwap_Repair(&swap, &moved, NULL, 0) == AERON_UPDATE_SWAP_NOTHING,
					"no install had stopped halfway");
		if (ok && build == 1) {
			ok = update_from_1(&install, &swap, run_lock, program);
			AeronUpdateLock_Close(run_lock);
			/* Build 2 writes the result when all goes well. */
			if (ok)
				return EXIT_SUCCESS;
		} else if (ok) {
			ok = expect(build == 2, "the program that started is build 2") &&
				 check_from_2(&install, program, folder);
			AeronUpdateLock_Close(run_lock);
		}
	}
	write_file(join(path, g_work, "result.txt.tmp"), ok ? "ok" : "failed", ok ? 2 : 6, false);
	AeronUpdateFiles_Rename(path, join(text, g_work, "result.txt"));
	return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char** argv) {
	char program[PATH_SIZE], real[PATH_SIZE];
#ifdef _WIN32
	/* Windows gives main its arguments in the system's own encoding, which
	   can't write every path. This reads them again as UTF-8. */
	wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &argc);
	for (int i = 0; wide && i < argc && i < 3; i++) {
		static char arguments[3][PATH_SIZE];
		WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, arguments[i], PATH_SIZE, NULL, NULL);
		argv[i] = arguments[i];
	}
#endif
	if (!program_path(program) || !AeronUpdateFiles_RealPath(program, real, sizeof real)) {
		printf("FAILED: can't find the path of the program\n");
		return EXIT_FAILURE;
	}
	if (argc == 3 && strcmp(argv[1], "--installed") == 0) {
		snprintf(g_work, sizeof g_work, "%s", argv[2]);
		return run_installed(real);
	}
	return run_first(real);
}
