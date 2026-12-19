/*
 * Tests the parts of the updater that nobody sees work by using it.
 *
 * - What the feed reader must refuse (src/update/feed.h): a feed that the
 *   channel's keys didn't sign, another channel's feed, a feed in a newer
 *   format, and a build that isn't newer.
 * - What the swap does when it fails or is stopped (src/update/swap.h): it
 *   undoes its moves, and the next start finishes or undoes a swap that
 *   was stopped at any point.
 *
 * Built with AERON_ENABLE_UPDATE as aeron_update_test. It needs no network.
 * It makes the folder aeron_update_test.tmp where it is run, and deletes
 * it at the end. It prints each check and exits with a non-zero status
 * when a check fails.
 */

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "feed.h"
#include "files.h"
#include "monocypher-ed25519.h"
#include "state.h"
#include "swap.h"
#include "verify.h"

#include "update_test_feed.h"

#define LINUX "linux-x86_64"

static int g_failures;

static void check(int ok, const char* what) {
	printf("%s %s\n", ok ? "ok" : "FAILED", what);
	g_failures += !ok;
}

static int hex_digit(char c) { return c <= '9' ? c - '0' : c - 'a' + 10; }

/* Decodes lowercase hexadecimal text. Returns the number of bytes. */
static size_t unhex(const char* text, uint8_t* out) {
	const size_t size = strlen(text) / 2;
	for (size_t i = 0; i < size; i++)
		out[i] = (uint8_t)(hex_digit(text[i * 2]) << 4 | hex_digit(text[i * 2 + 1]));
	return size;
}

/* Checks one known value for each Monocypher function that the updater
 * calls. This shows that Monocypher works as it is built here. */
static void test_verify(void) {
	uint8_t hash[AERON_UPDATE_SHA512_SIZE], expected[AERON_UPDATE_SHA512_SIZE];
	uint8_t key[AERON_UPDATE_KEY_SIZE], signature[AERON_UPDATE_SIGNATURE_SIZE], message[2];

	/* This is the "abc" example of FIPS 180-4. */
	unhex("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
		  "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
		  expected);
	AeronUpdateVerify_Sha512((const uint8_t*)"abc", 3, hash);
	check(memcmp(hash, expected, sizeof hash) == 0, "the SHA-512 of \"abc\" is right");

	/* This is TEST 3 of RFC 8032, section 7.1. */
	unhex("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", key);
	unhex("6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
		  "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
		  signature);
	unhex("af82", message);
	check(AeronUpdateVerify_Signature(signature, key, message, sizeof message),
		  "the signature of RFC 8032's test 3 is accepted");
	message[0] ^= 0x01;
	check(!AeronUpdateVerify_Signature(signature, key, message, sizeof message),
		  "the signature is refused when the message is changed");
}

/* Reads the feed that OpenSSL signed (update_test_feed.h). CI signs the real
 * feeds with the same command. */
static void test_openssl_feed(void) {
	static uint8_t file[sizeof k_openssl_feed];
	const AeronUpdateChannel channel = { "development", &k_openssl_key, 1 };
	const size_t size = sizeof k_openssl_feed - 1;
	uint8_t hash[AERON_UPDATE_SHA512_SIZE];
	AeronUpdateInfo info;

	AeronUpdateResult result =
		AeronUpdateFeed_Read((const uint8_t*)k_openssl_feed, size, &channel, LINUX, &info, NULL, 0);
	check(result == AERON_UPDATE_OK && info.build == 1532 && strcmp(info.version, "70a22b3") == 0 &&
			  info.note_count == 2 &&
			  strcmp(info.notes[1], "Light the Death Star tunnel with baked interior light") == 0,
		  "a feed signed by OpenSSL is accepted, and its build is read");

	/* The script gives each package the hash of its platform's name. */
	AeronUpdateVerify_Sha512((const uint8_t*)LINUX, strlen(LINUX), hash);
	check(info.has_package &&
			  strcmp(info.package.url,
					 "https://example.org/download/game-70a22b3-linux-x86_64-update.tar.zst") == 0 &&
			  info.package.size == 51234568 && info.package.unpacked_size == 143000001 &&
			  memcmp(info.package.sha512, hash, sizeof hash) == 0 && info.package.updater == 1,
		  "the OpenSSL feed's Linux package is read");

	memcpy(file, k_openssl_feed, sizeof file);
	char* build = strstr((char*)file, "1532");
	if (build)
		build[3] = '3';
	result = AeronUpdateFeed_Read(file, size, &channel, LINUX, &info, NULL, 0);
	check(result == AERON_UPDATE_FEED_BAD_SIGNATURE && info.build == 0,
		  "the OpenSSL feed is refused when its build number is changed");
}

enum { KEY_STABLE, KEY_BACKUP, KEY_DEVELOPMENT, KEY_OTHER, KEY_COUNT };

static uint8_t g_secret[KEY_COUNT][64];
static uint8_t g_public[KEY_COUNT][AERON_UPDATE_KEY_SIZE];

static const char k_text[] =
	"{\"format\": 1, \"channel\": \"development\", \"build\": 1532, \"version\": \"70a22b3\","
	" \"packages\": {\"linux-x86_64\": {\"url\": \"https://example.org/linux.tar.zst\","
	" \"size\": 1000, \"unpacked_size\": 3000, \"updater\": 1, \"sha512\": \""
	"ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
	"2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f\"}}}";

#define TEXT_SIZE 1024

/* Writes `text` to `out`, with the first `from` replaced by `to`. */
static void edit(const char* text, const char* from, const char* to, char out[TEXT_SIZE]) {
	const char* at = strstr(text, from);
	snprintf(out, TEXT_SIZE, "%.*s%s%s", (int)(at - text), text, to, at + strlen(from));
}

/* Makes a feed file from `text`, signed by the key number `key`, and reads
 * it as the feed of `channel`. */
static AeronUpdateResult read_feed(int key, const char* text, const AeronUpdateChannel* channel,
								   const char* platform, AeronUpdateInfo* info) {
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	static uint8_t file[89 + TEXT_SIZE];
	const size_t size = strlen(text);
	uint8_t signature[AERON_UPDATE_SIGNATURE_SIZE + 2] = { 0 };
	crypto_ed25519_sign(signature, g_secret[key], (const uint8_t*)text, size);
	/* Writes the signature in base64. Its last group has one byte, so it
	   ends with "==". */
	for (int i = 0; i < 22; i++) {
		const uint8_t* in = signature + i * 3;
		uint8_t* out = file + i * 4;
		out[0] = (uint8_t)alphabet[in[0] >> 2];
		out[1] = (uint8_t)alphabet[(in[0] & 0x03) << 4 | in[1] >> 4];
		out[2] = (uint8_t)alphabet[(in[1] & 0x0F) << 2 | in[2] >> 6];
		out[3] = (uint8_t)alphabet[in[2] & 0x3F];
	}
	file[86] = '=';
	file[87] = '=';
	file[88] = '\n';
	memcpy(file + 89, text, size);
	return AeronUpdateFeed_Read(file, 89 + size, channel, platform, info, NULL, 0);
}

static void test_feed(void) {
	/* A game sets up its channels like this: the stable feed accepts the
	   stable key and the backup key, and the development feed accepts all
	   three. */
	const AeronUpdateChannel stable = { "stable", (const uint8_t (*)[AERON_UPDATE_KEY_SIZE])g_public, 2 };
	const AeronUpdateChannel development = { "development",
											 (const uint8_t (*)[AERON_UPDATE_KEY_SIZE])g_public, 3 };
	char stable_text[TEXT_SIZE], newer_format[TEXT_SIZE];
	AeronUpdateInfo info;
	edit(k_text, "\"development\"", "\"stable\"", stable_text);
	edit(k_text, "\"format\": 1", "\"format\": 2", newer_format);

	check(read_feed(KEY_DEVELOPMENT, k_text, &development, LINUX, &info) == AERON_UPDATE_OK,
		  "a development feed signed by the development key is accepted");
	check(AeronUpdateFeed_IsNewer(&info, 1531), "build 1532 is an update for build 1531");
	check(!AeronUpdateFeed_IsNewer(&info, 1532), "build 1532 isn't an update for build 1532");
	check(read_feed(KEY_OTHER, k_text, &development, LINUX, &info) == AERON_UPDATE_FEED_BAD_SIGNATURE,
		  "a development feed signed by an unknown key is refused");

	check(read_feed(KEY_STABLE, stable_text, &stable, LINUX, &info) == AERON_UPDATE_OK,
		  "a stable feed signed by the stable key is accepted");
	check(read_feed(KEY_DEVELOPMENT, stable_text, &stable, LINUX, &info) == AERON_UPDATE_FEED_BAD_SIGNATURE,
		  "a stable feed signed by the development key is refused");
	check(read_feed(KEY_STABLE, k_text, &stable, LINUX, &info) == AERON_UPDATE_FEED_WRONG_CHANNEL,
		  "the development feed is refused when the stable feed is asked for");

	check(read_feed(KEY_DEVELOPMENT, newer_format, &development, LINUX, &info) == AERON_UPDATE_FEED_TOO_NEW,
		  "a feed with a higher format is reported as too new");
	check(read_feed(KEY_DEVELOPMENT, k_text, &development, "macos-arm64", &info) == AERON_UPDATE_OK &&
			  !info.has_package && !AeronUpdateFeed_IsNewer(&info, 1531),
		  "a feed without a package for the platform gives no update");
}

#define WORK "aeron_update_test.tmp"

/* Holds one install to swap. Without `bundle`, it has the layout of Windows
 * and Linux, with a package-files.txt. With it, it has the layout of
 * macOS. */
typedef struct SwapTest {
	const char* bundle;
	const char* staging;
	AeronUpdateBuild builds[3]; /* [1] is installed, and [2] is staged */
	AeronUpdateSwap swap;
	/* The move number `fail_at` fails. With `crashes`, the swap stops there
	   as if the program had crashed. */
	int moves;
	int fail_at;
	bool crashes;
	jmp_buf crash;
} SwapTest;

static bool allow_move(void* user) {
	SwapTest* test = user;
	if (test->moves++ != test->fail_at)
		return true;
	if (test->crashes)
		longjmp(test->crash, 1);
	return false;
}

/* Writes a small file, and makes its folder. */
static void put(const char* path, const char* text) {
	char folder[256];
	snprintf(folder, sizeof folder, "%.*s", (int)(strrchr(path, '/') - path), path);
	AeronUpdateFiles_MakeFolder(folder);
	AeronUpdateFiles_Write(path, (const uint8_t*)text, strlen(text), false);
}

/* Returns the first character of a file, or '-' when the file is missing. */
static char get(const char* folder, const char* path) {
	char full[256];
	uint8_t* data = NULL;
	size_t size = 0;
	snprintf(full, sizeof full, "%s/%s", folder, path);
	const char first = AeronUpdateFiles_Read(full, 16, &data, &size) && size > 0 ? (char)data[0] : '-';
	free(data);
	return first;
}

/* Makes build 1 installed and build 2 staged, with no failure planned. */
static void swap_setup(SwapTest* test, const char* bundle) {
	AeronUpdateState state;
	memset(test, 0, sizeof *test);
	memset(&state, 0, sizeof state);
	for (int build = 1; build <= 2; build++) {
		snprintf(test->builds[build].channel, sizeof test->builds[build].channel, "development");
		snprintf(test->builds[build].version, sizeof test->builds[build].version, "test-%d", build);
		test->builds[build].number = build;
	}
	AeronUpdateFiles_RemoveTree(WORK);
	if (bundle) {
		test->staging = WORK "/.Game-update";
		put(WORK "/Game.app/program", "1");
		put(WORK "/.Game-update/new/Game.app/program", "2");
	} else {
		test->staging = WORK "/.update";
		put(WORK "/package-files.txt", "data\nremoved.txt\nprogram\n");
		put(WORK "/data/file", "1");
		put(WORK "/removed.txt", "1");
		put(WORK "/program", "1");
		put(WORK "/player.txt", "p");
		put(WORK "/.update/new/package-files.txt", "data\nadded.txt\nprogram\n");
		put(WORK "/.update/new/data/file", "2");
		put(WORK "/.update/new/added.txt", "2");
		put(WORK "/.update/new/program", "2");
	}
	state.kind = AERON_UPDATE_STATE_STAGED;
	state.staged = test->builds[2];
	AeronUpdateState_Write(test->staging, &state);

	test->bundle = bundle;
	test->fail_at = -1;
	test->swap.folder = WORK;
	test->swap.staging = test->staging;
	test->swap.bundle = bundle;
	test->swap.installed = &test->builds[1];
	test->swap.allow_move = allow_move;
	test->swap.allow_move_user = test;
}

/* Returns true when the install is as `expected` describes it: the build of
 * the program, of the data file, of the file that only build 1 has, of the
 * file that only build 2 has, the player's file, and the build of the
 * program in previous/. A bundle only has the first and the last. */
static bool swap_is(const SwapTest* test, const char* expected) {
	char found[8], previous[64];
	snprintf(previous, sizeof previous, "%s/previous", test->staging);
	if (test->bundle)
		snprintf(found, sizeof found, "%c----%c", get(WORK, "Game.app/program"),
				 get(previous, "Game.app/program"));
	else
		snprintf(found, sizeof found, "%c%c%c%c%c%c", get(WORK, "program"), get(WORK, "data/file"),
				 get(WORK, "removed.txt"), get(WORK, "added.txt"), get(WORK, "player.txt"),
				 get(previous, "program"));
	return test->bundle ? found[0] == expected[0] && found[5] == expected[5] : strcmp(found, expected) == 0;
}

static AeronUpdateStateKind swap_state(const SwapTest* test) {
	AeronUpdateState state;
	AeronUpdateState_Read(test->staging, &state);
	return state.kind;
}

#define OLD_INSTALL "111-p-"
#define NEW_INSTALL "22-2p1"

/* Starts a swap that stops before the move number `at`. Returns false when
 * the swap has fewer moves. */
static bool swap_crash(SwapTest* test, const char* bundle, int at) {
	swap_setup(test, bundle);
	test->fail_at = at;
	test->crashes = true;
	if (setjmp(test->crash) == 0) {
		AeronUpdateSwap_Run(&test->swap, NULL, 0);
		return false;
	}
	test->fail_at = -1;
	return true;
}

/* Returns true when a start of build `build` repairs the install to
 * `expected` and leaves the state `kind`. */
static bool swap_repairs(SwapTest* test, int build, const char* expected, AeronUpdateStateKind kind) {
	bool moved;
	test->swap.installed = &test->builds[build];
	return AeronUpdateSwap_Repair(&test->swap, &moved, NULL, 0) != AERON_UPDATE_SWAP_FAILED &&
		   swap_is(test, expected) && swap_state(test) == kind;
}

static void test_swap(const char* bundle) {
	static SwapTest test;
	char what[128];
	const char* layout = bundle ? "bundle" : "folder";

	swap_setup(&test, bundle);
	snprintf(what, sizeof what, "%s: the swap installs the staged build and keeps the old one", layout);
	check(AeronUpdateSwap_Run(&test.swap, NULL, 0) == AERON_UPDATE_SWAP_INSTALLED &&
			  swap_is(&test, NEW_INSTALL) && swap_state(&test) == AERON_UPDATE_STATE_APPLIED,
		  what);
	const int move_count = test.moves;

	snprintf(what, sizeof what, "%s: the player can go back to the old build", layout);
	AeronUpdateSwap_Confirm(test.staging);
	test.swap.installed = &test.builds[2];
	check(swap_state(&test) == AERON_UPDATE_STATE_NONE &&
			  AeronUpdateSwap_StagePrevious(test.staging, NULL, 0) &&
			  AeronUpdateSwap_Run(&test.swap, NULL, 0) == AERON_UPDATE_SWAP_INSTALLED &&
			  swap_is(&test, "111-p2"),
		  what);

	bool ok = move_count > 0;
	for (int at = 0; at < move_count; at++) {
		swap_setup(&test, bundle);
		test.fail_at = at;
		ok = ok && AeronUpdateSwap_Run(&test.swap, NULL, 0) == AERON_UPDATE_SWAP_FAILED;
		test.fail_at = -1;
		/* When the move that fails is one of the undo, the state stays that
		   of a swap, and the next start undoes the rest. */
		bool moved;
		if (swap_state(&test) == AERON_UPDATE_STATE_SWAPPING)
			AeronUpdateSwap_Repair(&test.swap, &moved, NULL, 0);
		ok = ok && swap_is(&test, OLD_INSTALL) && swap_state(&test) == AERON_UPDATE_STATE_STAGED;
		ok = ok && AeronUpdateSwap_Run(&test.swap, NULL, 0) == AERON_UPDATE_SWAP_INSTALLED &&
			 swap_is(&test, NEW_INSTALL);
	}
	snprintf(what, sizeof what, "%s: a move that fails is undone, and the next swap works (%d moves)", layout,
			 move_count);
	check(ok, what);

	bool is_undone = true, is_finished = true;
	for (int at = 0; swap_crash(&test, bundle, at); at++) {
		is_undone = is_undone && swap_state(&test) == AERON_UPDATE_STATE_SWAPPING &&
					swap_repairs(&test, 1, OLD_INSTALL, AERON_UPDATE_STATE_STAGED);
		swap_crash(&test, bundle, at);
		is_finished = is_finished && swap_repairs(&test, 2, NEW_INSTALL, AERON_UPDATE_STATE_APPLIED);
	}
	snprintf(what, sizeof what, "%s: a swap that stopped is undone when build 1 starts", layout);
	check(is_undone, what);
	snprintf(what, sizeof what, "%s: a swap that stopped is finished when build 2 starts", layout);
	check(is_finished, what);
	AeronUpdateFiles_RemoveTree(WORK);
}

int main(void) {
	for (int key = 0; key < KEY_COUNT; key++) {
		uint8_t seed[32];
		memset(seed, key + 1, sizeof seed);
		crypto_ed25519_key_pair(g_secret[key], g_public[key], seed);
	}

	test_verify();
	test_openssl_feed();
	test_feed();
	test_swap(NULL);
	test_swap("Game.app");
	return g_failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
