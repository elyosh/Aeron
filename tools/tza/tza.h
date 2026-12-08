/*
 * Reads the tensors of a TZA file, the weights format of Open Image Denoise.
 * The emissive light bake's denoiser (gltf_cook/emissive_light_denoise.c)
 * and the texture restoration (texture_restore/texture_restore.h) read
 * their networks' weights with it.
 */
#ifndef AERON_TZA_H
#define AERON_TZA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Describes a tensor of a TZA file. `data` points into the file's bytes. */
typedef struct TzaTensor {
	uint32_t dims[4];
	uint32_t rank;
	char type; /* is 'h' for half floats, 'f' for floats */
	const uint8_t* data;
	uint64_t count;
} TzaTensor;

/* Finds tensor `name` in the `size` bytes of a TZA file (version 2).
 * Returns false when the file has no such tensor or is damaged. */
bool tza_find(const uint8_t* file, size_t size, const char* name, TzaTensor* out);

/* Returns value `i` of a tensor, in the order of its dims, as a float. */
float tza_value(const TzaTensor* t, uint64_t i);

#ifdef __cplusplus
}
#endif

#endif /* AERON_TZA_H */
