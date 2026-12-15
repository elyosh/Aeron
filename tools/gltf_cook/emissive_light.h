#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_H

/* The emissive light bake of a cooked model: the light that its lit
 * surfaces cast on the rest of the model, such as a cockpit's panels on the
 * cockpit (aeron/asset/flight_emissive_light.h). It runs on a cooked GLB and
 * adds `emissiveLightData` to the model root.
 *
 * The model root's `emissiveLight` key turns the bake on and sets it up:
 *
 *   "emissiveLight": { "box": { "center": [x, y, z], "size": [x, y, z] },
 *                      "texel": 0.01 }
 *
 * - `box`, in the model's frame like `lightGrid`, limits the surfaces that
 *   get light.
 * - `texel` is the size of the lightmap's texels near the eye, in metres,
 *   from 0.005 to 0.05 (default 0.01).
 *
 * A material's `emissiveLightScale`, from 0 to 4 (default 1), scales the
 * light that it casts. 0 leaves it out. It doesn't change how the material
 * looks.
 *
 * The bake needs hints that the model doesn't hold: the pilot's eye and the
 * parts that a profile can hide. They come from the craft model and the
 * craft type. Without an eye, the surfaces near the lit surfaces get light.
 *
 * The bake reads the light of flipbook frames from the effect libraries.
 * Without them, it uses the material's static emission for every frame.
 *
 * The light includes one bounce: the light that the surfaces with lightmap
 * texels reflect onto each other, coloured by their base colour times
 * (1 - metallic). Lamp groups and screens have one light channel, so their
 * bounce uses the luminance of that colour.
 *
 * The bake also stores the sky visibility of each texel: the share of the
 * light from outside the model that reaches it, which the walls hide in a
 * cockpit.
 *
 * The bake runs on a GPU (aeron_emissive_light_gpu_open): the light takes
 * 256 samples per texel, and Open Image Denoise's lightmap network removes
 * their noise. The bake needs a GPU, and the network's weights file
 * (AERON_EMISSIVE_LIGHT_DENOISER). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Returns whether the model root of the glTF JSON `json` (0-terminated)
 * has the `emissiveLight` key. */
bool aeron_emissive_light_wanted(const char* json);

typedef struct AeronEmissiveLightHints {
	bool has_eye;
	float eye[3]; /* in the model's frame (Aeron axes), in metres */
	/* The components that a profile can hide: bit n % 32 of word n / 32 is
	 * component n. */
	uint32_t optional_parts[8];
	/* When the craft model that gave the eye and the parts has a
	 * `sourceHash` (cooked_glb.h), craft_source holds it. The bake's key
	 * then hashes it instead of the eye and the parts, because the eye's
	 * floats come out of that model's conversion. */
	bool has_craft_source;
	uint64_t craft_source[2];
} AeronEmissiveLightHints;

/* The light step's samples per texel, 0 for the default. More samples
 * leave less noise in the light, and the bake takes longer. */
typedef struct AeronEmissiveLightSamples {
	/* For the light of every emitter: EMISSIVE_LIGHT_SAMPLES by default. */
	uint32_t samples;
	/* For the light of each emitter's brightest lit surfaces (the hot
	 * sources), which the bounce reaches badly: EMISSIVE_LIGHT_HOT_SAMPLES
	 * by default. */
	uint32_t hot_samples;
} AeronEmissiveLightSamples;

/* The default samples. In the X-wing cockpit, against a bake with 32768
 * samples and 8192 for the hot sources, 1024 and 1024 leave 7% of the lit
 * pixels more than 2% off, and 256 and 64 leave 17%. The bake takes 67 s
 * instead of 50 s. More samples gain little for the time they take. */
#define EMISSIVE_LIGHT_SAMPLES 1024u
#define EMISSIVE_LIGHT_HOT_SAMPLES 1024u

/* Adds the hints that the craft model holds: its `pilot_eye` hardpoint (the
 * last one, as the game picks it) and the cockpit components that its
 * `hidden_by_profile.*` sets name, past the craft model's own components.
 * Returns false when the craft model doesn't load. */
bool aeron_emissive_light_craft_hints(const uint8_t* craft_glb, size_t size, AeronEmissiveLightHints* hints);

/* Sets the eye from a craft type's `cockpit_eye_m`: right, forward and up,
 * in metres. */
void aeron_emissive_light_eye_from_craft_type(const float cockpit_eye_m[3], AeronEmissiveLightHints* hints);

/* The GPU of the bake: an SDL GPU device of its own. Bakes on several
 * threads can share it, and they take turns on it. */
typedef struct AeronEmissiveLightGpu AeronEmissiveLightGpu;

/* Names the denoiser's weights file, for cnn_network_path (cnn.h). The file
 * holds the weights of Open Image Denoise's lightmap network
 * (third_party/oidn-weights). */
#define AERON_EMISSIVE_LIGHT_DENOISER "rtlightmap_hdr.tza"

/* Opens a GPU for the bake, and starts SDL's video subsystem if it isn't
 * running. `denoiser` points to the `size` bytes of the denoiser's weights
 * file. The caller can free them after the call. Returns NULL, with an
 * error in the tool log, when there is no GPU that the bake can use or the
 * weights don't load. */
AeronEmissiveLightGpu* aeron_emissive_light_gpu_open(const void* denoiser, size_t size);
void aeron_emissive_light_gpu_close(AeronEmissiveLightGpu* gpu);

typedef struct AeronEmissiveLightReport {
	double seconds;         /* the whole bake */
	double emitter_seconds; /* finding the emitters, texture decoding included */
	double sight_seconds;   /* the sight test */
	double xatlas_seconds;  /* the charts and every packing */
	double light_seconds;   /* includes the three steps below and the compression */
	double bounce_seconds;  /* the bounce */
	double sky_seconds;     /* doesn't include the denoising */
	double denoise_seconds; /* the denoising */
	uint32_t emitters;
	uint32_t static_emitters, lamp_groups, screens;
	uint32_t animated_materials; /* the materials with lamp groups */
	/* Flipbook frames missing from their library. */
	uint32_t missing_frames;
	uint64_t light_rays;
	uint64_t bounce_rays, sky_rays;
	/* The share of the eye's directions that see a cockpit surface's front
	 * face, or -1 without an eye. */
	double surface_share;
	uint32_t head_positions;
	uint32_t triangles; /* the triangles with texels */
	uint32_t charts;
	uint32_t width, height;
	float texel;     /* the base texel size, after any growth */
	uint32_t texels; /* the texels whose centre is inside a triangle */
	uint32_t tiles;
	uint32_t entries;    /* the (tile, emitter) pairs with light */
	uint64_t data_bytes; /* the size of the baked light in the unpacked block */
	size_t block_size;   /* the size of the block in the GLB, packed */
} AeronEmissiveLightReport;

typedef enum AeronEmissiveLightResult {
	AERON_EMISSIVE_LIGHT_FAILED,
	/* The model root has no `emissiveLight` key: nothing to do. */
	AERON_EMISSIVE_LIGHT_NOT_WANTED,
	/* No surface gets light, so the model has no block. */
	AERON_EMISSIVE_LIGHT_EMPTY,
	AERON_EMISSIVE_LIGHT_BAKED,
} AeronEmissiveLightResult;

/* Version number of the bake's output. Raise it when a change, including to
 * the denoiser or the block format, changes the light baked for the same
 * model. The mod importer then bakes the models again instead of reusing
 * the light from the previous import. */
#define EMISSIVE_LIGHT_BAKE_VERSION 7

/* Hashes the `size` bytes of the denoiser's weights file, for the bakes'
 * keys. */
void aeron_emissive_light_denoiser_hash(const void* denoiser, size_t size, uint64_t hash[2]);

/* Computes the key of a bake of the cooked GLB `glb`. It doesn't need a
 * GPU, so the caller can look for a stored bake before it opens one. It
 * hashes the model's `sourceHash` (cooked_glb.h), the hints, the samples,
 * `force`, `denoiser_hash` (aeron_emissive_light_denoiser_hash) and
 * EMISSIVE_LIGHT_BAKE_VERSION. When the hints
 * have the craft model's `sourceHash`, it hashes that instead of the eye
 * and the parts. The key then only depends on file contents and constants,
 * so every machine computes the same key for the same model of the same
 * mod. A model without a `sourceHash` gets a hash of the model's bytes and
 * of the effect library files that it names instead. That key differs
 * between machines.
 * Two bakes with the same key give the same light. Returns false if the
 * GLB can't be parsed or a file can't be read. */
bool aeron_emissive_light_input_hash(const uint64_t denoiser_hash[2], const uint8_t* glb, size_t size,
									 const char* effects_dir, const AeronEmissiveLightHints* hints,
									 const AeronEmissiveLightSamples* samples, bool force, uint64_t hash[2]);

/* Bakes the emissive light of the cooked GLB `glb` on `gpu`, which can't be
 * NULL, and on up to `jobs` threads. `effects_dir`, which may be NULL, is the
 * folder of the effect libraries that the materials use. `samples` may be
 * NULL for the default samples. With `force`, a
 * model without the `emissiveLight` key is baked with the default settings.
 * An old block is replaced. On AERON_EMISSIVE_LIGHT_EMPTY and
 * AERON_EMISSIVE_LIGHT_BAKED, *out is the new GLB, which the caller frees.
 * Messages go to the tool log. */
AeronEmissiveLightResult aeron_gltf_cook_emissive_light(const uint8_t* glb, size_t size,
														const char* effects_dir,
														const AeronEmissiveLightHints* hints,
														const AeronEmissiveLightSamples* samples, int jobs,
														AeronEmissiveLightGpu* gpu, bool force, uint8_t** out,
														size_t* out_size, AeronEmissiveLightReport* report);

/* These two functions do this bake's part of baked_light.h, which is what
 * callers use. They are light_block_extract and light_block_attach
 * (light_block.h) for this bake's block, which has no marker.
 *
 * aeron_gltf_cook_emissive_light_extract makes the light pack of the model
 * `glb` that the bake wrote. The pack holds the model's block. A model
 * without a block gives a pack that says that the bake found no light. It
 * refuses a block that comes from another bake. The caller frees *pack.
 *
 * aeron_gltf_cook_emissive_light_attach writes a pack's block into the
 * cooked GLB `glb`, with the steps that the bake ends with. The pack is
 * refused when it isn't an emissive light bake's, when the model has the
 * block of another bake, or when the pack's block doesn't fit the model.
 * The caller frees *out.
 *
 * Both return false with the reason in `error`. */
bool aeron_gltf_cook_emissive_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2],
											uint8_t** pack, size_t* pack_size, char* error,
											size_t error_size);
bool aeron_gltf_cook_emissive_light_attach(const uint8_t* glb, size_t size, const uint8_t* pack,
										   size_t pack_size, const uint64_t* key, uint8_t** out,
										   size_t* out_size, char* error, size_t error_size);

/* Writes the cooked GLB `glb` without its emissive light to *out, which the
 * caller frees. *removed says whether it had one. The block of another bake
 * stays. Returns false with the reason in `error`. */
bool aeron_gltf_cook_remove_emissive_light(const uint8_t* glb, size_t size, uint8_t** out, size_t* out_size,
										   bool* removed, char* error, size_t error_size);

#endif
