#include "verify.h"

#include "monocypher-ed25519.h"

bool AeronUpdateVerify_Signature(const uint8_t signature[AERON_UPDATE_SIGNATURE_SIZE],
								 const uint8_t key[AERON_UPDATE_KEY_SIZE], const uint8_t* message,
								 size_t size) {
	return crypto_ed25519_check(signature, key, message, size) == 0;
}

void AeronUpdateVerify_Sha512(const uint8_t* data, size_t size, uint8_t hash[AERON_UPDATE_SHA512_SIZE]) {
	crypto_sha512(hash, data, size);
}
