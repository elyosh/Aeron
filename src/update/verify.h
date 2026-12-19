#ifndef AERON_UPDATE_VERIFY_H
#define AERON_UPDATE_VERIFY_H

/*
 * Checks signatures and computes hashes for the updater, with slhdsa-c
 * (third_party/slhdsa-c).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aeron/update.h"

#define AERON_UPDATE_SIGNATURE_SIZE 16224

/* Returns true when `signature` is a valid signature of the `size` bytes of
 * `message` for the public key `key`. The signature is SLH-DSA-SHA2-192s
 * (FIPS 205), made from the message itself with an empty context.
 * `openssl pkeyutl -sign` makes it with an SLH-DSA-SHA2-192s key. */
bool AeronUpdateVerify_Signature(const uint8_t signature[AERON_UPDATE_SIGNATURE_SIZE],
								 const uint8_t key[AERON_UPDATE_KEY_SIZE], const uint8_t* message,
								 size_t size);

void AeronUpdateVerify_Sha512(const uint8_t* data, size_t size, uint8_t hash[AERON_UPDATE_SHA512_SIZE]);

#endif /* AERON_UPDATE_VERIFY_H */
