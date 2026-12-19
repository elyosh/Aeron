/*
 * Tests what the updater must refuse (src/update/feed.h): a feed that the
 * channel's keys didn't sign, another channel's feed, a feed in a newer
 * format, and a build that isn't newer. A mistake in these checks doesn't
 * show when the game updates, so only a test finds it.
 *
 * Built with AERON_ENABLE_UPDATE as aeron_update_test. It needs no network
 * and no files. It prints each check and exits with a non-zero status when
 * a check fails.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "feed.h"
#include "monocypher-ed25519.h"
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

int main(void) {
	for (int key = 0; key < KEY_COUNT; key++) {
		uint8_t seed[32];
		memset(seed, key + 1, sizeof seed);
		crypto_ed25519_key_pair(g_secret[key], g_public[key], seed);
	}

	test_verify();
	test_openssl_feed();
	test_feed();
	return g_failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
