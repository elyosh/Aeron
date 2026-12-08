#include "cnn.h"

#include "tza.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A thread of a convolution computes CONV_BLOCK x CONV_BLOCK texels of
 * CONV_OCB output channels, in groups of CONV_GROUP x CONV_GROUP threads
 * (shaders/cnn_conv.hlsli's BLOCK, OCB and GROUP). The weights and biases
 * have their output channels padded to a multiple of CONV_OCB. */
#define CONV_OCB 8u
#define CONV_BLOCK 2u
#define CONV_GROUP 8u

/* CMakeLists.txt embeds the convolution shaders in the library. */
extern const ComputeShaders cnn_shaders;

/* Each shader name is "cnn_conv" followed by the kind's ending and the
 * precision's ending (CMakeLists.txt). */
static const char* const KIND_NAMES[CNN_CONV_KINDS] = {
	[CNN_CONV] = "",       [CNN_CONV_POOL] = "_pool", [CNN_CONV_DOWN] = "_down",
	[CNN_CONV_UP] = "_up", [CNN_CONV_CAT] = "_cat",   [CNN_CONV_UP_CAT] = "_up_cat",
};

static const char* const PRECISION_NAMES[] = {
	[CNN_FLOAT] = "",
	[CNN_HALF_VALUES] = "_half_values",
	[CNN_HALF] = "_half",
};

/* Matches the Params of shaders/cnn_conv.hlsli. */
typedef struct ConvParams {
	uint32_t h, w, c0, c1;
	uint32_t oc, y0, y1, never;
	int32_t src0_row0;
	uint32_t src0_rows;
	int32_t src1_row0;
	uint32_t src1_rows;
	int32_t add_row0;
	uint32_t add_rows;
	int32_t dst_row0;
	uint32_t dst_rows;
	uint32_t relu, add_on;
	float leak;
	uint32_t pad;
} ConvParams;

static uint32_t even(uint32_t n) { return (n + 1) & ~1u; }

bool cnn_open(Cnn* cnn, ComputeGpu* gpu, uint32_t kinds, CnnPrecision precision) {
	memset(cnn, 0, sizeof *cnn);
	cnn->gpu = gpu;
	for (int k = 0; k < CNN_CONV_KINDS; ++k) {
		if (!(kinds & (1u << k)))
			continue;
		char name[64];
		if (gpu->half && precision != CNN_FLOAT) {
			snprintf(name, sizeof name, "cnn_conv%s%s", KIND_NAMES[k], PRECISION_NAMES[precision]);
			cnn->pipelines[k] = compute_gpu_pipeline(gpu, &cnn_shaders, name, 5, CONV_GROUP, CONV_GROUP);
			cnn->half |= cnn->pipelines[k] != NULL;
		}
		if (!cnn->pipelines[k]) {
			snprintf(name, sizeof name, "cnn_conv%s", KIND_NAMES[k]);
			cnn->pipelines[k] = compute_gpu_pipeline(gpu, &cnn_shaders, name, 5, CONV_GROUP, CONV_GROUP);
		}
		if (!cnn->pipelines[k]) {
			cnn_close(cnn);
			return false;
		}
	}
	return true;
}

void cnn_close(Cnn* cnn) {
	for (int k = 0; k < CNN_CONV_KINDS; ++k)
		if (cnn->pipelines[k])
			SDL_ReleaseGPUComputePipeline(cnn->gpu->device, cnn->pipelines[k]);
	memset(cnn, 0, sizeof *cnn);
}

bool cnn_load_conv(ComputeGpu* gpu, const void* file, size_t size, const char* name, uint32_t c0, uint32_t c1,
				   uint32_t oc, CnnConv* out) {
	memset(out, 0, sizeof *out);
	char key[64];
	TzaTensor w, b;
	const uint32_t ic = c0 + c1;
	snprintf(key, sizeof key, "%s.weight", name);
	if (!tza_find(file, size, key, &w) || w.rank != 4 || w.dims[2] != 3 || w.dims[3] != 3 ||
		w.dims[1] != ic || (oc && w.dims[0] != oc)) {
		SDL_SetError("the network's weights have no convolution %s of the expected size", name);
		return false;
	}
	snprintf(key, sizeof key, "%s.bias", name);
	if (!tza_find(file, size, key, &b) || b.rank != 1 || b.dims[0] != w.dims[0]) {
		SDL_SetError("the network's weights have no bias for %s", name);
		return false;
	}
	/* The shader reads the input channels of each tensor from an even
	 * channel, so the weights of src1's channels start at even(c0). */
	oc = w.dims[0];
	const uint32_t shader_ic = even(c0) + even(c1);
	const uint32_t padded = (oc + CONV_OCB - 1) / CONV_OCB * CONV_OCB;
	float* weights = calloc((size_t)shader_ic * 9 * padded, sizeof *weights);
	float* biases = calloc(padded, sizeof *biases);
	bool ok = weights && biases;
	if (!ok)
		SDL_OutOfMemory();
	for (uint32_t o = 0; ok && o < oc; ++o) {
		biases[o] = tza_value(&b, o);
		for (uint32_t i = 0; i < ic; ++i) {
			const uint32_t si = i < c0 ? i : even(c0) + i - c0;
			for (uint32_t k = 0; k < 9; ++k)
				weights[((size_t)si * 9 + k) * padded + o] = tza_value(&w, ((uint64_t)o * ic + i) * 9 + k);
		}
	}
	out->c0 = even(c0);
	out->c1 = even(c1);
	out->oc = oc;
	if (ok) {
		out->weight = compute_gpu_upload(gpu, weights, (uint64_t)shader_ic * 9 * padded * sizeof *weights);
		out->bias = compute_gpu_upload(gpu, biases, (uint64_t)padded * sizeof *biases);
		ok = out->weight && out->bias;
	}
	free(weights);
	free(biases);
	if (!ok)
		cnn_free_conv(gpu, out);
	return ok;
}

void cnn_free_conv(ComputeGpu* gpu, CnnConv* conv) {
	compute_gpu_release(gpu, conv->weight);
	compute_gpu_release(gpu, conv->bias);
	conv->weight = conv->bias = NULL;
}

CnnTensor cnn_tensor(SDL_GPUBuffer* buffer, uint32_t channels, uint32_t h) {
	return (CnnTensor) { buffer, channels, 0, h };
}

CnnTensor cnn_band(SDL_GPUBuffer* buffer, uint32_t channels, int64_t row0, uint32_t rows) {
	return (CnnTensor) { buffer, channels, (int32_t)row0, rows };
}

uint64_t cnn_tensor_bytes(uint32_t channels, uint32_t h, uint32_t w) {
	return (uint64_t)even(channels) / 2 * h * w * 4;
}

void cnn_conv(const Cnn* cnn, SDL_GPUCommandBuffer* commands, CnnConvKind kind, const CnnConv* conv,
			  CnnTensor src0, CnnTensor src1, CnnTensor add, CnnTensor dst, uint32_t h, uint32_t w,
			  int64_t y0, int64_t y1) {
	y0 = y0 < 0 ? 0 : y0;
	y1 = y1 > (int64_t)h ? (int64_t)h : y1;
	if (y0 >= y1)
		return;
	const bool cat = kind == CNN_CONV_CAT || kind == CNN_CONV_UP_CAT;
	SDL_assert(even(src0.channels) == conv->c0 && (cat ? even(src1.channels) : 0) == conv->c1);
	const ConvParams params = {
		.h = h,
		.w = w,
		.c0 = conv->c0,
		.c1 = conv->c1,
		.oc = conv->oc,
		.y0 = (uint32_t)y0,
		.y1 = (uint32_t)y1,
		.src0_row0 = src0.row0,
		.src0_rows = src0.rows,
		.src1_row0 = src1.row0,
		.src1_rows = src1.rows,
		.add_row0 = add.row0,
		.add_rows = add.rows,
		.dst_row0 = dst.row0,
		.dst_rows = dst.rows,
		.relu = conv->relu ? 1u : 0u,
		.add_on = add.buffer ? 1u : 0u,
		.leak = conv->leak,
	};
	SDL_GPUBuffer* empty = cnn->gpu->empty;
	SDL_GPUBuffer* reads[5] = { src0.buffer, cat ? src1.buffer : empty, add.buffer ? add.buffer : empty,
								conv->weight, conv->bias };
	const uint32_t tile = CONV_GROUP * CONV_BLOCK;
	compute_gpu_dispatch(commands, cnn->pipelines[kind], reads, 5, dst.buffer, &params, sizeof params,
						 (w + tile - 1) / tile, (uint32_t)(y1 - y0 + tile - 1) / tile,
						 (conv->oc + CONV_OCB - 1) / CONV_OCB);
}

bool cnn_network_path(const char* name, char* out, size_t cap) {
	static const char* const FOLDERS[] = { "networks", "resources/aeron/networks" };
	const char* base = SDL_GetBasePath();
	for (size_t i = 0; base && i < SDL_arraysize(FOLDERS); ++i) {
		const int length = snprintf(out, cap, "%s%s/%s", base, FOLDERS[i], name);
		SDL_PathInfo info;
		if (length > 0 && (size_t)length < cap && SDL_GetPathInfo(out, &info) &&
			info.type == SDL_PATHTYPE_FILE)
			return true;
	}
	return false;
}
