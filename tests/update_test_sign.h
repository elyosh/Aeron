#ifndef AERON_UPDATE_TEST_SIGN_H
#define AERON_UPDATE_TEST_SIGN_H

/* Makes keys and signed feeds for the updater's tests, with the signing
 * code of slhdsa-c. Signing takes about half a second. */

#include <string.h>

#include "slh_dsa.h"
#include "verify.h"

#define TEST_SECRET_SIZE 96
/* The size of a feed's first line: the signature in base64, and a line
   feed. */
#define TEST_SIGNATURE_LINE_SIZE (AERON_UPDATE_SIGNATURE_SIZE / 3 * 4 + 1)

/* Makes the key pair of a seed. The same seed always gives the same keys. */
static void test_key_pair(uint8_t seed, uint8_t secret[TEST_SECRET_SIZE],
						  uint8_t public_key[AERON_UPDATE_KEY_SIZE]) {
	uint8_t seeds[3][24];
	memset(seeds[0], seed, 24);
	memset(seeds[1], seed ^ 0x55, 24);
	memset(seeds[2], seed ^ 0xAA, 24);
	slh_keygen_internal(secret, public_key, seeds[0], seeds[1], seeds[2], &slh_dsa_sha2_192s);
}

/* Writes a feed file to `out`: the signature of `text` in base64, a line
 * feed, then `text`. `out` must hold TEST_SIGNATURE_LINE_SIZE bytes and the
 * text. Returns the file's size. */
static size_t test_sign_feed(const uint8_t secret[TEST_SECRET_SIZE], const char* text, uint8_t* out) {
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	static uint8_t signature[AERON_UPDATE_SIGNATURE_SIZE];
	const size_t size = strlen(text);

	slh_sign(signature, (const uint8_t*)text, size, NULL, 0, secret, NULL, &slh_dsa_sha2_192s);
	/* The signature's size is a multiple of 3, so its base64 text has no
	   padding. */
	for (size_t i = 0; i < AERON_UPDATE_SIGNATURE_SIZE / 3; i++) {
		const uint8_t* in = signature + i * 3;
		uint8_t* group = out + i * 4;
		group[0] = (uint8_t)alphabet[in[0] >> 2];
		group[1] = (uint8_t)alphabet[(in[0] & 0x03) << 4 | in[1] >> 4];
		group[2] = (uint8_t)alphabet[(in[1] & 0x0F) << 2 | in[2] >> 6];
		group[3] = (uint8_t)alphabet[in[2] & 0x3F];
	}
	out[TEST_SIGNATURE_LINE_SIZE - 1] = '\n';
	memcpy(out + TEST_SIGNATURE_LINE_SIZE, text, size);
	return TEST_SIGNATURE_LINE_SIZE + size;
}

#endif /* AERON_UPDATE_TEST_SIGN_H */
