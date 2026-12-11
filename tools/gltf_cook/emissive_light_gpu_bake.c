#include "emissive_light_gpu_bake.h"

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

/* The buffers of one batch. Two batches are in flight: one on the GPU, the
 * other filled by the CPU. */
typedef struct Slot {
	/* `entries` holds the batch's entries, then each thread's pair
	 * (fill_pairs). */
	SDL_GPUBuffer *texels, *entries, *estimates, *totals, *out;
	SDL_GPUBuffer* points; /* NULL when the input has no points */
	SDL_GPUTransferBuffer *upload, *download;
	SDL_GPUFence* fence;
	/* The batch: tiles [tile_first, tile_end), entries from entry_base. */
	uint32_t tile_first, tile_end, entry_base, entry_count;
	size_t value_base, value_count;
} Slot;

typedef struct Light {
	AeronEmissiveLightGpu* gpu;
	const EmissiveGpuLightInput* in;
	uint32_t entry_total;
	SDL_GPUBuffer *scene, *tree, *bvh;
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
	Slot slots[2];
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

static void set_batch(Light* light, Slot* slot, uint32_t first, uint32_t end) {
	slot->tile_first = first;
	slot->tile_end = end;
	slot->entry_base = light->in->reach_first[first];
	slot->entry_count = light->in->reach_first[end] - slot->entry_base;
	slot->value_base = value_offset(light, slot->entry_base);
	slot->value_count = value_offset(light, slot->entry_base + slot->entry_count) - slot->value_base;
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

/* Uploads what every batch reads: the emitters and their trees, each
 * tile's first entry and the triangles of the shadow rays. */
static EmissiveGpuResult upload_scene(Light* light) {
	const EmissiveGpuLightInput* in = light->in;
	const EmissiveEmitters* emitters = in->emitters;
	uint32_t nodes_at, points_at;
	uint64_t scene_bytes;
	float* scene = scene_data(emitters, &nodes_at, &points_at, &scene_bytes);
	const size_t tree_count = (size_t)emitters->point_count + in->tile_count + 1;
	uint32_t* tree = malloc(tree_count * sizeof *tree);
	EmissiveTraceGpuScene bvh;
	if (!scene || !tree || !emissive_trace_gpu_scene(in->tracer, &bvh)) {
		free(scene);
		free(tree);
		return EMISSIVE_GPU_OUT_OF_MEMORY;
	}
	memcpy(tree, emitters->tree_points, (size_t)emitters->point_count * sizeof *tree);
	memcpy(tree + emitters->point_count, in->reach_first, ((size_t)in->tile_count + 1) * sizeof *tree);
	light->scene = compute_gpu_upload(&light->gpu->compute, scene, scene_bytes);
	light->tree = compute_gpu_upload(&light->gpu->compute, tree, tree_count * sizeof *tree);
	light->bvh = compute_gpu_upload(&light->gpu->compute, bvh.data, bvh.size * 16);
	free(scene);
	free(tree);
	free(bvh.data);
	light->base = (LightParams) {
		.nodes_at = nodes_at,
		.points_at = points_at,
		.tris_at = bvh.tris_at,
		.samples = in->samples,
		.min_samples = in->min_samples,
		.reach_at = emitters->point_count,
		.masked_at = bvh.masked_at,
		.alpha_at = bvh.alpha_at,
	};
	return light->scene && light->tree && light->bvh ? EMISSIVE_GPU_DONE : EMISSIVE_GPU_NO_ROOM;
}

/* Makes the buffers of both slots, for the largest batch. */
static bool make_slots(Light* light) {
	const EmissiveGpuLightInput* in = light->in;
	uint32_t most_tiles = 0, most_entries = 0;
	size_t most_values = 0;
	for (uint32_t first = 0, end; first < in->tile_count; first = end) {
		end = batch_end(in, first);
		Slot batch;
		set_batch(light, &batch, first, end);
		most_tiles = end - first > most_tiles ? end - first : most_tiles;
		most_entries = batch.entry_count > most_entries ? batch.entry_count : most_entries;
		most_values = batch.value_count > most_values ? batch.value_count : most_values;
	}
	const uint64_t texel_bytes = (uint64_t)most_tiles * TILE_TEXELS * sizeof(EmissiveGpuTexel);
	const uint64_t entry_bytes = (uint64_t)most_entries * 16;
	const uint64_t out_bytes = ((uint64_t)most_values + 1) * 4;
	const uint64_t point_bytes = in->points ? (uint64_t)most_tiles * TILE_TEXELS * EMISSIVE_GPU_TEXEL_POINTS * 16 : 0;
	const uint64_t pair_bytes = (uint64_t)most_entries * TILE_TEXELS * 4;
	light->entries_at = (uint32_t)texel_bytes;
	light->zero_at = (uint32_t)(texel_bytes + entry_bytes + pair_bytes);
	light->points_at = light->zero_at + 16;
	light->sorted = malloc(((size_t)most_entries + 1) * sizeof *light->sorted);
	light->emitter_first = malloc(((size_t)in->emitters->count + 2) * sizeof *light->emitter_first);
	light->owned = malloc(((size_t)most_tiles + 1) * sizeof *light->owned);
	if (!light->sorted || !light->emitter_first || !light->owned)
		return false;
	for (int s = 0; s < 2; ++s) {
		Slot* slot = &light->slots[s];
		AeronEmissiveLightGpu* gpu = light->gpu;
		slot->texels = compute_gpu_buffer(&gpu->compute, texel_bytes, false);
		slot->entries = compute_gpu_buffer(&gpu->compute, entry_bytes + pair_bytes, false);
		slot->estimates = compute_gpu_buffer(&gpu->compute, (uint64_t)most_entries * TILE_TEXELS * 4, true);
		slot->totals = compute_gpu_buffer(&gpu->compute, (uint64_t)most_tiles * TILE_TEXELS * 4, true);
		slot->out = compute_gpu_buffer(&gpu->compute, out_bytes, true);
		slot->points = point_bytes ? compute_gpu_buffer(&gpu->compute, point_bytes, false) : NULL;
		slot->upload = compute_gpu_transfer(&gpu->compute, light->points_at + point_bytes, true);
		slot->download = compute_gpu_transfer(&gpu->compute, out_bytes, false);
		if (!slot->texels || !slot->entries || !slot->estimates || !slot->totals || !slot->out ||
			(point_bytes && !slot->points) || !slot->upload || !slot->download)
			return false;
	}
	return true;
}

/* Fills the batch's pairs, one per thread. A pair is an entry of the batch
 * and a texel of its tile: 64 * the entry's index in the batch + the texel.
 * The GPU runs the threads of a group in step, so a thread without work
 * waits for the others of its group. The pairs whose texel a triangle reads
 * come first, emitter by emitter and tile by tile, so that a group's
 * threads take about as many samples each. The other pairs, which only
 * write zeros, come last. */
static void fill_pairs(Light* light, const Slot* slot, const EmissiveGpuTexel* texels, uint32_t* pairs) {
	const EmissiveGpuLightInput* in = light->in;
	const uint32_t emitter_count = in->emitters->count, tiles = slot->tile_end - slot->tile_first;
	for (uint32_t t = 0; t < tiles; ++t) {
		uint64_t owned = 0;
		for (uint32_t k = 0; k < TILE_TEXELS; ++k)
			owned |= (uint64_t)(texels[(size_t)t * TILE_TEXELS + k].owned != 0) << k;
		light->owned[t] = owned;
	}
	/* A counting sort of the batch's entries by emitter. */
	uint32_t* first = light->emitter_first;
	memset(first, 0, ((size_t)emitter_count + 2) * sizeof *first);
	for (uint32_t r = slot->entry_base; r < slot->entry_base + slot->entry_count; ++r)
		++first[in->reach[r] + 2];
	for (uint32_t e = 0; e < emitter_count; ++e)
		first[e + 2] += first[e + 1];
	for (uint32_t tile = slot->tile_first; tile < slot->tile_end; ++tile)
		for (uint32_t r = in->reach_first[tile]; r < in->reach_first[tile + 1]; ++r)
			light->sorted[first[in->reach[r] + 1]++] = r - slot->entry_base;
	/* The pairs with work fill the list from its start, the others from its
	 * end. */
	uint32_t head = 0, tail = slot->entry_count * TILE_TEXELS;
	for (uint32_t j = 0; j < slot->entry_count; ++j) {
		const uint32_t entry = light->sorted[j], r = slot->entry_base + entry;
		/* The tile of entry r: the last one whose first entry is at most r. */
		uint32_t lo = slot->tile_first, hi = slot->tile_end;
		while (hi - lo > 1) {
			const uint32_t middle = lo + (hi - lo) / 2;
			if (in->reach_first[middle] <= r)
				lo = middle;
			else
				hi = middle;
		}
		const uint64_t owned = light->owned[lo - slot->tile_first];
		for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
			if ((owned >> k) & 1u)
				pairs[head++] = entry * TILE_TEXELS + k;
			else
				pairs[--tail] = entry * TILE_TEXELS + k;
		}
	}
}

/* Fills the slot's upload buffer: the texels of its tiles, its entries and
 * pairs, the ray counter's zero and the texels' points. */
static bool fill_batch(Light* light, Slot* slot) {
	const EmissiveGpuLightInput* in = light->in;
	uint8_t* mapped = SDL_MapGPUTransferBuffer(light->gpu->compute.device, slot->upload, false);
	if (!mapped)
		return false;
	in->texels(in->context, slot->tile_first, slot->tile_end, (EmissiveGpuTexel*)mapped,
			   in->points ? (float*)(mapped + light->points_at) : NULL);
	uint32_t* entries = (uint32_t*)(mapped + light->entries_at);
	for (uint32_t tile = slot->tile_first; tile < slot->tile_end; ++tile)
		for (uint32_t r = in->reach_first[tile]; r < in->reach_first[tile + 1]; ++r) {
			uint32_t* entry = &entries[4 * (size_t)(r - slot->entry_base)];
			entry[0] = tile;
			entry[1] = in->reach[r];
			entry[2] = (uint32_t)(in->offset[r] - slot->value_base);
			entry[3] = 0;
		}
	memset(mapped + light->zero_at, 0, 4);
	fill_pairs(light, slot, (const EmissiveGpuTexel*)mapped, entries + 4 * (size_t)slot->entry_count);
	SDL_UnmapGPUTransferBuffer(light->gpu->compute.device, slot->upload);
	return true;
}

/* Uploads the batch, runs its three passes and downloads its light. */
static bool submit_batch(Light* light, Slot* slot) {
	AeronEmissiveLightGpu* gpu = light->gpu;
	SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(gpu->compute.device);
	if (!commands)
		return false;
	const uint32_t tiles = slot->tile_end - slot->tile_first;
	const uint32_t texel_bytes = tiles * TILE_TEXELS * (uint32_t)sizeof(EmissiveGpuTexel);
	const uint32_t value_bytes = (uint32_t)slot->value_count * 4;
	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
	SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { slot->upload, 0 },
						  &(SDL_GPUBufferRegion) { slot->texels, 0, texel_bytes }, false);
	if (slot->entry_count)
		SDL_UploadToGPUBuffer(
			copy, &(SDL_GPUTransferBufferLocation) { slot->upload, light->entries_at },
			&(SDL_GPUBufferRegion) { slot->entries, 0, slot->entry_count * (16u + TILE_TEXELS * 4u) }, false);
	SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { slot->upload, light->zero_at },
						  &(SDL_GPUBufferRegion) { slot->out, value_bytes, 4 }, false);
	if (slot->points)
		SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { slot->upload, light->points_at },
							  &(SDL_GPUBufferRegion) { slot->points, 0, tiles * TILE_TEXELS * EMISSIVE_GPU_TEXEL_POINTS * 16 },
							  false);
	SDL_EndGPUCopyPass(copy);

	LightParams params = light->base;
	params.entry_base = slot->entry_base;
	params.entry_count = slot->entry_count;
	params.tile_base = slot->tile_first;
	params.tile_count = tiles;
	params.rays_at = (uint32_t)slot->value_count;
	uint32_t gx, gy;
	SDL_GPUBuffer* reads[8] = { slot->texels,       slot->entries,
								light->scene,       light->tree,
								light->bvh,         gpu->compute.empty,
								gpu->compute.empty, slot->points ? slot->points : gpu->compute.empty };
	compute_gpu_groups(slot->entry_count, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(gpu, commands,
						  light->in->omni ? EMISSIVE_PIPELINE_ESTIMATE_OMNI : EMISSIVE_PIPELINE_ESTIMATE,
						  reads, 8, slot->estimates, &params, sizeof params, gx, gy, 1);
	reads[5] = slot->estimates;
	compute_gpu_groups(tiles, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(gpu, commands, EMISSIVE_PIPELINE_TOTAL, reads, 8, slot->totals, &params,
						  sizeof params, gx, gy, 1);
	reads[6] = slot->totals;
	compute_gpu_groups(slot->entry_count, &gx, &gy, &params.stride);
	emissive_gpu_dispatch(gpu, commands,
						  light->in->omni ? EMISSIVE_PIPELINE_SAMPLE_OMNI : EMISSIVE_PIPELINE_SAMPLE, reads,
						  8, slot->out, &params, sizeof params, gx, gy, 1);

	copy = SDL_BeginGPUCopyPass(commands);
	SDL_DownloadFromGPUBuffer(copy, &(SDL_GPUBufferRegion) { slot->out, 0, value_bytes + 4 },
							  &(SDL_GPUTransferBufferLocation) { slot->download, 0 });
	SDL_EndGPUCopyPass(copy);
	slot->fence = compute_gpu_submit(commands);
	return slot->fence != NULL;
}

/* Waits for the batch and copies or adds its light into `values`. */
static bool read_batch(Light* light, Slot* slot, float* values, uint64_t* rays) {
	const bool done = compute_gpu_wait(&light->gpu->compute, slot->fence);
	slot->fence = NULL;
	const uint8_t* mapped =
		done ? SDL_MapGPUTransferBuffer(light->gpu->compute.device, slot->download, false) : NULL;
	if (!mapped)
		return false;
	if (light->in->add) {
		const float* batch = (const float*)mapped;
		for (size_t i = 0; i < slot->value_count; ++i)
			values[slot->value_base + i] += batch[i];
	} else {
		memcpy(values + slot->value_base, mapped, slot->value_count * sizeof *values);
	}
	uint32_t batch_rays;
	memcpy(&batch_rays, mapped + slot->value_count * 4, 4);
	*rays += batch_rays;
	SDL_UnmapGPUTransferBuffer(light->gpu->compute.device, slot->download);
	return true;
}

EmissiveGpuResult emissive_gpu_light(AeronEmissiveLightGpu* gpu, const EmissiveGpuLightInput* in,
									 float* values, uint64_t* rays) {
	Light light = { .gpu = gpu, .in = in, .entry_total = in->reach_first[in->tile_count] };
	EmissiveGpuResult result = upload_scene(&light);
	if (result == EMISSIVE_GPU_DONE && !make_slots(&light))
		result = EMISSIVE_GPU_NO_ROOM;
	/* Fill batch b while the GPU works on batch b - 1, then submit it, so
	 * that the GPU always has work, then read batch b - 1. */
	Slot* previous = NULL;
	for (uint32_t first = 0, end, b = 0; result == EMISSIVE_GPU_DONE && first < in->tile_count;
		 first = end, ++b) {
		end = batch_end(in, first);
		Slot* slot = &light.slots[b % 2];
		set_batch(&light, slot, first, end);
		if (!fill_batch(&light, slot) || !submit_batch(&light, slot) ||
			(previous && !read_batch(&light, previous, values, rays)))
			result = EMISSIVE_GPU_NO_ROOM;
		previous = slot;
	}
	if (result == EMISSIVE_GPU_DONE && previous && !read_batch(&light, previous, values, rays))
		result = EMISSIVE_GPU_NO_ROOM;
	for (int s = 0; s < 2; ++s) {
		Slot* slot = &light.slots[s];
		if (slot->fence)
			compute_gpu_wait(&gpu->compute, slot->fence);
		compute_gpu_release(&gpu->compute, slot->texels);
		compute_gpu_release(&gpu->compute, slot->entries);
		compute_gpu_release(&gpu->compute, slot->estimates);
		compute_gpu_release(&gpu->compute, slot->totals);
		compute_gpu_release(&gpu->compute, slot->out);
		compute_gpu_release(&gpu->compute, slot->points);
		compute_gpu_release_transfer(&gpu->compute, slot->upload);
		compute_gpu_release_transfer(&gpu->compute, slot->download);
	}
	free(light.sorted);
	free(light.emitter_first);
	free(light.owned);
	compute_gpu_release(&gpu->compute, light.scene);
	compute_gpu_release(&gpu->compute, light.tree);
	compute_gpu_release(&gpu->compute, light.bvh);
	return result;
}
