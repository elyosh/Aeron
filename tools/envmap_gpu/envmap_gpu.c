#include "envmap_gpu.h"

#include <SDL3/SDL.h>

#include <float.h>
#include <stdlib.h>
#include <string.h>

extern const ComputeShaders envmap_gpu_shaders;

/* This must match Params in shaders/envmap_ggx.comp.hlsl. */
typedef struct GgxParams {
	uint32_t size, count, src_size, src_levels;
	uint32_t stride, out_at, samples_at, pad;
	uint32_t level_at[16];
} GgxParams;

/* Counts the floats in the levels of a cube, starting at level `first`. */
static size_t cube_floats(const EnvCube* cube, int first) {
	size_t floats = 0;
	for (int level = first; level < cube->level_count; ++level) {
		const size_t n = (size_t)envmap_level_size(cube, level);
		floats += 6u * n * n * 3u;
	}
	return floats;
}

/* Copies the levels of `cube`, starting at `first`, to `out`. When `in` is given,
 * this copies from `in` to the levels instead. */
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

SDL_GPUShaderFormat envmap_gpu_formats(void) {
	return compute_shader_formats(&envmap_gpu_shaders, "envmap_ggx");
}

bool envmap_gpu_open(EnvmapGpu* gpu, ComputeGpu* compute) {
	gpu->compute = compute;
	gpu->ggx = compute_gpu_pipeline(compute, &envmap_gpu_shaders, "envmap_ggx", 2, 64, 1);
	return gpu->ggx != NULL;
}

void envmap_gpu_close(EnvmapGpu* gpu) {
	if (gpu->ggx)
		SDL_ReleaseGPUComputePipeline(gpu->compute->device, gpu->ggx);
	memset(gpu, 0, sizeof *gpu);
}

bool envmap_gpu_ggx_prefilter(EnvmapGpu* gpu, EnvCube* out, const EnvCube* src, unsigned count, int samples,
							  int jobs) {
	ComputeGpu* compute = gpu->compute;
	const int levels = count ? out[0].level_count : 0;
	if (levels < 2 || levels > 16 || src[0].level_count > 16)
		return SDL_SetError("the GPU blur doesn't support this cube size");
	/* The samples depend only on the sizes, so every cube uses the same ones. */
	const size_t level_samples = (size_t)samples;
	float (*sample_data)[4] = malloc((size_t)(levels - 1) * level_samples * sizeof *sample_data);
	EnvGgxSample* list = malloc(level_samples * sizeof *list);
	if (!sample_data || !list) {
		free(sample_data);
		free(list);
		return SDL_OutOfMemory();
	}
	uint32_t kept[16] = { 0 };
	float min_lod = FLT_MAX;
	for (int level = 1; level < levels; ++level) {
		kept[level] = (uint32_t)envmap_ggx_samples(list, samples, &out[0], &src[0], level);
		for (uint32_t k = 0; k < kept[level]; ++k) {
			float* d = sample_data[(size_t)(level - 1) * level_samples + k];
			d[0] = list[k].l[0];
			d[1] = list[k].l[1];
			d[2] = list[k].l[2];
			d[3] = list[k].lod;
			min_lod = min_lod < list[k].lod ? min_lod : list[k].lod;
		}
	}
	free(list);
	/* A large sky doesn't fit in a GPU buffer, but no sample reads its largest
	 * levels. Only upload the levels that the samples read. */
	const int first = min_lod < (float)src[0].level_count ? (int)min_lod : 0;
	for (int level = 1; level < levels; ++level)
		for (uint32_t k = 0; k < kept[level]; ++k)
			sample_data[(size_t)(level - 1) * level_samples + k][3] -= (float)first;
	GgxParams base = { .src_size = (uint32_t)envmap_level_size(&src[0], first),
					   .src_levels = (uint32_t)(src[0].level_count - first) };
	size_t at = 0;
	for (int level = first; level < src[0].level_count; ++level) {
		base.level_at[level - first] = (uint32_t)at;
		const size_t n = (size_t)envmap_level_size(&src[0], level);
		at += 6u * n * n * 3u;
	}
	const uint64_t src_bytes = cube_floats(&src[0], first) * sizeof(float);
	const uint64_t out_bytes = cube_floats(&out[0], 1) * sizeof(float);
	const uint64_t sample_bytes = (uint64_t)(levels - 1) * level_samples * sizeof *sample_data;

	SDL_GPUBuffer* samples_buffer = compute_gpu_upload(compute, sample_data, sample_bytes);
	SDL_GPUBuffer* src_buffer = samples_buffer ? compute_gpu_buffer(compute, src_bytes, false) : NULL;
	SDL_GPUBuffer* out_buffer = src_buffer ? compute_gpu_buffer(compute, out_bytes, true) : NULL;
	SDL_GPUTransferBuffer* upload = out_buffer ? compute_gpu_transfer(compute, src_bytes, true) : NULL;
	SDL_GPUTransferBuffer* download = upload ? compute_gpu_transfer(compute, out_bytes, false) : NULL;
	free(sample_data);
	bool ok = download != NULL;
	SDL_GPUDevice* device = compute->device;
	for (unsigned p = 0; ok && p < count; ++p) {
		float* mapped = SDL_MapGPUTransferBuffer(device, upload, false);
		ok = mapped != NULL;
		if (!ok)
			break;
		copy_levels(&src[p], first, mapped, NULL);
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
			compute_gpu_dispatch(commands, gpu->ggx, reads, 2, out_buffer, &params, sizeof params, gx, gy, 1);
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
	for (unsigned p = 0; ok && p < count; ++p)
		envmap_ggx_prefilter_level(&out[p], &src[p], 0, samples, jobs);
	return ok;
}
