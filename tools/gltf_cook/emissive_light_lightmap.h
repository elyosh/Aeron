#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_LIGHTMAP_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_LIGHTMAP_H

/* The lightmap of the emissive light bake: the triangles that an emitter
 * can reach, the lightmap's texels and tiles, the emitters that reach each
 * tile, and the light that each of them gives each texel. */

#include "emissive_light.h"
#include "emissive_light_emitters.h"
#include "emissive_light_trace.h"

#include "aeron/asset/flight_emissive_light.h"

#include <stdbool.h>
#include <stdint.h>

/* An emitter whose light can't reach this, in irradiance / pi, doesn't
 * reach the triangle or the tile. The light of the X-wing's cockpit is about
 * 0.1 on the surfaces away from its lamps. */
#define EMISSIVE_LIGHT_THRESHOLD 0.00005f
/* An emitter's light in a tile is left out when, at every texel of the
 * tile, it gives less than this share of the texel's light, with every
 * emitter at its brightest. */
#define EMISSIVE_LIGHT_SHARE 0.001f

/* The open space of an interior, as a grid of voxels. */
typedef struct EmissiveOpenSpace {
	float min[3]; /* the corner of voxel (0, 0, 0) */
	float voxel;  /* the side of a voxel, in metres */
	int32_t size[3];
	const uint8_t* open; /* 1 when open: open[(z * size[1] + y) * size[0] + x] */
} EmissiveOpenSpace;

typedef struct EmissiveLightmapInput {
	const AeronGltfModel* render;
	const EmissiveTracer* tracer;
	const EmissiveEmitters* emitters;
	/* Per level-0 triangle: its optional part slot, its texel scale k (its
	 * texels are 2^k times the base size) and its chart, or -1. */
	const uint8_t* parts;
	const uint8_t* scales;
	const int32_t* charts;
	/* The model's atlases, for the colour of the surfaces that the bounce
	 * reflects off. */
	ModelTexels* texels;
	float texel; /* the size of the texels of scale 0, in metres */
	/* Every tile takes every emitter, without the test of the emitter's
	 * reach (emissive_emitter_bound). For an emitter that lights the whole
	 * model, the test would only cost time. */
	bool reach_all;
	/* The open space of the interior, or NULL. With it, the bake treats the
	 * texels that the interior can't see like sealed texels. */
	const EmissiveOpenSpace* open;
	int jobs;
	AeronEmissiveLightGpu* gpu;
} EmissiveLightmapInput;

/* The reach test: clears wanted[t] for each triangle that no emitter can
 * reach, by the bound of its light at the triangle's box
 * (emissive_emitter_bound), with nothing in the way. Only `render`,
 * `emitters`, `texel` and `jobs` of the input are used. */
void emissive_reach_test(const EmissiveLightmapInput* input, uint8_t* wanted);

typedef struct EmissiveLightmap EmissiveLightmap;

/* Lays out the texels of `light`, whose size and corner UVs must be set,
 * and lists its tiles. Every texel that bilinear filtering on a triangle
 * reads gets light: at its centre when a triangle holds the centre (the
 * first one when two overlap), else at the nearest point of the first
 * triangle that reads it. A tile is listed when one of its texels is read. Then finds
 * the emitters that reach each tile. The input must stay alive until the
 * lightmap is freed. Returns NULL when out of memory. */
EmissiveLightmap* emissive_lightmap_layout(const EmissiveLightmapInput* input,
										   AeronFlightEmissiveLight* light);
void emissive_lightmap_free(EmissiveLightmap* lightmap);

/* Calls `visit` for each texel that bilinear filtering reads on the
 * triangle with the corner UVs `uv` (as in
 * AeronFlightEmissiveLight.corner_uvs) in a lightmap of width x height
 * texels. `texel` is y * width + x. This is the test that the layout uses. */
void emissive_lightmap_triangle_texels(const uint32_t uv[3], uint32_t width, uint32_t height,
									   void (*visit)(void* context, size_t texel), void* context);

/* Returns the number of texels that get light. */
uint32_t emissive_lightmap_texel_count(const EmissiveLightmap* lightmap);
/* An upper bound of the compressed light's size, in bytes: the size if
 * every emitter that reaches a tile gives it light. */
uint64_t emissive_lightmap_data_estimate(const EmissiveLightmap* lightmap);

typedef struct EmissiveLightmapReport {
	uint64_t rays;
	uint64_t bounce_rays, sky_rays;
	uint32_t entries;
	double bounce_seconds; /* the bounce's rays and their light, and the hot sources' light step */
	double sky_seconds;    /* doesn't include the denoising */
	double denoise_seconds;
} EmissiveLightmapReport;

/* Sets used[i] for each tile i of `light`: bit k is set when a triangle
 * reads texel k of the tile, as emissive_compress takes it. */
void emissive_lightmap_used(const EmissiveLightmap* lightmap, const AeronFlightEmissiveLight* light,
							uint64_t* used);

/* Bakes the light of each emitter that reaches each tile on the GPU, with
 * `samples` samples per texel and `hot_samples` for the hot sources (0 for
 * the defaults, EMISSIVE_LIGHT_SAMPLES and EMISSIVE_LIGHT_HOT_SAMPLES), adds
 * the light that the lit surfaces reflect once (the bounce), and removes
 * the noise with the denoiser. Texels that no light can reach take the light
 * of a nearest texel that light reaches (sealed texels). Then writes the
 * entries of `light` and their compressed light. Returns false, with a
 * message in the tool log, when out of memory or when the GPU has no room
 * for the bake. */
bool emissive_lightmap_bake(EmissiveLightmap* lightmap, AeronFlightEmissiveLight* light, uint32_t samples,
							uint32_t hot_samples, EmissiveLightmapReport* report);

/* Bakes the light for the interior and ship light bakes, like
 * emissive_lightmap_bake, but with `bounces` bounces. Each bounce is the
 * light that the one before it reflects. `hot_samples` can be 0 for the
 * default. Writes each texel's light, irradiance / pi in RGB, to
 * rgb[3 * (y * width + x)], and 0 for the texels that no triangle reads.
 * With `sky`, it also writes each texel's sky visibility to
 * sky[y * width + x]. This is the share of the sky's light that reaches the
 * texel, from 0 to 1, or -1 for a texel that no triangle reads. Without
 * emitters, the light is 0 everywhere and the bake only finds the sky
 * visibility. Every emitter must be static, as EmissiveEmitterInput.average
 * makes them. Returns false, with a message in the tool log, when out of
 * memory or when the GPU has no room for the bake. */
bool emissive_lightmap_bake_rgb(EmissiveLightmap* lightmap, const AeronFlightEmissiveLight* light,
								uint32_t samples, uint32_t hot_samples, uint32_t bounces, float* rgb,
								float* sky, EmissiveLightmapReport* report);

#endif
