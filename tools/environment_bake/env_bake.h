#ifndef AERON_ENVIRONMENT_BAKE_ENV_BAKE_H
#define AERON_ENVIRONMENT_BAKE_ENV_BAKE_H

/*
 * The offline HDR environment baker: the bake modes of environment_bake,
 * which the mod importer also runs.
 *
 * Bake mode converts an equirectangular Radiance .hdr panorama, or six cube
 * faces, and an optional light list into BC6H KTX2 cubes and an
 * `environments:` entry. With --radiance-out, the input is a sky without suns and is also
 * written as a radiance cube with box mips. Without it, the panorama is only
 * used for lighting (an enclosed space, such as a hangar). In both cases the
 * baker writes the Lambert irradiance / pi cube and the GGX cube with
 * roughness mips. EnvBake_Sky can also write only the radiance cube, when
 * neither diffuse_out nor specular_out is set.
 * Overlay mode converts six cube faces with alpha into a BC7 sRGB cube
 * whose colour is premultiplied by alpha, for an environment's `overlay`.
 * Diagnostic mode writes a labelled cube for checking orientation.
 * Sprite mode converts an HDR image to a KTX2 sun sprite. Capture mode
 * bakes a capture directory written by the game (six cube faces, sun
 * images, capture.yaml) into an environment under the game's mod folder,
 * with the `environments:` and `xwa:` snippets to merge into the manifest. Probes
 * mode bakes the panoramas that the Blender add-on renders for a model's
 * reflection probes and irradiance grid. It writes two KTX2 images and the
 * probe layout used for the bake (bake.json). aeron_gltf_cook embeds them
 * in the model's GLB.
 *
 * See envmap.h for the cube face and panorama conventions. Output is
 * deterministic for identical inputs and does not depend on --jobs.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "cube_faces.h"

/* Version number of the sky and overlay cubes that the mod importer makes
 * with XwauCubeFaces_Read, EnvBake_Sky and EnvBake_Overlay. Raise it when a
 * change to any of them changes the cubes made from the same face images.
 * The importer then converts the skies again instead of reusing the ones
 * from the previous import. */
#define SKY_BAKE_VERSION 1

/* Replaces envmap_ggx_prefilter, for example with a GPU version. It fills the
 * `count` cubes of `out` from the cubes of `src`, which have their box mips, with
 * `samples` samples per texel. The bake fails when this returns false. The
 * results can differ from the CPU's by rounding. */
typedef bool (*EnvBakePrefilter)(void* context, struct EnvCube* out, const struct EnvCube* src,
								 unsigned count, int samples);

/* This replaces bc6h_codec, for example with a GPU encoder. */
typedef struct EnvBakeBc6hEncoder {
	/* Encodes a `size` x `size` image of RGB floats, like
	 * bc6h_codec_encode_image, with up to `jobs` threads. The bake fails when
	 * this returns false. When `encode` is NULL, bc6h_codec encodes every
	 * image. */
	bool (*encode)(void* context, const float* rgb, int size, int jobs, unsigned char* out);
	void* context;
	size_t min_blocks; /* bc6h_codec encodes the images with fewer blocks */
} EnvBakeBc6hEncoder;

/* The options of every mode. Each mode reads the ones that it uses. */
typedef struct EnvBakeOptions {
	const char* input;
	const char* faces;         /* the prefix of the sky faces */
	const char* overlay_faces; /* the prefix of the overlay faces */
	/* Faces in memory, used instead of the files of `faces` or
	   `overlay_faces`. */
	const CubeFacePixels* face_pixels;
	float ldr_intensity; /* multiplies PNG and JPEG sky faces */
	const char* overlay_out;
	const char* lights_input;
	const char* name;
	const char* radiance_out;
	const char* diffuse_out;
	const char* specular_out;
	const char* environment_out;
	FILE* environment_stream; /* the entry when there is no environment_out; NULL: none */
	const char* manifest_root;
	const char* diagnostic_out;
	const char* sprite_input;
	const char* sprite_out;
	const char* sprite_format;
	const char* capture_dir;
	const char* bake_root;
	const char* probes_input;
	const char* cubes_out;
	const char* grid_out;
	const char* bake_out;
	int radiance_size;
	int diffuse_size;
	int specular_size;
	int specular_samples;
	int sprite_size;
	int jobs;
	bool specular_size_given; /* probes mode defaults to 256 */
	/* EnvBake_Sky and EnvBake_Capture use these for the cubes. */
	EnvBakeBc6hEncoder bc6h_encoder;
	EnvBakePrefilter prefilter; /* can be NULL, to blur on the CPU */
	void* prefilter_context;
} EnvBakeOptions;

/* The result of a bake. Its values are environment_bake's exit codes. */
typedef enum EnvBakeResult {
	ENV_BAKE_OK = 0,
	ENV_BAKE_FAILED = 1,
	ENV_BAKE_INVALID_OPTIONS = 2,
} EnvBakeResult;

/* The input of a probes bake from memory. The caller makes the light
 * itself, as aeron_gltf_cook's interior light bake does, instead of
 * rendering panoramas. */
typedef struct EnvBakeProbesInput {
	/* The probes and the grid, in the model frame. */
	const struct AeronFlightProbeLayout* layout;
	/* Level 0 of each probe's radiance cube. Face f of probe k is
	 * probe_faces[6 * k + f]: `size` x `size` RGB floats, top row first,
	 * in the face order and texel directions of envmap.h. The cube's x, y
	 * and z are the model's x, z and y, because the game samples the
	 * cubes that way. */
	const float* const* probe_faces;
	/* The light of each grid point, x fastest, then y, then z: the
	 * irradiance / pi toward the model's +x, -x, +y, -y, +z and -z, then
	 * the mean radiance, in RGB. */
	const float (*grid_light)[7][3];
	/* Nonzero for the grid points inside geometry. Their own light is
	 * ignored, and they get the average light of the valid points around
	 * them. NULL when there are none. */
	const unsigned char* grid_invalid;
	int size;             /* the face size of the cubes: a power of two from 16 to 2048 */
	int specular_samples; /* GGX samples per texel: 16 to 65536 */
	int jobs;
	EnvBakePrefilter prefilter; /* can be NULL, to blur on the CPU */
	void* prefilter_context;
} EnvBakeProbesInput;

/* The result of a probes bake from memory: the files that
 * `environment_bake --probes` writes. Free it with EnvBake_ProbesFree. */
typedef struct EnvBakeProbesOutput {
	unsigned char* cubes; /* probes.ktx2: the cube array, probe k in layer k */
	size_t cubes_size;
	unsigned char* grid; /* grid.ktx2 */
	size_t grid_size;
	char* layout; /* bake.json: the probe layout, ended by a zero byte */
	size_t layout_size;
} EnvBakeProbesOutput;

/* Sets the default sizes, samples, sprite format, LDR intensity and jobs,
 * and clears the rest. */
void EnvBake_DefaultOptions(EnvBakeOptions* options);

/* Bakes the sky panorama `input`, or the sky faces `faces`, into the
 * radiance, diffuse and specular cubes, and writes the environment entry to
 * `environment_out`, or to `environment_stream`. */
EnvBakeResult EnvBake_Sky(const EnvBakeOptions* options);
/* Bakes the overlay faces `overlay_faces` into `overlay_out`. */
EnvBakeResult EnvBake_Overlay(const EnvBakeOptions* options);
/* Bakes the probes job `probes_input`. */
EnvBakeResult EnvBake_Probes(const EnvBakeOptions* options);
/* Bakes probes from memory: it blurs the cubes with GGX and compresses
 * them to BC6H, fills in the grid points inside geometry, and writes the
 * grid and the layout. EnvBake_Probes does the same after it reads the
 * panoramas. On failure, `output` is empty. */
EnvBakeResult EnvBake_ProbesFromMemory(const EnvBakeProbesInput* input, EnvBakeProbesOutput* output);
void EnvBake_ProbesFree(EnvBakeProbesOutput* output);
/* Writes the labelled cube `diagnostic_out`. */
EnvBakeResult EnvBake_Diagnostic(const EnvBakeOptions* options);
/* Bakes the sun sprite `sprite_input` into `sprite_out`. */
EnvBakeResult EnvBake_Sprite(const EnvBakeOptions* options);
/* Bakes the capture directory `capture_dir` under `bake_root`. */
EnvBakeResult EnvBake_Capture(const EnvBakeOptions* options);

#endif /* AERON_ENVIRONMENT_BAKE_ENV_BAKE_H */
