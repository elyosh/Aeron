#ifndef AERON_TEXTURE_RESTORE_H
#define AERON_TEXTURE_RESTORE_H

/*
 * Restores 8-bit textures on the GPU. A small network removes the banding,
 * dithering and color tints caused by the 256 colors of an RGB565 palette,
 * as in the 8-bit textures of OPT models. OpenXWA's mod importer runs it on
 * the textures of the models it converts. The network's design comes from
 * descreen, a network for inverse halftoning. OpenXWA trains the network in
 * PyTorch, and export_tza.py, next to this file, converts its weights to a
 * TZA file. texture_restore.tza holds the trained weights. The build copies
 * it to networks/ beside the programs, and OpenXWA ships it in
 * resources/aeron/networks/. Programs find it with cnn_network_path
 * (cnn.h).
 *
 * The network runs on aeron_cnn (cnn.h) on its own SDL GPU device, and
 * keeps its tensors as half floats.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Raise this version number when a change, such as to the shaders or the
 * tiling, changes the colors restored with the same weights. The mod
 * importer then converts the models again instead of reusing the ones from
 * the previous import. The importer hashes the weights file itself, so new
 * weights don't need a new version. */
#define TEXTURE_RESTORE_VERSION 1

typedef struct AeronTextureRestore AeronTextureRestore;

/* Names the weights file, for cnn_network_path. */
#define TEXTURE_RESTORE_WEIGHTS "texture_restore.tza"

/* Opens a GPU device and loads the network's weights from the `size` bytes
 * of a TZA file at `weights`. The caller can free them after the call. When
 * `half` is true, the convolutions use 16-bit values if the GPU has 16-bit
 * shader types.
 * Returns NULL on failure, with the reason in SDL_GetError. */
AeronTextureRestore* aeron_texture_restore_open(const void* weights, size_t size, bool half);
void aeron_texture_restore_close(AeronTextureRestore* d);

/* Returns whether the convolutions use 16-bit values. */
bool aeron_texture_restore_half(const AeronTextureRestore* d);

/* Runs the network on an RGBA8 image, top row first, and writes the result
 * over its colors. Alpha doesn't change. Returns false on failure, with the
 * reason in SDL_GetError, and leaves the image unchanged. An image too large
 * for the GPU memory of one pass (larger than 2048x1024 with
 * texture_restore.tza) runs in overlapping tiles, with the same result. The
 * GPU buffers of the last pass size are kept for the next image of that
 * size. */
bool aeron_texture_restore_run(AeronTextureRestore* d, uint8_t* rgba, uint32_t width, uint32_t height);

#ifdef __cplusplus
}
#endif

#endif
