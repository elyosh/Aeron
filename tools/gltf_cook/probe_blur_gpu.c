#include "probe_blur_gpu.h"

#include "emissive_light_gpu.h"

#include <stdlib.h>
#include <string.h>

/* The Params of shaders/probe_ggx.comp.hlsl. */
typedef struct GgxParams {
	uint32_t size, count, src_size, src_levels;
	uint32_t stride, out_at, samples_at, pad;
	uint32_t level_at[16];
} GgxParams;

/* The floats of a cube's levels from `first` to its last. */
static size_t cube_floats(const EnvCube* cube, int first) {
	size_t floats = 0;
	for (int level = first; level < cube->level_count; ++level) {
		const size_t n = (size_t)envmap_level_size(cube, level);
		floats += 6u * n * n * 3u;
	}
	return floats;
}

/* Copies the levels of `cube` from `first` into `out`, or from `in` into
 * them when `in` is given, each level's faces in order. */
static void copy_levels(const EnvCube* cube, int first, float* out, const float* in) {
	size_t at = 0;
	for (int level = first; level < cube->level_count; ++level) {
		const size_t n = (size_t)envmap_level_size(cube, level);
		const size_t face = n * n * 3u;
		for (int f = 0; f < 6; ++f, at += face)
			if (in)
				memcpy(cube->faces[level][f], in + at, face * sizeof *in);
			else
				memcpy(out + at, cube->faces[level][f], face * sizeof *out);
	}
}

bool probe_blur_gpu(void* context, EnvCube* out, const EnvCube* src, unsigned count, int samples) {
	AeronEmissiveLightGpu* gpu = context;
	ComputeGpu* compute = &gpu->compute;
	const int levels = out[0].level_count;
	if (!count || levels < 2 || src[0].level_count > 16)
		return false;
	/* Each level's samples, from level 1. They depend only on the sizes,
	 * which are the same for every probe. */
	const size_t level_samples = (size_t)samples;
	float(*sample_data)[4] = malloc((size_t)(levels - 1) * level_samples * sizeof *sample_data);
	EnvGgxSample* list = malloc(level_samples * sizeof *list);
	uint32_t kept[16] = { 0 };
	bool ok = sample_data && list;
	for (int level = 1; ok && level < levels; ++level) {
		kept[level] = (uint32_t)envmap_ggx_samples(list, samples, &out[0], &src[0], level);
		for (uint32_t k = 0; k < kept[level]; ++k) {
			float* d = sample_data[(size_t)(level - 1) * level_samples + k];
			d[0] = list[k].l[0];
			d[1] = list[k].l[1];
			d[2] = list[k].l[2];
			d[3] = list[k].lod;
		}
	}
	free(list);
	if (!ok) {
		free(sample_data);
		return false;
	}
	GgxParams base = { .src_size = (uint32_t)src[0].size, .src_levels = (uint32_t)src[0].level_count };
	size_t at = 0;
	for (int level = 0; level < src[0].level_count; ++level) {
		base.level_at[level] = (uint32_t)at;
		const size_t n = (size_t)envmap_level_size(&src[0], level);
		at += 6u * n * n * 3u;
	}
	const uint64_t src_bytes = cube_floats(&src[0], 0) * sizeof(float);
	const uint64_t out_bytes = cube_floats(&out[0], 1) * sizeof(float);
	const uint64_t sample_bytes = (uint64_t)(levels - 1) * level_samples * sizeof *sample_data;

	emissive_gpu_lock(gpu);
	SDL_GPUBuffer* samples_buffer = compute_gpu_upload(compute, sample_data, sample_bytes);
	SDL_GPUBuffer* src_buffer = compute_gpu_buffer(compute, src_bytes, false);
	SDL_GPUBuffer* out_buffer = compute_gpu_buffer(compute, out_bytes, true);
	SDL_GPUTransferBuffer* upload = compute_gpu_transfer(compute, src_bytes, true);
	SDL_GPUTransferBuffer* download = compute_gpu_transfer(compute, out_bytes, false);
	free(sample_data);
	ok = samples_buffer && src_buffer && out_buffer && upload && download;
	SDL_GPUDevice* device = compute->device;
	for (unsigned p = 0; ok && p < count; ++p) {
		float* mapped = SDL_MapGPUTransferBuffer(device, upload, false);
		ok = mapped != NULL;
		if (!ok)
			break;
		copy_levels(&src[p], 0, mapped, NULL);
		SDL_UnmapGPUTransferBuffer(device, upload);
		SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(device);
		ok = commands != NULL;
		if (!ok)
			break;
		SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
		SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { upload, 0 },
							  &(SDL_GPUBufferRegion) { src_buffer, 0, (uint32_t)src_bytes }, false);
		SDL_EndGPUCopyPass(copy);
		SDL_GPUBuffer* reads[2] = { src_buffer, samples_buffer };
		uint32_t out_at = 0;
		for (int level = 1; level < levels; ++level) {
			const uint32_t n = (uint32_t)envmap_level_size(&out[p], level);
			GgxParams params = base;
			params.size = n;
			params.count = kept[level];
			params.out_at = out_at;
			params.samples_at = (uint32_t)((size_t)(level - 1) * level_samples);
			uint32_t gx, gy;
			compute_gpu_groups((6u * n * n + 63u) / 64u, &gx, &gy, &params.stride);
			emissive_gpu_dispatch(gpu, commands, EMISSIVE_PIPELINE_PROBE_GGX, reads, 2, out_buffer, &params,
								  sizeof params, gx, gy, 1);
			out_at += 6u * n * n * 3u;
		}
		copy = SDL_BeginGPUCopyPass(commands);
		SDL_DownloadFromGPUBuffer(copy, &(SDL_GPUBufferRegion) { out_buffer, 0, (uint32_t)out_bytes },
								  &(SDL_GPUTransferBufferLocation) { download, 0 });
		SDL_EndGPUCopyPass(copy);
		ok = compute_gpu_wait(compute, compute_gpu_submit(commands));
		const float* result = ok ? SDL_MapGPUTransferBuffer(device, download, false) : NULL;
		ok = result != NULL;
		if (!ok)
			break;
		copy_levels(&out[p], 1, NULL, result);
		SDL_UnmapGPUTransferBuffer(device, download);
	}
	compute_gpu_release(compute, samples_buffer);
	compute_gpu_release(compute, src_buffer);
	compute_gpu_release(compute, out_buffer);
	compute_gpu_release_transfer(compute, upload);
	compute_gpu_release_transfer(compute, download);
	emissive_gpu_unlock(gpu);
	/* Level 0 is the source at its own size. */
	for (unsigned p = 0; ok && p < count; ++p)
		envmap_ggx_prefilter_level(&out[p], &src[p], 0, samples, 1);
	return ok;
}
