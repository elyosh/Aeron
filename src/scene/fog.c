/* Fog (AeronScene_SetFog): the values the shaders read, and the volume
 * (AeronScene_SetFogQuality). The shaders are in scene_fog.hlsli; the pass
 * over the sky is in scene3d.c.
 *
 * The fog has the same density everywhere and ends where it hides `sky` of
 * the sky. The clumps are a separate layer: their density adds to the
 * fog's, within their own range, and changes nothing about the fog.
 *
 * The volume is filled for each view by two compute passes:
 * scene_fog_light.comp lights each cell and finds how much clump it holds,
 * and scene_fog_integrate.comp adds the cells up along each column, from
 * the camera, with the fog. With clumps, each frame samples the cell at
 * another depth and blends it with the previous frame's, found where the
 * same point of the world was. The point lights light the cells through the
 * clusters built for the view (clustered_lights.c), so the volume is built
 * after them. */

#include "internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ln(20): a surface at the visibility distance keeps 5% of its light. */
#define FOG_LN_20 2.99573227f
#define FOG_PI 3.14159265f
/* The specular cube's mip that the fog reads, as a share of its mip chain:
 * close to the end, so the fog has the sky's colours but none of its
 * detail. */
#define FOG_SKY_BLUR 0.85f
/* The volume's range over the depth of its first slice boundary. The
 * boundaries past it grow by the same factor: with 64 slices, each is about
 * 13% deeper than the one before. */
#define FOG_VOLUME_DEPTH_RATIO 2048.0f
/* How much of this frame's cells goes into the result when the previous
 * frame's can be used: the blend averages about 8 frames, as many as the
 * depth samples take to cover a cell (fog_jitter). */
#define FOG_HISTORY_WEIGHT 0.125f
/* The cells of a column that each thread of the light pass does
 * (scene_fog_light.comp FOG_CELLS). It divides both qualities' depths. */
#define FOG_LIGHT_CELLS 8u
/* The noise that makes the clumps tiles a cube FOG_NOISE_SIZE texels
 * across, which holds FOG_NOISE_FEATURES large clumps along each side. */
#define FOG_NOISE_SIZE 64
#define FOG_NOISE_FEATURES 4
/* Half the width of a clump's edge, in noise values, as a share of the
 * coverage (or of the clear space when it is smaller), up to 0.1. With a
 * fixed width, the edges of sparse clumps would fill more space than the
 * clumps. */
#define FOG_CLOUD_EDGE 0.5f
#define FOG_CLOUD_EDGE_MAX 0.1f

static void fog_cloud_edges(float coverage, float edges[2]);

static int g_fog_quality = 2;

void AeronScene_SetFogQuality(int quality) { g_fog_quality = quality < 0 ? 0 : (quality > 2 ? 2 : quality); }

int AeronScene_FogQuality(void) { return g_fog_quality; }

static float fog_clamp01(float value) { return value > 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f; }

/* Where the volume's fog ends, from the camera: the range, pushed out by
 * the fog that the clear space around the camera removes (`start`, over
 * which the density rises from 0 to full). The fog in front of the sky then
 * adds up to the range's, as in the formula. 0 when the fog has no end. */
static float fog_volume_end(const AeronScene3D* s) {
	const float range = s->fog_range;
	if (!(range > 0.0f)) {
		return 0.0f;
	}
	const float start = s->fog.start > 0.0f ? s->fog.start : 0.0f;
	return range >= 0.5f * start ? range + 0.5f * start : sqrtf(2.0f * start * range);
}

void AeronScene_SetFog(AeronScene3D* s, const AeronSceneFogDesc* fog) {
	if (!s) {
		return;
	}
	s->fog_set = 0;
	if (!fog || !(fog->visibility > 0.0f) || !isfinite(fog->visibility)) {
		return;
	}
	s->fog         = *fog;
	s->fog_set     = 1;
	s->fog_density = FOG_LN_20 / fog->visibility;
	/* The fog ends where it hides `sky` of the sky. */
	const float sky = s->fog.sky > 0.001f ? s->fog.sky : 0.001f;
	if (sky < 1.0f) {
		s->fog_range       = logf(1.0f / (1.0f - sky)) / s->fog_density;
		s->fog_sky_opacity = sky;
	} else {
		s->fog_range       = 0.0f;
		s->fog_sky_opacity = 1.0f;
	}
	/* `clouds_opacity` is what `clouds_size` of clump hides, on top of the
	 * fog. */
	s->fog.clouds_coverage = fog_clamp01(fog->clouds_coverage);
	s->fog.clouds_detail   = fog_clamp01(fog->clouds_detail);
	s->fog_cloud_extra     = 0.0f;
	if (fog->clouds_size > 0.0f && fog->clouds_opacity > 0.0f && fog->clouds_range > 0.0f &&
		isfinite(fog->clouds_range)) {
		s->fog_cloud_extra = -logf(1.0f - fminf(fog->clouds_opacity, 0.9999f)) / fog->clouds_size;
	} else {
		s->fog.clouds_size = 0.0f;
	}
}

void AeronSceneInternal_FogGPU(const AeronScene3D* s, AeronSceneFogGPU* out) {
	memset(out, 0, sizeof *out);
	if (!s->fog_set) {
		return;
	}
	const AeronSceneFogDesc* f = &s->fog;
	/* Without a specular cube there is no sky to read: the fog then has its
	 * own colour, as in the shaders without an environment. */
	const AeronScenePbrEnvironment* e   = &s->pbr_environment;
	const int                       sky = f->color_from_sky && f->sky_radiance_scale > 0.0f &&
						s->pbr_environment_set && e->specular && e->specular_mip_count > 0;
	out->params[0] = s->fog_density;
	out->params[1] = s->fog_sky_opacity;
	out->params[2] = sky ? f->sky_radiance_scale : 0.0f;
	out->params[3] = sky ? FOG_SKY_BLUR * (float)(e->specular_mip_count - 1) : 0.0f;
	memcpy(out->color, f->color, sizeof f->color);
	out->sun_direction[3] = s->fog_range;
	const float length = sqrtf(f->sun_direction[0] * f->sun_direction[0] +
							   f->sun_direction[1] * f->sun_direction[1] +
							   f->sun_direction[2] * f->sun_direction[2]);
	if (f->sun_glow > 0.0f && length > 1e-6f) {
		out->color[3] = f->sun_glow;
		for (int c = 0; c < 3; ++c) {
			out->sun_direction[c] = f->sun_direction[c] / length;
			out->sun_color[c]     = f->sun_color[c];
		}
	}
	if (s->fog_volume_active) {
		const AeronSceneCamera* c = &s->camera;
		float                   rows[9];
		AeronSceneInternal_QuatToMat3(c->ori, rows);
		/* Up to where the fog ends, or without an end its visibility, and
		 * the clumps' range. */
		float range = s->fog_range > 0.0f ? fog_volume_end(s) : f->visibility;
		if (f->clouds_size > 0.0f && f->clouds_range > range) {
			range = f->clouds_range;
		}
		const float first = range / FOG_VOLUME_DEPTH_RATIO;
		memcpy(out->volume_origin, c->pos, 3 * sizeof(float));
		out->volume_origin[3] = range;
		memcpy(out->volume_right, &rows[0], 3 * sizeof(float));
		memcpy(out->volume_down, &rows[3], 3 * sizeof(float));
		memcpy(out->volume_forward, &rows[6], 3 * sizeof(float));
		out->volume_right[3]   = 1.0f / tanf(c->h_half_rad);
		out->volume_down[3]    = 1.0f / tanf(c->v_half_rad);
		out->volume_forward[3] = first;
		out->volume_grid[0]    = c->proj_x_offset;
		out->volume_grid[1]    = c->proj_y_offset;
		out->volume_grid[2]    = (float)(s->fog_volume_dims[2] - 1u) / logf(FOG_VOLUME_DEPTH_RATIO);
		/* Past the volume: the fog without an end, or nothing. */
		out->volume_grid[3] = s->fog_range > 0.0f ? 0.0f : s->fog_density;
		for (int axis = 0; axis < 3; ++axis) {
			out->volume_size[axis] = (float)s->fog_volume_dims[axis];
		}
	}
}

void AeronSceneInternal_FogCamera(const AeronScene3D* s, float out[4]) {
	memcpy(out, s->camera.pos, 3 * sizeof(float));
	out[3] = s->fog_set ? s->fog_density : 0.0f;
}

int AeronSceneInternal_FogCoversSky(const AeronScene3D* s) {
	return s->fog_set && (s->fog_sky_opacity > 0.0f || (s->fog_volume_active && s->fog.clouds_size > 0.0f));
}

float AeronSceneInternal_SkyFogTransmittance(const AeronScene3D* s) {
	return s->fog_set ? 1.0f - s->fog_sky_opacity : 1.0f;
}

/* The volume's cells for the view being rendered: across and in depth by
 * the quality, down by the view's shape. */
static void fog_volume_dims(const AeronScene3D* s, uint32_t dims[3]) {
	const uint32_t across = g_fog_quality >= 2 ? 160u : 80u;
	const int      width  = s->camera.viewport.width > 0 ? s->camera.viewport.width : s->render_w;
	const int      height = s->camera.viewport.height > 0 ? s->camera.viewport.height : s->render_h;
	uint32_t       down   = across * 9u / 16u;
	if (width > 0 && height > 0) {
		down = (uint32_t)((float)across * (float)height / (float)width + 0.5f);
	}
	dims[0] = across;
	dims[1] = down < 1u ? 1u : (down > 4u * across ? 4u * across : down);
	dims[2] = g_fog_quality >= 2 ? 64u : 32u;
}

/* Where in its cell this frame samples the density, from 0 to 1: the
 * base-2 radical inverse of the frame, which covers the cell evenly every
 * 8 frames. */
static float fog_jitter(uint64_t frame) {
	uint32_t i      = (uint32_t)(frame % 8u) + 1u;
	float    value  = 0.0f;
	float    weight = 0.5f;
	for (; i; i >>= 1, weight *= 0.5f) {
		if (i & 1u)
			value += weight;
	}
	return value;
}

/* ---- The noise ----
 *
 * Fractal gradient noise (three octaves of Perlin noise) that tiles. Its
 * values are then replaced by their rank, so they are spread evenly from 0
 * to 1. A share `coverage` of space is then above 1 - coverage, which is
 * where the clumps are. */

static uint32_t fog_hash(uint32_t x, uint32_t y, uint32_t z) {
	uint32_t h = x * 0x8da6b343u ^ y * 0xd8163841u ^ z * 0xcb1ab31fu;
	h ^= h >> 16;
	h *= 0x7feb352du;
	h ^= h >> 15;
	h *= 0x846ca68bu;
	h ^= h >> 16;
	return h;
}

/* Gradient noise over the unit cube, which it tiles, with `period` lattice
 * cells along each side. */
static float fog_perlin(const float p[3], int period, uint32_t seed) {
	static const float gradients[12][3] = {
		{ 1, 1, 0 },  { -1, 1, 0 },  { 1, -1, 0 }, { -1, -1, 0 }, { 1, 0, 1 },  { -1, 0, 1 },
		{ 1, 0, -1 }, { -1, 0, -1 }, { 0, 1, 1 },  { 0, -1, 1 },  { 0, 1, -1 }, { 0, -1, -1 },
	};
	int   cell[3];
	float f[3], w[3];
	for (int axis = 0; axis < 3; ++axis) {
		const float x = p[axis] * (float)period;
		cell[axis]    = (int)floorf(x);
		f[axis]       = x - (float)cell[axis];
		w[axis]       = f[axis] * f[axis] * f[axis] * (f[axis] * (f[axis] * 6.0f - 15.0f) + 10.0f);
	}
	float corners[8];
	for (int c = 0; c < 8; ++c) {
		const int o[3] = { c & 1, (c >> 1) & 1, (c >> 2) & 1 };
		uint32_t  k[3];
		for (int axis = 0; axis < 3; ++axis) {
			k[axis] = (uint32_t)(((cell[axis] + o[axis]) % period + period) % period);
		}
		const float* g = gradients[fog_hash(k[0] + seed, k[1], k[2]) % 12u];
		corners[c] = g[0] * (f[0] - (float)o[0]) + g[1] * (f[1] - (float)o[1]) + g[2] * (f[2] - (float)o[2]);
	}
	float x[4];
	for (int i = 0; i < 4; ++i) {
		x[i] = corners[2 * i] + (corners[2 * i + 1] - corners[2 * i]) * w[0];
	}
	const float y0 = x[0] + (x[1] - x[0]) * w[1];
	const float y1 = x[2] + (x[3] - x[2]) * w[1];
	return y0 + (y1 - y0) * w[2];
}

typedef struct FogNoiseRank {
	float    value;
	uint32_t index;
} FogNoiseRank;

static int fog_noise_compare(const void* a, const void* b) {
	const float x = ((const FogNoiseRank*)a)->value;
	const float y = ((const FogNoiseRank*)b)->value;
	return (x > y) - (x < y);
}

static AeronTexture* fog_noise_create(void) {
	const uint32_t count  = FOG_NOISE_SIZE * FOG_NOISE_SIZE * FOG_NOISE_SIZE;
	FogNoiseRank*  ranks  = (FogNoiseRank*)malloc(count * sizeof *ranks);
	uint8_t*       texels = (uint8_t*)malloc(count);
	AeronTexture*  noise  = NULL;
	if (ranks && texels) {
		for (uint32_t i = 0; i < count; ++i) {
			const float p[3]  = { ((float)(i % FOG_NOISE_SIZE) + 0.5f) / FOG_NOISE_SIZE,
								  ((float)(i / FOG_NOISE_SIZE % FOG_NOISE_SIZE) + 0.5f) / FOG_NOISE_SIZE,
								  ((float)(i / (FOG_NOISE_SIZE * FOG_NOISE_SIZE)) + 0.5f) / FOG_NOISE_SIZE };
			float       value = 0.0f, amplitude = 1.0f;
			for (int octave = 0; octave < 3; ++octave, amplitude *= 0.5f) {
				value += amplitude * fog_perlin(p, FOG_NOISE_FEATURES << octave, (uint32_t)octave * 7919u);
			}
			ranks[i] = (FogNoiseRank) { value, i };
		}
		qsort(ranks, count, sizeof *ranks, fog_noise_compare);
		for (uint32_t r = 0; r < count; ++r) {
			texels[ranks[r].index] = (uint8_t)((r * 255u + (count - 1u) / 2u) / (count - 1u));
		}
		noise = Aeron_CreateTexture(&(AeronTextureDesc) {
			.width      = FOG_NOISE_SIZE,
			.height     = FOG_NOISE_SIZE,
			.mip_count  = 1,
			.format     = AERON_TEXTURE_FORMAT_R8_UNORM,
			.usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
			.depth      = FOG_NOISE_SIZE,
			.debug_name = "scene.fog_noise",
		});
		if (noise && !Aeron_UploadTextureData(&(AeronTextureUploadDesc) {
						 .texture  = noise,
						 .width    = FOG_NOISE_SIZE,
						 .height   = FOG_NOISE_SIZE,
						 .raw_data = texels,
						 .raw_size = count,
						 .depth    = FOG_NOISE_SIZE,
					 })) {
			Aeron_DestroyTexture(noise);
			noise = NULL;
		}
	}
	free(ranks);
	free(texels);
	return noise;
}

/* The noise values over which a clump's edge goes from the clear density to
 * the clump's (scene_fog_light.comp cloud_density). With no coverage or full
 * coverage, the edges are out of the noise's reach. */
static void fog_cloud_edges(float coverage, float edges[2]) {
	if (coverage <= 0.0f) {
		edges[0] = 2.0f;
		edges[1] = 3.0f;
	} else if (coverage >= 1.0f) {
		edges[0] = -3.0f;
		edges[1] = -2.0f;
	} else {
		const float smaller = coverage < 1.0f - coverage ? coverage : 1.0f - coverage;
		const float edge    = fminf(FOG_CLOUD_EDGE * smaller, FOG_CLOUD_EDGE_MAX);
		edges[0]            = 1.0f - coverage - edge;
		edges[1]            = 1.0f - coverage + edge;
	}
}

/* ---- The volume ---- */

static AeronTexture* fog_volume_texture(const uint32_t dims[3], uint32_t usage, const char* name) {
	return Aeron_CreateTexture(&(AeronTextureDesc) {
		.width      = (int)dims[0],
		.height     = (int)dims[1],
		.mip_count  = 1,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = usage,
		.depth      = (int)dims[2],
		.debug_name = name,
	});
}

static void fog_history_release(AeronSceneFogHistory* h) {
	Aeron_DestroyTexture(h->lit[0]);
	Aeron_DestroyTexture(h->lit[1]);
	memset(h, 0, sizeof *h);
}

static void fog_volume_release_textures(AeronScene3D* s) {
	Aeron_DestroyTexture(s->fog_volume);
	s->fog_volume = NULL;
	memset(s->fog_volume_dims, 0, sizeof s->fog_volume_dims);
	for (int view = 0; view < AERON_MAX_VIEWS; ++view) {
		fog_history_release(&s->fog_history[view]);
	}
}

static int fog_volume_fail(AeronScene3D* s, const char* what) {
	Aeron_LogWarn("aeron.scene", "the fog's volume can't be used (%s); the fog uses its formula", what);
	s->fog_volume_failed = 1;
	fog_volume_release_textures(s);
	return 0;
}

/* Makes the pipelines, the noise and the textures for the view being
 * rendered. */
static int fog_volume_ensure(AeronScene3D* s) {
	if (s->fog_volume_failed) {
		return 0;
	}
	if (!s->fog_volume_tried) {
		s->fog_volume_tried    = 1;
		s->fog_light_pipe      = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
			.name                            = "scene_fog_light.comp",
			.sampler_count                   = 3,
			.readonly_storage_buffer_count   = 2,
			.readwrite_storage_texture_count = 1,
			.uniform_buffer_count            = 2,
			.thread_count_x                  = 4,
			.thread_count_y                  = 4,
			.thread_count_z                  = 4,
		});
		s->fog_integrate_pipe  = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
			.name                            = "scene_fog_integrate.comp",
			.readonly_storage_texture_count  = 1,
			.readwrite_storage_texture_count = 1,
			.uniform_buffer_count            = 1,
			.thread_count_x                  = 8,
			.thread_count_y                  = 8,
			.thread_count_z                  = 1,
		});
		s->fog_noise           = fog_noise_create();
		s->fog_noise_sampler   = Aeron_CreateSampler(&(AeronSamplerDesc) {
			.min_filter = AERON_FILTER_LINEAR,
			.mag_filter = AERON_FILTER_LINEAR,
			.mip_filter = AERON_FILTER_NEAREST,
			.address_u  = AERON_ADDRESS_REPEAT,
			.address_v  = AERON_ADDRESS_REPEAT,
			.address_w  = AERON_ADDRESS_REPEAT,
		});
		s->fog_history_sampler = Aeron_CreateSampler(&(AeronSamplerDesc) {
			.min_filter = AERON_FILTER_LINEAR,
			.mag_filter = AERON_FILTER_LINEAR,
			.mip_filter = AERON_FILTER_NEAREST,
			.address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
			.address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
		});
	}
	if (!s->fog_light_pipe || !s->fog_integrate_pipe) {
		return fog_volume_fail(s, "its compute shaders didn't load");
	}
	if (!s->fog_noise || !s->fog_noise_sampler || !s->fog_history_sampler) {
		return fog_volume_fail(s, "its noise can't be made");
	}
	uint32_t dims[3];
	fog_volume_dims(s, dims);
	if (!s->fog_volume || memcmp(dims, s->fog_volume_dims, sizeof dims) != 0) {
		Aeron_DestroyTexture(s->fog_volume);
		s->fog_volume = fog_volume_texture(
			dims, AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE | AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ,
			"scene.fog_volume");
		if (!s->fog_volume) {
			return fog_volume_fail(s, "its textures can't be made");
		}
		memcpy(s->fog_volume_dims, dims, sizeof dims);
	}
	AeronSceneFogHistory* h = &s->fog_history[s->current_view];
	if (!h->lit[0] || memcmp(dims, h->dims, sizeof dims) != 0) {
		fog_history_release(h);
		const uint32_t usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ |
							   AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE;
		h->lit[0]            = fog_volume_texture(dims, usage, "scene.fog_volume_lit");
		h->lit[1]            = fog_volume_texture(dims, usage, "scene.fog_volume_lit");
		if (!h->lit[0] || !h->lit[1]) {
			return fog_volume_fail(s, "its textures can't be made");
		}
		memcpy(h->dims, dims, sizeof dims);
	}
	return 1;
}

void AeronSceneFogVolume_Prepare(AeronScene3D* s, int meshes) {
	/* The PBR shaders declare the volume, so something must be bound even
	 * when there is none. */
	if (!s->fog_volume_placeholder) {
		const uint32_t one[3]     = { 1u, 1u, 1u };
		s->fog_volume_placeholder = fog_volume_texture(one, AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ,
													   "scene.fog_volume_placeholder");
		if (!s->fog_volume_placeholder) {
			Aeron_LogError("aeron.scene", "the fog volume's placeholder can't be made");
		}
	}
	s->fog_volume_active = meshes && s->fog_set && g_fog_quality > 0 && fog_volume_ensure(s);
}

/* The light pass's block (scene_fog_light.comp FogVolumeLight). */
typedef struct FogLightUniforms {
	AeronSceneFogGPU fog;
	float            world_to_cube[3][4];
	/* xyz: where the scene's origin is in the noise, in tiles; w: tiles per
	 * world unit (0: no clumps). */
	float clouds_noise[4];
	/* xy: the noise values over which a clump's edge goes from none to
	 * full. */
	float clouds_shape[4];
	/* The detail, the clumps' range in world units, where in its cell this
	 * frame samples, and how much of this frame goes into the result. */
	float clouds_params[4];
	/* xyz: what moves a point into the previous frame's space; w: 1 when
	 * the previous frame can be read. */
	float            history_shift[4];
	AeronSceneFogGPU history;
	/* x: how much the point lights light the fog, with the phase. */
	float lights_params[4];
} FogLightUniforms;

void AeronSceneFogVolume_Build(AeronScene3D* s, AeronCommandBuffer* cmd) {
	if (!s->fog_volume_active) {
		return;
	}
	if (!s->point_light_buffer || !s->cluster_data_buffer) {
		s->fog_volume_active = 0;
		return;
	}
	const AeronSceneFogDesc* f      = &s->fog;
	AeronSceneFogHistory*    h      = &s->fog_history[s->current_view];
	const uint32_t*          dims   = s->fog_volume_dims;
	const int                write  = 1 - h->read;
	const int                clouds = f->clouds_size > 0.0f;

	FogLightUniforms light;
	memset(&light, 0, sizeof light);
	AeronSceneInternal_FogGPU(s, &light.fog);
	const int specular = s->pbr_environment_set && s->pbr_environment.specular;
	if (specular) {
		for (int row = 0; row < 3; ++row) {
			for (int col = 0; col < 3; ++col) {
				light.world_to_cube[row][col] = s->pbr_environment.world_to_local[row * 3 + col];
			}
		}
	}
	light.clouds_params[2] = 0.5f;
	light.clouds_params[3] = 1.0f;
	/* The fog scatters the lights' light evenly in all directions. */
	light.lights_params[0] = f->lights > 0.0f ? f->lights / (4.0f * FOG_PI) : 0.0f;
	if (clouds) {
		const double tile = (double)f->clouds_size * FOG_NOISE_FEATURES;
		for (int axis = 0; axis < 3; ++axis) {
			const double offset      = (f->world_origin[axis] - (double)f->drift[axis] * f->time) / tile;
			light.clouds_noise[axis] = (float)(offset - floor(offset));
		}
		light.clouds_noise[3]   = (float)(1.0 / tile);
		fog_cloud_edges(f->clouds_coverage, light.clouds_shape);
		light.clouds_params[0] = f->clouds_detail;
		light.clouds_params[1] = f->clouds_range;
		light.clouds_params[2] = fog_jitter(s->ao_frame);
		if (h->clouds && h->frame + 1u == s->ao_frame) {
			light.history = h->mapping;
			for (int axis = 0; axis < 3; ++axis) {
				light.history_shift[axis] = (float)((f->world_origin[axis] - h->world_origin[axis]) -
													(double)f->drift[axis] * (f->time - h->time));
			}
			light.history_shift[3] = 1.0f;
			light.clouds_params[3] = FOG_HISTORY_WEIGHT;
		}
	}

	AeronComputeTextureBinding lit  = { h->lit[write], 0, 0, 1 };
	AeronComputePass*          pass = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer      = cmd,
		.write_textures      = &lit,
		.write_texture_count = 1,
		.debug_label         = "Fog volume light",
	});
	if (!pass) {
		s->fog_volume_active = 0;
		return;
	}
	Aeron_BindComputePipeline(pass, s->fog_light_pipe);
	Aeron_BindComputeTextureSampler(
		pass, 0, specular ? s->pbr_environment.specular : AeronSceneInternal_WhiteCubeTexture(),
		specular ? s->pbr_environment.sampler : s->pbr_sampler);
	Aeron_BindComputeTextureSampler(pass, 1, s->fog_noise, s->fog_noise_sampler);
	/* Read only when the history is valid. */
	Aeron_BindComputeTextureSampler(pass, 2, h->lit[h->read], s->fog_history_sampler);
	/* The clusters built for this view; the shader reads nothing when there
	 * are no point lights. */
	Aeron_BindComputeStorageBuffer(pass, 0, s->point_light_buffer);
	Aeron_BindComputeStorageBuffer(pass, 1, s->cluster_data_buffer);
	Aeron_BindComputeUniformData(pass, 0, &light, sizeof light);
	Aeron_BindComputeUniformData(pass, 1, &s->cluster_uniform, sizeof s->cluster_uniform);
	/* Each thread does FOG_LIGHT_CELLS cells of a column. */
	Aeron_DispatchCompute(pass, (dims[0] + 3u) / 4u, (dims[1] + 3u) / 4u,
						  (dims[2] / FOG_LIGHT_CELLS + 3u) / 4u);
	Aeron_EndComputePass(pass);

	struct {
		AeronSceneFogGPU fog;
		/* The clear space around the camera, where the fog ends (0: no end),
		 * and the density inside a clump on top of the fog, in world units. */
		float params[4];
	} integrate;

	memset(&integrate, 0, sizeof integrate);
	integrate.fog       = light.fog;
	integrate.params[0] = f->start > 0.0f ? f->start : 0.0f;
	integrate.params[1] = fog_volume_end(s);
	integrate.params[2] = s->fog_cloud_extra;

	AeronComputeTextureBinding volume = { s->fog_volume, 0, 0, 1 };
	pass                              = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer      = cmd,
		.write_textures      = &volume,
		.write_texture_count = 1,
		.debug_label         = "Fog volume integration",
	});
	if (!pass) {
		s->fog_volume_active = 0;
		return;
	}
	Aeron_BindComputePipeline(pass, s->fog_integrate_pipe);
	Aeron_BindComputeStorageTexture(pass, 0, h->lit[write]);
	Aeron_BindComputeUniformData(pass, 0, &integrate, sizeof integrate);
	Aeron_DispatchCompute(pass, (dims[0] + 7u) / 8u, (dims[1] + 7u) / 8u, 1u);
	Aeron_EndComputePass(pass);

	h->read    = write;
	h->frame   = s->ao_frame;
	h->clouds  = clouds;
	h->mapping = light.fog;
	memcpy(h->world_origin, f->world_origin, sizeof h->world_origin);
	h->time = f->time;
}

void AeronSceneFogVolume_Bind(const AeronScene3D* s, AeronRenderPass* pass) {
	AeronTexture* texture = s->fog_volume_active ? s->fog_volume : s->fog_volume_placeholder;
	if (texture) {
		Aeron_BindStorageTexture(pass, AERON_SHADER_STAGE_FRAGMENT, 0, texture);
	}
}

void AeronSceneFogVolume_Release(AeronScene3D* s) {
	fog_volume_release_textures(s);
	Aeron_DestroyTexture(s->fog_volume_placeholder);
	Aeron_DestroyTexture(s->fog_noise);
	Aeron_DestroySampler(s->fog_noise_sampler);
	Aeron_DestroySampler(s->fog_history_sampler);
	Aeron_DestroyComputePipeline(s->fog_light_pipe);
	Aeron_DestroyComputePipeline(s->fog_integrate_pipe);
	s->fog_volume_placeholder = NULL;
	s->fog_noise              = NULL;
	s->fog_noise_sampler      = NULL;
	s->fog_history_sampler    = NULL;
	s->fog_light_pipe         = NULL;
	s->fog_integrate_pipe     = NULL;
	s->fog_volume_tried       = 0;
	s->fog_volume_failed      = 0;
	s->fog_volume_active      = 0;
}
