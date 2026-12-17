#ifndef AERON_BCN_GPU_H
#define AERON_BCN_GPU_H

/*
 * Encodes BC7 and BC6H on the GPU, with the same algorithm and settings as
 * the CPU encoders in imgbake (bc7_codec at BC7_QUALITY_MED, and bc6h_codec).
 * The quality is the same, but some blocks differ.
 *
 * Several threads can use one encoder at the same time.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Use the CPU encoder for fewer blocks than this. Each GPU call has a fixed
 * cost, so the GPU doesn't make small images faster. */
#define BCN_GPU_MIN_BLOCKS 4096u

typedef enum BcnGpuCodec {
	BCN_GPU_BC7,
	BCN_GPU_BC6H,
} BcnGpuCodec;

typedef struct AeronBcnGpu AeronBcnGpu;

/* Returns NULL on failure, with the reason in SDL_GetError. On macOS, call this
 * on the program's first thread, unless SDL's video subsystem already runs. */
AeronBcnGpu* aeron_bcn_gpu_open(BcnGpuCodec codec);
/* No thread may still be using the encoder. `gpu` can be NULL. */
void aeron_bcn_gpu_close(AeronBcnGpu* gpu);

/* Returns "unknown" when the driver doesn't give a name. */
const char* aeron_bcn_gpu_name(const AeronBcnGpu* gpu);

/* Encodes `count` blocks in BC7. Each block has 64 bytes: 16 RGBA8 pixels,
 * row by row. Writes 16 bytes per block to `out`. Returns false on failure,
 * with the reason in SDL_GetError. */
bool aeron_bcn_gpu_encode_bc7(AeronBcnGpu* gpu, const uint8_t* blocks, size_t count, uint8_t* out);

/* Encodes a tightly packed RGB float image in BC6H, with its blocks in raster
 * order, like bc6h_codec_encode_image. Up to `jobs` threads convert the pixels
 * to half floats. `out` needs bc6h_codec_image_size(w, h) bytes.
 * Returns false on failure, with the reason in SDL_GetError. */
bool aeron_bcn_gpu_encode_bc6h_image(AeronBcnGpu* gpu, const float* rgb, int w, int h, int jobs,
									 uint8_t* out);

#ifdef __cplusplus
}
#endif

#endif
