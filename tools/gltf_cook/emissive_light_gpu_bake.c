#include "emissive_light_gpu_bake.h"

#include "emissive_light_gpu_batches.h"

#include "aeron/asset/flight_emissive_light.h"

#include <stdlib.h>
#include <string.h>

#define TILE_TEXELS AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS
/* A batch has at most this many entries and tiles. The GPU works on one
 * batch while the CPU fills the texels of the next one, which takes about a
 * third of the time. */
#define BATCH_ENTRIES (1u << 15)
#define BATCH_TILES 4096u

_Static_assert(EMISSIVE_MAX_SCENE_BYTES <= COMPUTE_GPU_MAX_BUFFER, "the emitters must fit in one GPU buffer");

/* The Params of shaders/emissive_light_common.hlsli. */
typedef struct LightParams {
	uint32_t entry_base, entry_count, tile_base, tile_count;
	uint32_t nodes_at, points_at, tris_at, stride;
	uint32_t samples, min_samples, never, reach_at;
	uint32_t pad, rays_at, masked_at, alpha_at;
} LightParams;

/* Names the buffers of a batch. */
enum {
	BUFFER_TEXELS,
	BUFFER_ENTRIES, /* holds the batch's entries, then each thread's pair (fill_pairs) */
	BUFFER_ESTIMATES,
	BUFFER_TOTALS,
	BUFFER_OUT,
	BUFFER_POINTS, /* is NULL when the input has no points */
};

/* Holds what a batch covers: tiles [tile_first, tile_end), and their entries and
 * values. */
typedef struct Range {
	uint32_t tile_first, tile_end, entry_base, entry_count;
	size_t value_base, value_count;
} Range;

typedef struct Light {
	AeronEmissiveLightGpu* gpu;
	const EmissiveGpuLightInput* in;
	uint32_t entry_total;
	float* values;
	uint64_t* rays;
	SDL_GPUBuffer *emitters, *tree;
	LightParams base;
	/* The upload buffer holds the texels, then the entries from
	 * entries_at and the pairs right after them, then a zero for the ray
	 * counter, then the texels' points from points_at when the input has
	 * them. */
	uint32_t entries_at, zero_at, points_at;
	/* The work space of fill_pairs: the batch's entries in the order of
	 * their emitters, where each emitter's entries start, and per tile the
	 * texels that a triangle reads, one bit each. */
	uint32_t *sorted, *emitter_first;
	uint64_t* owned;
} Light;

static size_t value_offset(const Light* light, uint32_t entry) {
	if (entry < light->entry_total)
		return light->in->offset[entry];
	return light->entry_total
			   ? light->in->offset[light->entry_total - 1] +
					 (size_t)TILE_TEXELS *
						 light->in->emitters->block[light->in->reach[light->entry_total - 1]].channels
			   : 0;
}

/* The batch from tile `first`: whole tiles, up to BATCH_ENTRIES entries and
 * BATCH_TILES tiles, and always one tile. */
static uint32_t batch_end(const EmissiveGpuLightInput* in, uint32_t first) {
	uint32_t end = first + 1;
	while (end < in->tile_count && end - first < BATCH_TILES &&
		   in->reach_first[end + 1] - in->reach_first[first] <= BATCH_ENTRIES)
		++end;
	return end;
}

static Range batch_range(const Light* light, uint32_t first, uint32_t end) {
	Range range = { .tile_first = first, .tile_end = end, .entry_base = light->in->reach_first[first] };
	range.entry_count = light->in->reach_first[end] - range.entry_base;
	range.value_base = value_offset(light, range.entry_base);
	range.value_count = value_offset(light, range.entry_base + range.entry_count) - range.value_base;
	return range;
}

/* The emitters (2 float4 each), the tree nodes (3) and the points (3), in
 * the layout of the shaders. An emitter is its peak, weight, tree root and
 * channels, then its part bit and its squared min_distance. */
static float* scene_data(const EmissiveEmitters* emitters, uint32_t* nodes_at, uint32_t* points_at,
						 uint64_t* bytes) {
	*nodes_at = 2 * emitters->count;
	*points_at = *nodes_at + 3 * emitters->tree_node_count;
	const size_t float4s = (size_t)*points_at + 3 * (size_t)emitters->point_count;
	*bytes = emissive_emitters_scene_bytes(emitters);
	float* data = calloc(float4s + 1, 4 * sizeof *data);
	if (!data)
		return NULL;
	for (uint32_t e = 0; e < emitters->count; ++e) {
		const EmissiveEmitter* m = &emitters->emitters[e];
		const uint32_t channels = emitters->block[e].channels;
		const uint8_t part = emitters->block[e].part;
		const uint32_t part_bit = part < EMISSIVE_TRACE_MAX_PARTS ? 1u << part : 0u;
		float* d = &data[8 * (size_t)e];
		d[0] = m->peak;
		d[1] = m->weight;
		memcpy(&d[2], &m->tree_root, 4);
		memcpy(&d[3], &channels, 4);
		memcpy(&d[4], &part_bit, 4);
		d[5] = m->min_distance * m->min_distance;
	}
	for (uint32_t n = 0; n < emitters->tree_node_count; ++n) {
		const EmissiveTreeNode* node = &emitters->tree_nodes[n];
		float* d = &data[4 * ((size_t)*nodes_at + 3 * (size_t)n)];
		memcpy(d, node->centre, 3 * sizeof *d);
		d[3] = node->radius;
		memcpy(&d[4], node->axis, 3 * sizeof *d);
		d[7] = node->cos_spread;
		d[8] = node->axis_min;
		d[9] = node->weight;
		memcpy(&d[10], &node->first, 4);
		memcpy(&d[11], &node->count, 4);
	}
	for (uint32_t k = 0; k < emitters->point_count; ++k) {
		const EmissivePoint* x = &emitters->points[k];
		float* d = &data[4 * ((size_t)*points_at + 3 * (size_t)k)];
		memcpy(d, x->pos, 3 * sizeof *d);
		d[3] = x->weight;
		memcpy(&d[4], x->normal, 3 * sizeof *d);
		memcpy(&d[7], &x->two_sided, 4);
		memcpy(&d[8], x->value, 3 * sizeof *d);
	}
	return data;
}

/* Uploads what every batch reads besides the scene: the emitters and their
 * trees, and each tile's first entry. */
static EmissiveGpuResult upload_emitters(Light* light) {
	const EmissiveGpuLightInput* in = light->in;
	const EmissiveEmitters* emitters = in->emitters;
	uint32_t nodes_at, points_at;
	uint64_t scene_bytes;
	float* scene = scene_data(emitters, &nodes_at, &points_at, &scene_bytes);
	const size_t tree_count = (size_t)emitters->point_count + in->tile_count + 1;
	uint32_t* tree = malloc(tree_count * sizeof *tree);
	if (!scene || !tree) {
		free(scene);
		free(tree);
		return EMISSIVE_GPU_OUT_OF_MEMORY;
	}
	memcpy(tree, emitters->tree_points, (size_t)emitters->point_count * sizeof *tree);
	memcpy(tree + emitters->point_count, in->reach_first, ((size_t)in->tile_count + 1) * sizeof *tree);
	light->emitters = compute_gpu_upload(&light->gpu->compute, scene, scene_bytes);
	light->tree = compute_gpu_upload(&light->gpu->compute, tree, tree_count * sizeof *tree);
	free(scene);
	free(tree);
	light->base = (LightParams) {
		.nodes_at = nodes_at,
		.points_at = points_at,
		.tris_at = in->scene->tris_at,
		.samples = in->samples,
		.min_samples = in->min_samples,
		.reach_at = emitters->point_count,
		.masked_at = in->scene->masked_at,
		.alpha_at = in->scene->alpha_at,
	};
	return light->emitters && light->tree ? EMISSIVE_GPU_DONE : EMISSIVE_GPU_NO_ROOM;
}

/* Makes the buffers and the work space for the largest batch. */
static EmissiveGpuResult make_buffers(Light* light, EmissiveGpuBatches* batches) {
	const EmissiveGpuLightInput* in = light->in;
	uint32_t most_tiles = 0, most_entries = 0;
	size_t most_values = 0;
	for (uint32_t first = 0, end; first < in->tile_count; first = end) {
		end = batch_end(in, first);
		const Range range = batch_range(light, first, end);
		most_tiles = end - first > most_tiles ? end - first : most_tiles;
		most_entries = range.entry_count > most_entries ? range.entry_count : most_entries;
		most_values = range.value_count > most_values ? range.value_count : most_values;
	}
	const uint64_t texel_bytes = (uint64_t)most_tiles * TILE_TEXELS * sizeof(EmissiveGpuTexel);
	const uint64_t entry_bytes = (uint64_t)most_entries * 16;
	const uint64_t out_bytes = ((uint64_t)most_values + 1) * 4;
	const uint64_t point_bytes =
		in->points ? (uint64_t)most_tiles * TILE_TEXELS * EMISSIVE_GPU_TEXEL_POINTS * 16 : 0;
	const uint64_t pair_bytes = (uint64_t)most_entries * TILE_TEXELS * 4;
	light->entries_at = (uint32_t)texel_bytes;
	light->zero_at = (uint32_t)(texel_bytes + entry_bytes + pair_bytes);
	light->points_at = light->zero_at + 16;
	light->sorted = malloc(((size_t)most_entries + 1) * sizeof *light->sorted);
	light->emitter_first = malloc(((size_t)in->emitters->count + 2) * sizeof *light->emitter_first);
	light->owned = malloc(((size_t)most_tiles + 1) * sizeof *light->owned);
	if (!light->sorted || !light->emitter_first || !light->owned)
		return EMISSIVE_GPU_OUT_OF_MEMORY;
	/* The shaders need every buffer except the points, even without entries. */
	const uint64_t pairs = most_entries ? (uint64_t)most_entries * TILE_TEXELS : 1;
	const EmissiveGpuBatchSizes sizes = {
		.buffers = { [BUFFER_TEXELS] = { texel_bytes, false },
					 [BUFFER_ENTRIES] = { entry_bytes + pairs * 4, false },
					 [BUFFER_ESTIMATES] = { pairs * 4, true },
					 [BUFFER_TOTALS] = { (uint64_t)most_tiles * TILE_TEXELS * 4, true },
					 [BUFFER_OUT] = { out_bytes, true },
					 [BUFFER_POINTS] = { point_bytes, false } },
		.upload = light->points_at + point_bytes,
		.download = out_bytes,
		.result = BUFFER_OUT,
	};
	return emissive_gpu_batches_open(batches, light->gpu, &sizes) ? EMISSIVE_GPU_DONE : EMISSIVE_GPU_NO_ROOM;
}

/* Fills the batch's pairs, one per thread. A pair is an entry of the batch
 * and a texel of its tile: 64 * the entry's index in the batch + the texel.
 * The GPU runs the threads of a group in step, so a thread without work
 * waits for the others of its group. The pairs whose texel a triangle reads
 * come first, emitter by emitter and tile by tile, so that a group's
 * threads take about as many samples each. The other pairs, which only
 * write zeros, come last. */
static void fill_pairs(Light* light, const Range* range, const EmissiveGpuTexel* texels, uint32_t* pairs) {
	const EmissiveGpuLightInput* in = light->in;
	const uint32_t emitter_count = in->emitters->count, tiles = range->tile_end - range->tile_first;
	for (uint32_t t = 0; t < tiles; ++t) {
		uint64_t owned = 0;
		for (uint32_t k = 0; k < TILE_TEXELS; ++k)
			owned |= (uint64_t)(texels[(size_t)t * TILE_TEXELS + k].owned != 0) << k;
		light->owned[t] = owned;
	}
	/* A counting sort of the batch's entries by emitter. */
	uint32_t* first = light->emitter_first;
	memset(first, 0, ((size_t)emitter_count + 2) * sizeof *first);
	for (uint32_t r = range->entry_base; r < range->entry_base + range->entry_count; ++r)
		++first[in->reach[r] + 2];
	for (uint32_t e = 0; e < emitter_count; ++e)
		first[e + 2] += first[e + 1];
	for (uint32_t tile = range->tile_first; tile < range->tile_end; ++tile)
		for (uint32_t r = in->reach_first[tile]; r < in->reach_first[tile + 1]; ++r)
			light->sorted[first[in->reach[r] + 1]++] = r - range->entry_base;
	/* The pairs with work fill the list from its start, the others from its
	 * end. */
	uint32_t head = 0, tail = range->entry_count * TILE_TEXELS;
	for (uint32_t j = 0; j < range->entry_count; ++j) {
		const uint32_t entry = light->sorted[j], r = range->entry_base + entry;
		/* The tile of entry r: the last one whose first entry is at most r. */
		uint32_t lo = range->tile_first, hi = range->tile_end;
		while (hi - lo > 1) {
			const uint32_t middle = lo + (hi - lo) / 2;
			if (in->reach_first[middle] <= r)
				lo = middle;
			else
				hi = middle;
		}
		const uint64_t owned = light->owned[lo - range->tile_first];
		for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
			if ((owned >> k) & 1u)
				pairs[head++] = entry * TILE_TEXELS + k;
			else
				pairs[--tail] = entry * TILE_TEXELS + k;
		}
	}
}

static uint64_t light_batch_end(void* context, uint64_t first) {
	const Light* light = context;
	return batch_end(light->in, (uint32_t)first);
}

static void fill_light_batch(void* context, EmissiveGpuBatch* batch, uint8_t* mapped) {
	Light* light = context;
	const EmissiveGpuLightInput* in = light->in;
	const Range range = batch_range(light, (uint32_t)batch->first, (uint32_t)batch->end);
	in->texels(in->context, range.tile_first, range.tile_end, (EmissiveGpuTexel*)mapped,
			   in->points ? (float*)(mapped + light->points_at) : NULL);
	uint32_t* entries = (uint32_t*)(mapped + light->entries_at);
	for (uint32_t tile = range.tile_first; tile < range.tile_end; ++tile)
		for (uint32_t r = in->reach_first[tile]; r < in->reach_first[tile + 1]; ++r) {
			uint32_t* entry = &entries[4 * (size_t)(r - range.entry_base)];
			entry[0] = tile;
			entry[1] = in->reach[r];
			entry[2] = (uint32_t)(in->offset[r] - range.value_base);
			entry[3] = 0;
		}
	memset(mapped + light->zero_at, 0, 4);
	fill_pairs(light, &range, (const EmissiveGpuTexel*)mapped, entries + 4 * (size_t)range.entry_count);

	const uint32_t texels = (range.tile_end - range.tile_first) * TILE_TEXELS;
	const uint32_t value_bytes = (uint32_t)range.value_count * 4;
	batch->uploads[batch->upload_count++] =
		(EmissiveGpuBatchUpload) { .buffer = BUFFER_TEXELS,
								   .bytes = texels * (uint32_t)sizeof(EmissiveGpuTexel) };
	batch->uploads[batch->upload_count++] =
		(EmissiveGpuBatchUpload) { .from = light->entries_at,
								   .buffer = BUFFER_ENTRIES,
								   .bytes = range.entry_count * (16u + TILE_TEXELS * 4u) };
	/* The ray counter starts at zero, after the batch's light. */
	batch->uploads[batch->upload_count++] = (EmissiveGpuBatchUpload) {
		.from = light->zero_at, .buffer = BUFFER_OUT, .to = value_bytes, .bytes = 4
	};
	if (in->points)
		batch->uploads[batch->upload_count++] =
			(EmissiveGpuBatchUpload) { .from = light->points_at,
									   .buffer = BUFFER_POINTS,
									   .bytes = texels * EMISSIVE_GPU_TEXEL_POINTS * 16 };
	batch->download_bytes = value_bytes + 4;
}

/* Records the three passes of the light step. */
static void record_light_batch(void* context, const EmissiveGpuBatch* batch, SDL_GPUCommandBuffer* commands) {
	const Light* light = context;
	AeronEmissiveLightGpu* gpu = light->gpu;
	const Range range = batch_range(light, (uint32_t)batch->first, (uint32_t)batch->end);
	LightParams params = light->base;
	params.entry_base = range.entry_base;
	params.entry_count = range.entry_count;
	params.tile_base = range.tile_first;
	params.tile_count = range.tile_end - range.tile_first;
	params.rays_at = (uint32_t)range.value_count;
	uint32_t gx, gy;
	SDL_GPUBuffer* empty = gpu->compute.empty;
	SDL_GPUBuffer* points = batch->buffers[BUFFER_POINTS];
	SDL_GPUBuffer* reads[8] = { batch->buffers[BUFFER_TEXELS],
								batch->buffers[BUFFER_ENTRIES],
								light->emitters,
								light->tree,
								light->in->scene->bvh,
								empty,
								empty,
								points ? points : empty };
	compute_gpu_groups(range.entry_count, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(gpu, commands,
						  light->in->omni ? EMISSIVE_PIPELINE_ESTIMATE_OMNI : EMISSIVE_PIPELINE_ESTIMATE,
						  reads, 8, batch->buffers[BUFFER_ESTIMATES], &params, sizeof params, gx, gy, 1);
	reads[5] = batch->buffers[BUFFER_ESTIMATES];
	compute_gpu_groups(params.tile_count, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(gpu, commands, EMISSIVE_PIPELINE_TOTAL, reads, 8, batch->buffers[BUFFER_TOTALS],
						  &params, sizeof params, gx, gy, 1);
	reads[6] = batch->buffers[BUFFER_TOTALS];
	compute_gpu_groups(range.entry_count, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(gpu, commands,
						  light->in->omni ? EMISSIVE_PIPELINE_SAMPLE_OMNI : EMISSIVE_PIPELINE_SAMPLE, reads,
						  8, batch->buffers[BUFFER_OUT], &params, sizeof params, gx, gy, 1);
}

static void read_light_batch(void* context, const EmissiveGpuBatch* batch, const void* mapped) {
	const Light* light = context;
	const Range range = batch_range(light, (uint32_t)batch->first, (uint32_t)batch->end);
	const float* values = mapped;
	float* out = light->values + range.value_base;
	if (light->in->add)
		for (size_t i = 0; i < range.value_count; ++i)
			out[i] += values[i];
	else
		memcpy(out, values, range.value_count * sizeof *values);
	uint32_t batch_rays;
	memcpy(&batch_rays, values + range.value_count, 4);
	*light->rays += batch_rays;
}

EmissiveGpuResult emissive_gpu_light(AeronEmissiveLightGpu* gpu, const EmissiveGpuLightInput* in,
									 float* values, uint64_t* rays) {
	Light light = {
		.gpu = gpu, .in = in, .entry_total = in->reach_first[in->tile_count], .values = values, .rays = rays
	};
	EmissiveGpuBatches batches = { 0 };
	EmissiveGpuResult result = upload_emitters(&light);
	if (result == EMISSIVE_GPU_DONE)
		result = make_buffers(&light, &batches);
	const EmissiveGpuBatchWork work = { light_batch_end, fill_light_batch, record_light_batch,
										read_light_batch, &light };
	if (result == EMISSIVE_GPU_DONE && !emissive_gpu_batches_run(&batches, in->tile_count, &work))
		result = EMISSIVE_GPU_NO_ROOM;
	emissive_gpu_batches_close(&batches);
	free(light.sorted);
	free(light.emitter_first);
	free(light.owned);
	compute_gpu_release(&gpu->compute, light.emitters);
	compute_gpu_release(&gpu->compute, light.tree);
	return result;
}
