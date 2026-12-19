#ifndef AERON_UPDATE_VERIFY_H
#define AERON_UPDATE_VERIFY_H

/*
 * Checks signatures and computes hashes for the updater, with Monocypher
 * (third_party/monocypher).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aeron/update.h"

#define AERON_UPDATE_SIGNATURE_SIZE 64

/* Returns true when `signature` is a valid signature of the `size` bytes of
 * `message` for the public key `key`. The signature is plain Ed25519
 * (RFC 8032, without prehash or context). `openssl pkeyutl -sign -rawin`
 * makes it with an Ed25519 key. */
bool AeronUpdateVerify_Signature(const uint8_t signature[AERON_UPDATE_SIGNATURE_SIZE],
								 const uint8_t key[AERON_UPDATE_KEY_SIZE], const uint8_t* message,
								 size_t size);

void AeronUpdateVerify_Sha512(const uint8_t* data, size_t size, uint8_t hash[AERON_UPDATE_SHA512_SIZE]);

#endif /* AERON_UPDATE_VERIFY_H */
