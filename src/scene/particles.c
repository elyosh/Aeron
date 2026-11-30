/*
 * Particles (aeron/scene/particles.h): small lit sprites drawn from rings of
 * birth records.
 *
 * A ring keeps a copy of its records on the CPU, the time each one dies, and
 * the slots written since its last upload. The records from the oldest one
 * still alive to the newest are drawn; the oldest moves on as particles die,
 * so a ring that empties costs nothing. The first birth after the ring was
 * empty sets its epoch, and records keep their times as floats from it.
 *
 * Once per frame (AeronScene_PrepareFrame), each ring of the frame uploads
 * the records written since the last frame, in one copy pass, in two pieces
 * when they wrap. Then for each view:
 *   - the depth prepass stamps the motion of the particles where they're at
 *     least half opaque (scene_particles_vel.vert/.frag);
 *   - after the six-way sprites, every ring is drawn into two images at the
 *     viewport's size, with weighted blended order-independent transparency
 *     (scene_particles.vert/.frag): the sum of each particle's colour and
 *     opacity times its weight, and the share of the light that the
 *     particles hide, 1 − the product of (1 − opacity);
 *   - in the forward pass, before the overlay billboards, the composite
 *     blends their weighted mean colour over the scene, as much as they hide
 *     (scene_particles_composite.frag).
 */

#include "sixway_internal.h"

#include "aeron/log.h"
#include "aeron/scene/particles.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PART_LOG "aeron.particles"
/* The blend weighs a particle by `reference` / its distance, kept between 1/8 and 8, so that the nearer
 * particles count more in the mean colour. The reference is this many times the near plane. */
#define WEIGHT_REFERENCE_NEAR 1000.0f

/* ParticleRecord in scene_particles.hlsli: 80 bytes. Halves are IEEE half floats, the first in the low 16 bits. */
typedef struct PartRecordGPU {
	/* xyz where it's born, relative to the ring's origin; w when, in seconds from the ring's epoch */
	float born[4];
	/* xyz its velocity at birth; w its lifetime */
	float velocity[4];
	/* xyz its acceleration; w its drag */
	float motion[4];
	/* halves: size start | end, size power | roll, roll rate | stretch, opacity start | end */
	uint32_t look_a[4];
	/* halves: fire start | end, flipbook time | speed; z 1 when mirrored; w unused */
	uint32_t look_b[4];
} PartRecordGPU;

typedef char PartRecordSize[sizeof(PartRecordGPU) == 80 ? 1 : -1];

struct AeronParticleRing {
	const AeronSixwayEffectAsset* asset;
	uint32_t                      capacity;
	AeronBuffer*                  buffer;
	PartRecordGPU*                records;
	/* when each slot's particle dies, in seconds from the epoch */
	float* death;
	double epoch;
	/* the slots that may be alive: `count` of them from `oldest`; the next birth goes after them */
	uint32_t oldest, count;
	/* the slots written since the last upload: `dirty_count` of them from `dirty_first` */
	uint32_t dirty_first, dirty_count;
};

/* ---- the GPU blocks ---- */

/* ParticlesVS in scene_particles.hlsli, for both vertex shaders */
typedef struct PartVS {
	float view_proj[16], unjittered_view_proj[16], prev_view_proj[16];
	/* x 1 when the motion vectors include the camera's; y the previous frame's time, from the ring's epoch */
	float params[4];
	float camera[4];
	float camera_right[4], camera_up[4], camera_forward[4];
	/* xyz the ring's origin in the scene; w now, from the ring's epoch */
	float origin[4];
	/* x the first slot drawn, y the ring's capacity, z the flipbook's frames, w the pictures' width in pixels */
	float ring[4];
	/* x from, y to, z the last stored frame before `to`, w the stored frame at `from` */
	float loop[4];
	/* x 1 to move the frames along their flow, y 1 to mirror every particle */
	float flags[4];
	float to_sun[4], sun[4];
	/* rgb the environment's radiance to light on a response; w a point light's illuminance to the asset's
	 * units (0: no point lights) */
	float ambient[4];
	float environment_basis[3][4];
} PartVS;

/* ParticlesFS in scene_particles_frag.hlsli, for both fragment shaders */
typedef struct PartFS {
	/* x the pictures' width in pixels, y 1 / the pages' size, z 1 / the flow pages' size, w the motion a stored
	 * 1 is, in the picture's pixels */
	float timing[4];
	/* xyz the camera, w its near plane */
	float camera[4];
	/* xyz the camera's forward direction, w the blend's reference distance */
	float forward[4];
	/* xy the viewport's first render pixel */
	float viewport[4];
	float treatment_weights[4], treatment_range[4], treatment_on[4];
	float smoke_tint[4], fire_tint[4], fire_ramp[4], fire_ramp_stops[AERON_SIXWAY_FIRE_RAMP_MAX][4];
	AeronSceneFogGPU fog;
} PartFS;

typedef char PartVSFits[sizeof(PartVS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];
typedef char PartFSFits[sizeof(PartFS) <= AERON_MAX_UNIFORM_DATA_SIZE ? 1 : -1];

/* A ring of the frame. */
typedef struct PartDraw {
	AeronSceneParticlesDesc    desc;
	AeronSceneSixwayEffectLook look;
	/* this frame: the first slot and the slots drawn, and the times from the ring's epoch */
	uint32_t first, count;
	float    now, before;
} PartDraw;

typedef struct AeronSceneParticlesFx {
	PartDraw list[AERON_SCENE_MAX_PARTICLE_RINGS];
	int      count;
	/* GPU objects, made at the first frame with particles; `failed` turns the particles off for good */
	int                    tried, failed;
	AeronShader *          vs, *fs, *vel_vs, *vel_fs, *quad_vs, *composite_fs;
	AeronGraphicsPipeline *pipe, *vel_pipe, *temporal_vel_pipe, *composite_pipe;
	AeronTextureFormat     composite_format;
	AeronSampleCount       composite_samples;
	AeronSampler *         linear, *point;
	/* the blend's two images: the weighted sums, and the share hidden */
	AeronRenderTarget *accum_rt, *coverage_rt;
	int                w, h;
	/* this view: the rings it draws, and whether they were drawn */
	int shown, drawn;
} AeronSceneParticlesFx;

/* ---- the rings ---- */

/* `f` as an IEEE half float, rounded to the nearest; past the largest half, the largest half. */
static uint32_t to_half(float f) {
	uint32_t bits;
	memcpy(&bits, &f, sizeof bits);
	const uint32_t sign = (bits >> 16) & 0x8000u;
	bits &= 0x7fffffffu;
	if (bits > 0x7f800000u)
		return sign | 0x7e00u;
	if (bits >= 0x477fe000u)
		return sign | 0x7bffu;
	if (bits < 0x38800000u) /* below the smallest normal half: a multiple of 2^-24 */
		return sign | (uint32_t)lrintf(fabsf(f) * 16777216.0f);
	const uint32_t mantissa = bits & 0x7fffffu;
	uint32_t       half     = (((bits >> 23) - 112u) << 10) | (mantissa >> 13);
	const uint32_t rest     = mantissa & 0x1fffu;
	if (rest > 0x1000u || (rest == 0x1000u && (half & 1u)))
		++half;
	return sign | half;
}

/* `low` and `high` as two halves, `low` in the low 16 bits. */
static uint32_t pack_halves(float low, float high) { return to_half(low) | (to_half(high) << 16); }

AeronParticleRing* AeronParticleRing_Create(const AeronSixwayEffectAsset* asset, uint32_t capacity) {
	if (!asset || !asset->frame_table || capacity == 0 || capacity > AERON_PARTICLE_RING_MAX) {
		Aeron_LogError(PART_LOG, "a ring needs a flipbook and 1 to %d particles", AERON_PARTICLE_RING_MAX);
		return NULL;
	}
	AeronParticleRing* ring = calloc(1, sizeof *ring);
	if (!ring)
		return NULL;
	ring->asset    = asset;
	ring->capacity = capacity;
	ring->records  = calloc(capacity, sizeof *ring->records);
	ring->death    = calloc(capacity, sizeof *ring->death);
	ring->buffer   = Aeron_CreateBuffer(&(AeronBufferDesc) { .size         = capacity * (uint32_t)sizeof(PartRecordGPU),
															   .usage        = AERON_BUFFER_USAGE_STORAGE,
															   .memory_usage = AERON_MEMORY_USAGE_GPU_ONLY,
															   .debug_name   = "particle ring" });
	if (!ring->records || !ring->death || !ring->buffer) {
		Aeron_LogError(PART_LOG, "a ring of %u particles can't be made", capacity);
		AeronParticleRing_Destroy(ring);
		return NULL;
	}
	return ring;
}

void AeronParticleRing_Destroy(AeronParticleRing* ring) {
	if (!ring)
		return;
	if (ring->buffer)
		Aeron_DestroyBuffer(ring->buffer);
	free(ring->records);
	free(ring->death);
	free(ring);
}

void AeronParticleRing_Clear(AeronParticleRing* ring) {
	if (ring)
		ring->oldest = ring->count = ring->dirty_count = 0;
}

/* Drops the oldest particles that are dead at `now` (from the epoch), up to the first one still alive. */
static void ring_prune(AeronParticleRing* ring, float now) {
	while (ring->count > 0 && ring->death[ring->oldest] <= now) {
		ring->oldest = (ring->oldest + 1) % ring->capacity;
		--ring->count;
	}
}

static int birth_valid(const AeronParticleBirth* birth) {
	const float values[] = { birth->position[0],     birth->position[1],     birth->position[2],
							 birth->velocity[0],     birth->velocity[1],     birth->velocity[2],
							 birth->acceleration[0], birth->acceleration[1], birth->acceleration[2],
							 birth->drag,            birth->opacity_start,   birth->opacity_end,
							 birth->fire_start,      birth->fire_end,        birth->roll,
							 birth->roll_rate,       birth->stretch,         birth->flipbook_time,
							 birth->flipbook_speed };
	for (size_t i = 0; i < sizeof values / sizeof values[0]; ++i)
		if (!isfinite(values[i]))
			return 0;
	return isfinite(birth->time) && birth->lifetime > 0.0f && isfinite(birth->lifetime) && birth->size_start > 0.0f &&
		   birth->size_end > 0.0f && isfinite(birth->size_start) && isfinite(birth->size_end) &&
		   birth->size_power > 0.0f && isfinite(birth->size_power) && birth->drag >= 0.0f && birth->stretch >= 0.0f;
}

int AeronParticleRing_Add(AeronParticleRing* ring, const AeronParticleBirth* births, uint32_t count) {
	if (!ring || (count > 0 && !births))
		return 0;
	for (uint32_t i = 0; i < count; ++i)
		if (!birth_valid(&births[i]))
			return 0;
	for (uint32_t i = 0; i < count; ++i) {
		const AeronParticleBirth* birth = &births[i];
		ring_prune(ring, (float)(birth->time - ring->epoch));
		if (ring->count == 0)
			ring->epoch = birth->time;
		const uint32_t slot = (ring->oldest + ring->count) % ring->capacity;
		if (ring->count == ring->capacity)
			ring->oldest = (ring->oldest + 1) % ring->capacity;
		else
			++ring->count;
		PartRecordGPU* record = &ring->records[slot];
		const float    born   = (float)(birth->time - ring->epoch);
		for (int t = 0; t < 3; ++t) {
			record->born[t]     = birth->position[t];
			record->velocity[t] = birth->velocity[t];
			record->motion[t]   = birth->acceleration[t];
		}
		record->born[3]     = born;
		record->velocity[3] = birth->lifetime;
		record->motion[3]   = birth->drag;
		record->look_a[0]   = pack_halves(birth->size_start, birth->size_end);
		record->look_a[1]   = pack_halves(birth->size_power, birth->roll);
		record->look_a[2]   = pack_halves(birth->roll_rate, birth->stretch);
		record->look_a[3]   = pack_halves(birth->opacity_start, birth->opacity_end);
		record->look_b[0]   = pack_halves(birth->fire_start, birth->fire_end);
		record->look_b[1]   = pack_halves(birth->flipbook_time, birth->flipbook_speed);
		record->look_b[2]   = birth->mirror ? 1u : 0u;
		record->look_b[3]   = 0u;
		ring->death[slot]   = born + birth->lifetime;
		if (ring->dirty_count == 0)
			ring->dirty_first = slot;
		if (ring->dirty_count < ring->capacity)
			++ring->dirty_count;
	}
	return 1;
}

uint32_t AeronParticleRing_Count(AeronParticleRing* ring, double time) {
	if (!ring)
		return 0;
	ring_prune(ring, (float)(time - ring->epoch));
	return ring->count;
}

/* Uploads the records written since the last upload, with `cmd`: the slots from the first one written, in two
 * pieces when they wrap. */
static int ring_upload(AeronParticleRing* ring, AeronCommandBuffer* cmd) {
	if (ring->dirty_count == 0)
		return 1;
	const uint32_t        record_size = (uint32_t)sizeof(PartRecordGPU);
	AeronBufferUploadDesc uploads[2];
	uint32_t              upload_count = 0;
	if (ring->dirty_count >= ring->capacity) {
		uploads[upload_count++] = (AeronBufferUploadDesc) { ring->buffer, 0, ring->records, ring->capacity * record_size };
	} else {
		const uint32_t first    = ring->dirty_first;
		const uint32_t to_end   = ring->capacity - first;
		const uint32_t in_place = to_end < ring->dirty_count ? to_end : ring->dirty_count;
		uploads[upload_count++] =
			(AeronBufferUploadDesc) { ring->buffer, first * record_size, &ring->records[first], in_place * record_size };
		if (in_place < ring->dirty_count)
			uploads[upload_count++] = (AeronBufferUploadDesc) { ring->buffer, 0, ring->records,
																(ring->dirty_count - in_place) * record_size };
	}
	ring->dirty_count = 0;
	return Aeron_UploadBufferBatchCmd(cmd, uploads, upload_count);
}

/* ---- the frame's list ---- */

static AeronSceneParticlesFx* fx_of(AeronScene3D* s) {
	if (!s->particles_fx)
		s->particles_fx = calloc(1, sizeof *s->particles_fx);
	return s->particles_fx;
}

void AeronSceneParticlesFx_Begin(AeronScene3D* s) {
	if (s->particles_fx)
		s->particles_fx->count = 0;
}

int AeronScene_AddParticles(AeronScene3D* s, const AeronSceneParticlesDesc* desc) {
	AeronSceneParticlesFx* fx = s ? fx_of(s) : NULL;
	if (!fx || !desc || !desc->ring || fx->count >= AERON_SCENE_MAX_PARTICLE_RINGS || !isfinite(desc->time) ||
		!isfinite(desc->prev_time) || !isfinite(desc->origin[0]) || !isfinite(desc->origin[1]) ||
		!isfinite(desc->origin[2]) || !isfinite(desc->smoke_lighting) || isnan(desc->loop.from) || isnan(desc->loop.to))
		return 0;
	PartDraw* draw = &fx->list[fx->count++];
	memset(draw, 0, sizeof *draw);
	draw->desc = *desc;
	if (desc->look)
		draw->look = *desc->look;
	else
		AeronSceneSixwayEffectLook_Default(&draw->look);
	if (draw->look.fire_ramp_count > AERON_SIXWAY_FIRE_RAMP_MAX)
		draw->look.fire_ramp_count = AERON_SIXWAY_FIRE_RAMP_MAX;
	draw->desc.look = NULL;
	return 1;
}

/* ---- GPU objects ---- */

/* The prepass's velocity pipeline: `targets` 2 (normal, velocity) or 3 (and the temporal depth), as the six-way
 * sprites'. */
static AeronGraphicsPipeline* velocity_pipeline(AeronSceneParticlesFx* fx, int targets) {
	AeronColorTargetStateDesc cts[3]     = { 0 };
	cts[0].format                        = AERON_TEXTURE_FORMAT_R16G16_SNORM;
	cts[0].blend.color_write_mask_enable = 1;
	cts[0].blend.color_write_mask        = 0x0;
	cts[1].format                        = AERON_TEXTURE_FORMAT_R16G16_FLOAT;
	cts[2].format                        = AERON_TEXTURE_FORMAT_R32_FLOAT;
	cts[2].blend.color_write_mask_enable = 1;
	cts[2].blend.color_write_mask        = 0x0;
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader      = fx->vel_vs,
		.fragment_shader    = fx->vel_fs,
		.primitive_type     = AERON_PRIMITIVE_TRIANGLE_STRIP,
		.cull_mode          = AERON_CULL_NONE,
		.depth_format       = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.depth              = { .depth_test = 1, .depth_write = 0, .compare = AERON_COMPARE_GREATER_EQUAL },
		.color_target_count = (uint32_t)targets,
		.color_targets      = cts,
		.sample_count       = AERON_SAMPLE_COUNT_1,
	});
}

static int fx_create(AeronSceneParticlesFx* fx) {
	if (fx->tried)
		return !fx->failed;
	fx->tried = 1;
	/* samplers: the environment; uniforms: the ring's block and the clusters'; storage: the records, the
	 * frames, the point lights and the clusters */
	fx->vs = AeronSceneInternal_CompileShader("scene_particles.vert", AERON_SHADER_STAGE_VERTEX, 1, 2, 4);
	/* samplers: five of the six maps (not the depth), the scene's depth and the colour treatment's two tables;
	 * uniforms: the ring's block; storage textures: the fog volume and the explosion layer */
	fx->fs = AeronSceneInternal_CompileFogShader("scene_particles.frag", AERON_SHADER_STAGE_FRAGMENT, 8, 1, 0, 2);
	fx->vel_vs = AeronSceneInternal_CompileShader("scene_particles_vel.vert", AERON_SHADER_STAGE_VERTEX, 0, 1, 2);
	fx->vel_fs = AeronSceneInternal_CompileShader("scene_particles_vel.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	fx->quad_vs      = AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert", AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	fx->composite_fs = AeronSceneInternal_CompileShader("scene_particles_composite.frag", AERON_SHADER_STAGE_FRAGMENT, 2, 0, 0);
	fx->linear       = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
																 .mag_filter = AERON_FILTER_LINEAR,
																 .mip_filter = AERON_FILTER_LINEAR,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .max_lod    = 1000.0f });
	fx->point        = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_NEAREST,
																 .mag_filter = AERON_FILTER_NEAREST,
																 .mip_filter = AERON_FILTER_NEAREST,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	if (fx->vs && fx->fs) {
		/* the weighted sums add up; the share hidden is 1 − the product of (1 − opacity) */
		const AeronColorTargetStateDesc targets[2] = {
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			  { .enabled   = 1,
				.src_color = AERON_BLEND_ONE,
				.dst_color = AERON_BLEND_ONE,
				.color_op  = AERON_BLEND_OP_ADD,
				.src_alpha = AERON_BLEND_ONE,
				.dst_alpha = AERON_BLEND_ONE,
				.alpha_op  = AERON_BLEND_OP_ADD } },
			{ AERON_TEXTURE_FORMAT_R16_FLOAT,
			  { .enabled   = 1,
				.src_color = AERON_BLEND_ONE_MINUS_DST_COLOR,
				.dst_color = AERON_BLEND_ONE,
				.color_op  = AERON_BLEND_OP_ADD,
				.src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
				.dst_alpha = AERON_BLEND_ONE,
				.alpha_op  = AERON_BLEND_OP_ADD } },
		};
		fx->pipe = Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader      = fx->vs,
			.fragment_shader    = fx->fs,
			.primitive_type     = AERON_PRIMITIVE_TRIANGLE_STRIP,
			.cull_mode          = AERON_CULL_NONE,
			.color_target_count = 2,
			.color_targets      = targets,
			.sample_count       = AERON_SAMPLE_COUNT_1,
		});
	}
	if (fx->vel_vs && fx->vel_fs) {
		fx->vel_pipe          = velocity_pipeline(fx, 2);
		fx->temporal_vel_pipe = velocity_pipeline(fx, 3);
	}
	fx->failed = !fx->pipe || !fx->quad_vs || !fx->composite_fs || !fx->linear || !fx->point;
	if (fx->failed)
		Aeron_LogError(PART_LOG, "the particles' shaders can't be made; they are off");
	return !fx->failed;
}

/* Makes the blend's images at the viewport's size. */
static int fx_targets(AeronSceneParticlesFx* fx, int w, int h) {
	if (fx->accum_rt && fx->coverage_rt && fx->w == w && fx->h == h)
		return 1;
	if (fx->accum_rt)
		Aeron_DestroyRenderTarget(fx->accum_rt);
	if (fx->coverage_rt)
		Aeron_DestroyRenderTarget(fx->coverage_rt);
	fx->accum_rt    = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, w, h, "particles' weighted sums");
	fx->coverage_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_R16_FLOAT, w, h, "particles' cover");
	fx->w = w, fx->h = h;
	return fx->accum_rt && fx->coverage_rt;
}

/* The composite's pipeline, for the forward pass's format and samples. */
static int fx_composite_pipeline(const AeronScene3D* s, AeronSceneParticlesFx* fx) {
	if (fx->composite_pipe && fx->composite_format == s->color_format && fx->composite_samples == s->sample_count)
		return 1;
	if (fx->composite_pipe)
		Aeron_DestroyGraphicsPipeline(fx->composite_pipe);
	/* premultiplied "over"; the target's alpha is kept */
	const AeronBlendStateDesc blend = { .enabled   = 1,
										.src_color = AERON_BLEND_ONE,
										.dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
										.color_op  = AERON_BLEND_OP_ADD,
										.src_alpha = AERON_BLEND_ZERO,
										.dst_alpha = AERON_BLEND_ONE,
										.alpha_op  = AERON_BLEND_OP_ADD };
	fx->composite_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader   = fx->quad_vs,
		.fragment_shader = fx->composite_fs,
		.color_format    = s->color_format,
		.depth_format    = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.blend           = blend,
		.sample_count    = s->sample_count,
	});
	fx->composite_format  = s->color_format;
	fx->composite_samples = s->sample_count;
	if (!fx->composite_pipe)
		Aeron_LogError(PART_LOG, "the particles' composite pipeline can't be made");
	return fx->composite_pipe != NULL;
}

void AeronSceneParticlesFx_Release(AeronScene3D* s) {
	AeronSceneParticlesFx* fx = s ? s->particles_fx : NULL;
	if (!fx)
		return;
	AeronGraphicsPipeline* pipes[] = { fx->pipe, fx->vel_pipe, fx->temporal_vel_pipe, fx->composite_pipe };
	for (size_t i = 0; i < sizeof pipes / sizeof pipes[0]; ++i)
		if (pipes[i])
			Aeron_DestroyGraphicsPipeline(pipes[i]);
	AeronShader* shaders[] = { fx->vs, fx->fs, fx->vel_vs, fx->vel_fs, fx->quad_vs, fx->composite_fs };
	for (size_t i = 0; i < sizeof shaders / sizeof shaders[0]; ++i)
		if (shaders[i])
			Aeron_DestroyShader(shaders[i]);
	if (fx->linear)
		Aeron_DestroySampler(fx->linear);
	if (fx->point)
		Aeron_DestroySampler(fx->point);
	if (fx->accum_rt)
		Aeron_DestroyRenderTarget(fx->accum_rt);
	if (fx->coverage_rt)
		Aeron_DestroyRenderTarget(fx->coverage_rt);
	free(fx);
	s->particles_fx = NULL;
}

/* ---- each frame ---- */

int AeronSceneParticlesFx_PrepareFrame(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!fx || fx->count == 0 || !fx_create(fx))
		return 1;
	for (int i = 0; i < fx->count; ++i) {
		PartDraw*          draw = &fx->list[i];
		AeronParticleRing* ring = draw->desc.ring;
		draw->count             = AeronParticleRing_Count(ring, draw->desc.time);
		draw->first             = ring->oldest;
		draw->now               = (float)(draw->desc.time - ring->epoch);
		draw->before            = (float)(draw->desc.prev_time - ring->epoch);
		if (!ring_upload(ring, cmd))
			return 0;
	}
	return 1;
}

/* Whether the view being rendered draws ring `draw`. */
static int drawn_in_view(const AeronScene3D* s, const PartDraw* draw) {
	return draw->count > 0 && (!draw->desc.view_mask || ((draw->desc.view_mask >> s->current_view) & 1u));
}

int AeronSceneParticlesFx_Prepare(AeronScene3D* s) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!fx)
		return 1;
	fx->shown = 0, fx->drawn = 0;
	if (fx->failed)
		return 1;
	for (int i = 0; i < fx->count; ++i)
		if (drawn_in_view(s, &fx->list[i]))
			++fx->shown;
	return 1;
}

int AeronSceneParticlesFx_Wanted(const AeronScene3D* s) {
	return s->particles_fx && !s->particles_fx->failed && s->particles_fx->shown > 0;
}

/* The vertex shaders' block for ring `draw`, without the lights. */
static void ring_block(const AeronScene3D* s, const PartDraw* draw, PartVS* block) {
	const AeronSixwayEffectAsset* asset  = draw->desc.ring->asset;
	const AeronSceneCamera*       camera = &s->camera;
	memset(block, 0, sizeof *block);
	memcpy(block->view_proj, s->jittered_view_proj, sizeof block->view_proj);
	memcpy(block->unjittered_view_proj, s->unjittered_view_proj, sizeof block->unjittered_view_proj);
	memcpy(block->prev_view_proj, s->mb_prev_view_proj, sizeof block->prev_view_proj);
	block->params[0] = s->temporal_active || s->post.mb_camera_blur ? 1.0f : 0.0f;
	block->params[1] = draw->before;
	/* the camera's axes: the rows of the world -> eye rotation are its right, down and forward */
	float eye[9];
	AeronSceneInternal_QuatToMat3(camera->ori, eye);
	for (int t = 0; t < 3; ++t) {
		block->camera[t]         = camera->pos[t];
		block->camera_right[t]   = eye[t];
		block->camera_up[t]      = -eye[3 + t];
		block->camera_forward[t] = eye[6 + t];
		block->origin[t]         = draw->desc.origin[t];
	}
	block->camera[3] = camera->near_z;
	block->origin[3] = draw->now;
	block->ring[0]   = (float)draw->first;
	block->ring[1]   = (float)draw->desc.ring->capacity;
	block->ring[2]   = (float)asset->frames;
	block->ring[3]   = (float)asset->pixels;
	float loop_from, loop_to;
	int   last_frame, from_frame;
	if (AeronSixwayInternal_Loop(asset, &draw->desc.loop, &loop_from, &loop_to, &last_frame, &from_frame)) {
		block->loop[0] = loop_from, block->loop[1] = loop_to;
		block->loop[2] = (float)last_frame, block->loop[3] = (float)from_frame;
	}
	block->flags[0] = draw->desc.flow ? 1.0f : 0.0f;
	block->flags[1] = draw->look.mirror ? 1.0f : 0.0f;
}

void AeronSceneParticlesFx_DrawVelocity(AeronScene3D* s, AeronRenderPass* pass) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!AeronSceneParticlesFx_Wanted(s))
		return;
	AeronGraphicsPipeline* pipe = s->temporal_active ? fx->temporal_vel_pipe : fx->vel_pipe;
	if (!pipe)
		return;
	Aeron_BindGraphicsPipeline(pass, pipe);
	for (int i = 0; i < fx->count; ++i) {
		const PartDraw* draw = &fx->list[i];
		if (!drawn_in_view(s, draw))
			continue;
		const AeronSixwayEffectAsset* asset = draw->desc.ring->asset;
		PartVS                        vertex_block;
		ring_block(s, draw, &vertex_block);
		PartFS fragment_block;
		memset(&fragment_block, 0, sizeof fragment_block);
		fragment_block.timing[0] = (float)asset->pixels;
		fragment_block.timing[1] = 1.0f / (float)asset->page_size;
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, asset->maps[MAP_COLOUR], fx->linear);
		Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 0, draw->desc.ring->buffer);
		Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 1, asset->frame_table);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &vertex_block, sizeof vertex_block);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fragment_block, sizeof fragment_block);
		Aeron_DrawInstanced(pass, 4, draw->count, 0);
	}
}

int AeronSceneParticlesFx_Draw(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!AeronSceneParticlesFx_Wanted(s))
		return 1;
	const AeronSceneCamera* cam   = &s->camera;
	AeronTexture*           depth = Aeron_DepthTargetGetTexture(s->depth_rt);
	if (!depth || !fx_targets(fx, cam->viewport.width, cam->viewport.height) || !fx_composite_pipeline(s, fx))
		return 1;
	/* the lighting settings, the volume effects' */
	float                          to_sun[3], sun_color[3], brightness;
	AeronSceneVolumeEffectLighting lighting;
	AeronSceneVolumeFx_Settings(s, to_sun, sun_color, &lighting, &brightness);
	const int environment = s->pbr_environment_set && s->pbr_environment.diffuse && s->pbr_environment.sampler;
	AeronTexture* const environment_cube    = environment ? s->pbr_environment.diffuse : AeronSceneInternal_WhiteCubeTexture();
	AeronSampler* const environment_sampler = environment ? s->pbr_environment.sampler : fx->linear;
	/* the point lights, from the clusters built for this view */
	const int points = lighting.point_lights > 0.0f && s->cluster_ready && s->cluster_active && s->point_light_buffer &&
					   s->cluster_data_buffer && s->cluster_uniform.point_light_count > 0;
	AeronSceneClusterUniformGPU no_cluster;
	memset(&no_cluster, 0, sizeof no_cluster);

	AeronRenderTarget* coverage = fx->coverage_rt;
	AeronRenderPass*   pass     = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
			.color_target             = fx->accum_rt,
			.extra_color_target_count = 1,
			.extra_color_targets      = &coverage,
			.viewport                 = { 0, 0, fx->w, fx->h },
			.clear_color              = 1,
			.clear_color_rgba         = { 0.0f, 0.0f, 0.0f, 0.0f },
			.command_buffer           = cmd,
			.debug_label              = "Particles",
	});
	if (!pass)
		return 0;
	Aeron_BindGraphicsPipeline(pass, fx->pipe);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_VERTEX, 0, environment_cube, environment_sampler);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 5, depth, fx->point);
	AeronSceneFogVolume_Bind(s, pass, AERON_SHADER_STAGE_FRAGMENT);
	AeronSceneVolumeFx_BindLayer(s, pass, AERON_SHADER_STAGE_FRAGMENT, 1);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 1, points ? &s->cluster_uniform : &no_cluster,
						  sizeof no_cluster);

	PartFS fragment_block;
	memset(&fragment_block, 0, sizeof fragment_block);
	float eye[9];
	AeronSceneInternal_QuatToMat3(cam->ori, eye);
	for (int t = 0; t < 3; ++t) {
		fragment_block.camera[t]  = cam->pos[t];
		fragment_block.forward[t] = eye[6 + t];
	}
	fragment_block.camera[3]   = cam->near_z;
	fragment_block.forward[3]  = WEIGHT_REFERENCE_NEAR * cam->near_z;
	fragment_block.viewport[0] = (float)cam->viewport.x;
	fragment_block.viewport[1] = (float)cam->viewport.y;
	AeronSceneInternal_FogGPU(s, &fragment_block.fog);
	for (int i = 0; i < fx->count; ++i) {
		const PartDraw* draw = &fx->list[i];
		if (!drawn_in_view(s, draw))
			continue;
		const AeronParticleRing*      ring  = draw->desc.ring;
		const AeronSixwayEffectAsset* asset = ring->asset;
		PartVS                        vertex_block;
		ring_block(s, draw, &vertex_block);
		/* The light, in the asset's units, as for the six-way sprites: the sun's colour is relative to the light
		 * the flipbook was fitted under; a point light's illuminance and the environment's are over the fitted
		 * illuminance; the environment lights a response over a third of the sphere, weighted: 2 pi / 3. */
		const float to_asset_units = draw->desc.smoke_lighting / lighting.fitted_illuminance;
		const float ambient_per_side =
			2.0943951f * lighting.ambient * (environment ? s->pbr_environment.diffuse_strength : 0.0f);
		for (int c = 0; c < 3; ++c) {
			vertex_block.to_sun[c]  = to_sun[c];
			vertex_block.sun[c]     = sun_color[c] * draw->desc.smoke_lighting;
			vertex_block.ambient[c] = ambient_per_side * to_asset_units;
		}
		vertex_block.ambient[3] = points ? lighting.point_lights * to_asset_units : 0.0f;
		memcpy(vertex_block.environment_basis, s->lighting_uniform.environment_basis,
			   sizeof vertex_block.environment_basis);
		/* the asset's colour treatment and the look */
		const int treated = asset->treatment.on && asset->treatment_tables.grade;
		for (int t = 0; t < 3; ++t)
			fragment_block.treatment_weights[t] = asset->treatment.weights[t];
		fragment_block.treatment_weights[3] = AeronColourTreatment_Exposure(&asset->treatment) * brightness;
		memcpy(fragment_block.treatment_range, asset->treatment_tables.range, sizeof fragment_block.treatment_range);
		fragment_block.treatment_on[0]         = treated ? 1.0f : 0.0f;
		const AeronSceneSixwayEffectLook* look = &draw->look;
		for (int c = 0; c < 3; ++c) {
			fragment_block.smoke_tint[c] = fmaxf(look->smoke_tint[c], 0.0f);
			fragment_block.fire_tint[c]  = fmaxf(look->fire_tint[c] * look->fire_brightness, 0.0f);
		}
		fragment_block.smoke_tint[3] = fminf(fmaxf(look->opacity, 0.0f), 1.0f);
		memset(fragment_block.fire_ramp, 0, sizeof fragment_block.fire_ramp);
		if (look->fire_ramp_count > 0 && asset->fire_peak > 0.0f) {
			fragment_block.fire_ramp[0] = (float)look->fire_ramp_count;
			fragment_block.fire_ramp[1] = 1.0f / asset->fire_peak;
			for (int k = 0; k < look->fire_ramp_count; ++k) {
				for (int c = 0; c < 3; ++c)
					fragment_block.fire_ramp_stops[k][c] = fmaxf(look->fire_ramp_color[k][c], 0.0f);
				fragment_block.fire_ramp_stops[k][3] = look->fire_ramp_at[k];
			}
		}
		fragment_block.timing[0] = (float)asset->pixels;
		fragment_block.timing[1] = 1.0f / (float)asset->page_size;
		fragment_block.timing[2] = 1.0f / (float)asset->flow_size;
		fragment_block.timing[3] = asset->flow_range * (float)asset->pixels;
		/* the maps, but the depth, which particles don't use */
		static const int sampled_maps[5] = { MAP_RESPONSES_A, MAP_RESPONSES_B, MAP_FIRE, MAP_COLOUR, MAP_FLOW };
		for (int m = 0; m < 5; ++m)
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, (uint32_t)m, asset->maps[sampled_maps[m]],
									 fx->linear);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 6,
								 treated ? asset->treatment_tables.grade : AeronSceneInternal_WhiteTexture(), fx->linear);
		Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 7,
								 treated ? asset->treatment_tables.saturation : AeronSceneInternal_WhiteTexture(),
								 fx->linear);
		Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 0, ring->buffer);
		Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 1, asset->frame_table);
		/* without point lights the shader reads neither buffer; SDL wants every slot bound */
		Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 2, points ? s->point_light_buffer : ring->buffer);
		Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 3, points ? s->cluster_data_buffer : ring->buffer);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &vertex_block, sizeof vertex_block);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fragment_block, sizeof fragment_block);
		Aeron_DrawInstanced(pass, 4, draw->count, 0);
	}
	Aeron_EndRenderPass(pass);
	fx->drawn = 1;
	return 1;
}

void AeronSceneParticlesFx_Composite(AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass) {
	AeronSceneParticlesFx* fx = s->particles_fx;
	if (!fx || !fx->drawn || !fx->composite_pipe)
		return;
	Aeron_GpuDebugPush(cmd, "Particles composite");
	Aeron_BindGraphicsPipeline(pass, fx->composite_pipe);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->accum_rt), fx->point);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 1, Aeron_RenderTargetGetTexture(fx->coverage_rt), fx->point);
	AeronSceneFullscreen_Draw(pass, NULL);
	Aeron_GpuDebugPop(cmd);
}
