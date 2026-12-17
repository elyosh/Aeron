/*
 * ktx2_writer — minimal KTX2 asset writer.
 *
 * Writes RGBA8 and block-compressed KTX2 files with pre-built mip
 * chains.
 *
 * Subset emitted (matches what the runtime reader accepts):
 *   - 2D (faceCount=1) or cubemap (faceCount=6), single layer; the
 *     cooker's buffer writers also emit 2D arrays (layerCount ≥ 1), and
 *     the explicit-level writers cube arrays.
 *   - supercompressionScheme=0 (raw) or 2 (zstd).
 *   - vkFormat in { 37 R8G8B8A8_UNORM, 43 R8G8B8A8_SRGB,
 *                  97 R16G16B16A16_SFLOAT, 141 BC5_UNORM_BLOCK,
 *                  143 BC6H_UFLOAT_BLOCK, 145 BC7_UNORM_BLOCK,
 *                  146 BC7_SRGB_BLOCK }. The SRGB variants are used
 *     when requested so the GPU can decode sRGB at sample time.
 *   - A basic data format descriptor for the format. Its flags say
 *     whether the colour is premultiplied by alpha, which the runtime
 *     checks on 2D images.
 *   - KVD/SGD blocks: empty (offset=0, length=0).
 */
#ifndef IMGBAKE_KTX2_WRITER_H
#define IMGBAKE_KTX2_WRITER_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One mip level for the writer. `data` is RGBA8 pixels (4 bytes per
 * pixel) for write_ktx2_rgba_mips, BC7 blocks (16 bytes per 4×4) for
 * write_ktx2_bc7_mips. The caller owns the data; the writer only
 * reads from it during the call. */
typedef struct {
	int width;
	int height;
	const uint8_t* data;
	size_t size; /* bytes; must match the format's block math */
} Ktx2WriteLevel;

/* Optional zstd supercompression. When `zstd` is true the per-level
 * payload bytes are compressed with libzstd and the KTX2 header's
 * supercompressionScheme is set to 2 (the spec-assigned value for
 * zstd). This is effective for upscaled indexed-color content, where
 * large uniform regions produce repeating BC7 block patterns.
 *
 * Disable for debug or when a downstream tool can't handle
 * supercompressed KTX2 (e.g. quick visual inspection in a generic
 * image viewer that ignores supercompression). */

/* zstd level of every writer in the process: KTX2_ZSTD_LEVEL_DEFAULT
 * unless set. On BC7 atlases level 9 is about 14x faster than 19 for
 * about 6% larger payloads; decompression speed does not depend on the
 * level. Returns false (and keeps the level) outside 1..ZSTD_maxCLevel. */
#define KTX2_ZSTD_LEVEL_DEFAULT 9
bool ktx2_set_zstd_level(int level);
int ktx2_zstd_level(void);

/* Sets how many threads zstd uses for each mip level, for every writer in the
 * process. Keep the default of 1 when several threads write images at the same
 * time. Files written with more threads have different bytes, but the same
 * content. Don't call this while a thread is writing. */
void ktx2_set_zstd_threads(int threads);

/* Transfer-function tag — picks between the _UNORM and _SRGB variants
 * of the chosen Vulkan format. Every 2D writer needs the same choice:
 * sRGB-authored colour textures (palette art, cockpit bitmaps, film
 * cels) MUST be tagged KTX2_TF_SRGB so the runtime HW decodes to
 * linear at sample time. Mask / coverage / pure-data textures stay
 * KTX2_TF_LINEAR. */
typedef enum {
	KTX2_TF_LINEAR = 0,
	KTX2_TF_SRGB = 1,
} Ktx2TransferFn;

/* Stored RGB/alpha association. Most legacy image users use PMA; glTF
 * base-color textures follow the specification's straight-alpha contract.
 * KTX2_ALPHA_INDEPENDENT stores the bytes as given and box-filters every
 * channel on its own, for data whose alpha is not coverage (effect library
 * layers: an additive colour and a multiplier). */
typedef enum {
	KTX2_ALPHA_PREMULTIPLIED = 0,
	KTX2_ALPHA_STRAIGHT = 1,
	KTX2_ALPHA_INDEPENDENT = 2,
} Ktx2AlphaEncoding;

/* Returns whether a generated BC5, BC6H or BC7 mip chain gets another level
 * after a level of width × height. The chain continues while the longer side
 * is 8 texels or more, so its last level has a longer side of 4 to 7. A
 * level under 4 texels on one side still takes whole 4×4 blocks, but a long
 * texture needs it: a 1024×128 texture is 4 texels tall at level 5, and
 * needs deeper levels when it is small on screen. Square chains stop at
 * 4×4. Uncompressed chains go down to 1×1. */
bool ktx2_block_chain_continues(int width, int height);

/* Write an uncompressed RGBA8 KTX2 with the given mip chain. `alpha` says
 * how the levels store alpha, which the descriptor records. */
bool write_ktx2_rgba_mips(const char* path, const Ktx2WriteLevel* levels, int level_count, Ktx2TransferFn tf,
						  bool zstd, Ktx2AlphaEncoding alpha);

/* Write explicit levels, for content whose mips are not a box chain
 * (prefiltered environment cubes). `face_count` is 1 or 6; `layer_count`
 * 0 for one image, else the number of layers (a cube array with 6 faces).
 * Each level's `data` holds its slices back to back: the faces of layer 0
 * in KTX2 face order, then of layer 1, and so on.
 *   - bc6h: BC6H unsigned-float blocks (16 bytes per 4×4), from
 *     bc6h_codec_encode_image.
 *   - rgba16f: IEEE half-float RGBA, 8 bytes per pixel. */
bool write_ktx2_bc6h_levels(const char* path, int face_count, int layer_count, const Ktx2WriteLevel* levels,
							int level_count, bool zstd);
bool write_ktx2_rgba16f_levels(const char* path, int face_count, int layer_count,
							   const Ktx2WriteLevel* levels, int level_count, bool zstd);
/* The same two writers, but they return the KTX2 image in a new buffer,
 * which the caller frees with free(). On failure, they return false and
 * set *out_buf to NULL. */
bool write_ktx2_bc6h_levels_to_buffer(int face_count, int layer_count, const Ktx2WriteLevel* levels,
									  int level_count, bool zstd, uint8_t** out_buf, size_t* out_size);
bool write_ktx2_rgba16f_levels_to_buffer(int face_count, int layer_count, const Ktx2WriteLevel* levels,
										 int level_count, bool zstd, uint8_t** out_buf, size_t* out_size);
/*   - bc7: BC7 blocks (16 bytes per 4×4), from bc7_codec_encode_image. */
bool write_ktx2_bc7_levels(const char* path, int face_count, int layer_count, const Ktx2WriteLevel* levels,
						   int level_count, Ktx2TransferFn tf, bool zstd, Ktx2AlphaEncoding alpha);

/*   - bc5: BC5 blocks (16 bytes per 4×4, two channels), from bc5_codec_encode_image_from_rgba. */
bool write_ktx2_bc5_levels(const char* path, int face_count, int layer_count, const Ktx2WriteLevel* levels,
						   int level_count, bool zstd);

/* Write a BC7-compressed KTX2. Each level's `data` must already be
 * a packed BC7 block stream (16 bytes per 4×4 block, ceil(w/4) ×
 * ceil(h/4) blocks). Use bc7_codec_encode_image to produce them. */
bool write_ktx2_bc7_mips(const char* path, const Ktx2WriteLevel* levels, int level_count, Ktx2TransferFn tf,
						 bool zstd, Ktx2AlphaEncoding alpha);

/* Convenience: encode an RGBA8 base image with bc7_codec, generate a
 * mip chain via 2× box downsample, write the result as BC7 KTX2.
 * Mirrors write_ktx2_rgba_with_generated_mips for the BC7 path. */
typedef enum {
	KTX2_BC7_QUALITY_FAST = 0,
	KTX2_BC7_QUALITY_MED = 1,
	KTX2_BC7_QUALITY_UBER = 2,
} Ktx2Bc7Quality;

bool write_ktx2_bc7_with_generated_mips(const char* path, int base_w, int base_h, const uint8_t* base_rgba,
										Ktx2Bc7Quality quality, Ktx2TransferFn tf, bool zstd);

/* The same for an image that is already premultiplied: its colour is stored as given, not multiplied by its
 * alpha again. With KTX2_TF_SRGB, each byte is the sRGB encoding of the premultiplied linear colour, so
 * colour can be brighter than alpha allows in straight form (light from thin smoke). */
bool write_ktx2_bc7_premultiplied_with_generated_mips(const char* path, int base_w, int base_h,
													  const uint8_t* base_rgba, Ktx2Bc7Quality quality,
													  Ktx2TransferFn tf, bool zstd);

/* Buffer-mode sibling: build the same BC7 KTX2 image in memory and
 * hand the caller a fresh malloc'd buffer (free with `free()`). Used by
 * aeron_gltf_cook to embed cooked KTX2 payloads into the GLB BIN chunk without
 * touching the filesystem. On success: *out_buf is non-NULL and
 * *out_size is the total KTX2 image size. On failure: returns false,
 * *out_buf is NULL, *out_size is 0. */
bool write_ktx2_bc7_with_generated_mips_to_buffer(int base_w, int base_h, const uint8_t* base_rgba,
												  Ktx2Bc7Quality quality, Ktx2TransferFn tf, bool zstd,
												  uint8_t** out_buf, size_t* out_size);

/* Buffer-mode variant that emits at most `max_levels` levels. A value
 * of zero retains the complete mip chain. */
bool write_ktx2_bc7_with_generated_mips_to_buffer_limited(int base_w, int base_h, const uint8_t* base_rgba,
														  Ktx2Bc7Quality quality, Ktx2TransferFn tf,
														  bool zstd, int max_levels, uint8_t** out_buf,
														  size_t* out_size);

/* Explicit-alpha, texture-array sibling used by glTF PBR cooking.
 * `base_rgba` holds `layer_count` images of base_w × base_h back to back;
 * a `layer_count` of zero writes one non-array image. Every buffer-mode
 * writer continues the mip chain until both sizes reach 1. Block formats
 * stop earlier, when ktx2_block_chain_continues returns false. */
bool write_ktx2_bc7_with_generated_mips_to_buffer_limited_alpha(int base_w, int base_h, int layer_count,
																const uint8_t* base_rgba,
																Ktx2Bc7Quality quality, Ktx2TransferFn tf,
																bool zstd, int max_levels,
																Ktx2AlphaEncoding alpha_encoding,
																uint8_t** out_buf, size_t* out_size);

/* Convenience: build a power-of-two-halving mip chain from an RGBA8
 * base image via 2×2 box downsample, write the result as RGBA8 KTX2.
 * Stops at the smallest dim becoming 1. The base image is included
 * as level 0 (no copy of `base` retained after return). */
bool write_ktx2_rgba_with_generated_mips(const char* path, int base_w, int base_h, const uint8_t* base_rgba,
										 Ktx2TransferFn tf, bool zstd);

/* Buffer-mode sibling of write_ktx2_rgba_with_generated_mips. */
bool write_ktx2_rgba_with_generated_mips_to_buffer(int base_w, int base_h, const uint8_t* base_rgba,
												   Ktx2TransferFn tf, bool zstd, uint8_t** out_buf,
												   size_t* out_size);

/* Buffer-mode variant that emits at most `max_levels` levels. A value
 * of zero retains the complete mip chain. */
bool write_ktx2_rgba_with_generated_mips_to_buffer_limited(int base_w, int base_h, const uint8_t* base_rgba,
														   Ktx2TransferFn tf, bool zstd, int max_levels,
														   uint8_t** out_buf, size_t* out_size);

/* Explicit-alpha, texture-array sibling used by glTF PBR cooking; layers as
 * for the BC7 sibling. */
bool write_ktx2_rgba_with_generated_mips_to_buffer_limited_alpha(int base_w, int base_h, int layer_count,
																 const uint8_t* base_rgba, Ktx2TransferFn tf,
																 bool zstd, int max_levels,
																 Ktx2AlphaEncoding alpha_encoding,
																 uint8_t** out_buf, size_t* out_size);

/* Convenience: encode an RGBA8 base image's R+G channels with bc5_codec,
 * generate a mip chain via 2× box downsample, write the result as a
 * BC5 KTX2 (vkFormat=141 VK_FORMAT_BC5_UNORM_BLOCK). No SRGB variant —
 * BC5 is linear-only per Vulkan. No quality knob — the encoder is
 * single-pass. Mirrors write_ktx2_bc7_with_generated_mips_to_buffer
 * for the BC5 path; consumed by aeron_gltf_cook for the normal-map channel. */
bool write_ktx2_bc5_with_generated_mips_to_buffer(int base_w, int base_h, const uint8_t* base_rgba, bool zstd,
												  uint8_t** out_buf, size_t* out_size);

/* Buffer-mode variant that emits at most `max_levels` levels. A value
 * of zero retains the complete mip chain. Layers as for the BC7 sibling. */
bool write_ktx2_bc5_with_generated_mips_to_buffer_limited(int base_w, int base_h, int layer_count,
														  const uint8_t* base_rgba, bool zstd, int max_levels,
														  uint8_t** out_buf, size_t* out_size);

/* Write a BC7 KTX2 cubemap (faceCount=6) with a generated mip chain.
 *
 * `face_size` is the per-face square dimension in pixels. `faces` is
 * six pointers to RGBA8 face buffers in KTX2 face order:
 *   [0]=+X (right), [1]=-X (left),
 *   [2]=+Y (up),    [3]=-Y (down),
 *   [4]=+Z (back),  [5]=-Z (forward).
 *
 * Each face buffer is `face_size * face_size * 4` bytes, tightly
 * packed, top-row-first. No premultiplication is applied — skybox
 * faces are opaque and the runtime sampler ignores alpha. The mip
 * chain is generated per face via 2× box downsample, then each
 * level's 6 faces are concatenated into one blob and (optionally)
 * zstd-compressed before being written. */
bool write_ktx2_bc7_cubemap_with_generated_mips(const char* path, int face_size,
												const uint8_t* const faces[6], Ktx2Bc7Quality quality,
												Ktx2TransferFn tf, bool zstd);

/* BC6H cubemap path — HDR sibling of write_ktx2_bc7_cubemap.
 *
 * `faces[f]` is `face_size * face_size * 3` linear RGB floats, tight,
 * top-row-first, faces in KTX2 order (+X, -X, +Y, -Y, +Z, -Z). The
 * writer generates a 2× box mip chain in linear-HDR space, encodes
 * each level's 6 faces to BC6H (16 B per 4×4 block, identical block
 * geometry to BC7), and packages as KTX2 with
 * VK_FORMAT_BC6H_UFLOAT_BLOCK.
 *
 * `quality` is accepted for API parity; every value uses the BC6H
 * encoder's highest-quality profile (see bc6h_codec.h). In imgbake_bc6h,
 * with the encoder. */
typedef enum {
	KTX2_BC6H_QUALITY_FAST = 0,
	KTX2_BC6H_QUALITY_MED = 1,
	KTX2_BC6H_QUALITY_UBER = 2,
} Ktx2Bc6hQuality;

bool write_ktx2_bc6h_cubemap_with_generated_mips(const char* path, int face_size, const float* const faces[6],
												 Ktx2Bc6hQuality quality, bool zstd);

#ifdef __cplusplus
}
#endif

#endif
