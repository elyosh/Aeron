#include "verify.h"

#include "sha2_api.h"
#include "slh_dsa.h"

bool AeronUpdateVerify_Signature(const uint8_t signature[AERON_UPDATE_SIGNATURE_SIZE],
								 const uint8_t key[AERON_UPDATE_KEY_SIZE], const uint8_t* message,
								 size_t size) {
	return slh_verify(message, size, signature, AERON_UPDATE_SIGNATURE_SIZE, NULL, 0, key,
					  &slh_dsa_sha2_192s) == 1;
}

void AeronUpdateVerify_Sha512(const uint8_t* data, size_t size, uint8_t hash[AERON_UPDATE_SHA512_SIZE]) {
	sha2_512(hash, data, size);
}
