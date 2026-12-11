#include "emissive_light_denoise.h"

#include "emissive_light_model.h"
#include "envmap.h"

#include <math.h>
#include <stdio.h> /* TEST ONLY */
#include <stdlib.h>
#include <string.h>

#define TILE AERON_FLIGHT_EMISSIVE_LIGHT_TILE
#define TILE_TEXELS AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS
#define NONE UINT32_MAX
/* After the fill, the texels outside the reached charts are smoothed this
 * many times, with the reached charts' texels fixed. */
#define SMOOTH_STEPS 16
#define SMOOTH_CHUNK 16384u
/* The network's layers at full and half size run in bands of this many rows
 * at half size, so that their tensors only exist for one band. */
#define BAND 120u

/* ---- The network --------------------------------------------------------- */

typedef struct InputParams {
	uint32_t h, w, image_h, image_w;
	float scale, norm;
	uint32_t stride, pad;
} InputParams;

typedef struct OutputParams {
	uint32_t w, image_w, y0, rows, src_rows;
	float output_scale, denorm;
	uint32_t stride;
} OutputParams;

typedef struct Network {
	AeronEmissiveLightGpu* gpu;
	uint32_t image_w, image_h;
	uint32_t w, h;        /* padded to a multiple of 16 */
	SDL_GPUBuffer* color; /* the image: RGB per texel, top row first */
	SDL_GPUBuffer *input, *pool1, *pool2, *pool3, *pool4;
	/* The layers at 1/16, 1/8 and 1/4 size take turns in x and y. */
	SDL_GPUBuffer *x, *y;
	/* The bands: enc_conv0 and dec_conv1b in band0, dec_conv2a and
	 * dec_conv0 in band_a, dec_conv2b in band_b, dec_conv1a in band_c. */
	SDL_GPUBuffer *band0, *band_a, *band_b, *band_c;
	SDL_GPUTransferBuffer *upload[2], *download[2];
} Network;

static bool make_network(Network* n, AeronEmissiveLightGpu* gpu, uint32_t image_w, uint32_t image_h) {
	n->gpu = gpu;
	n->image_w = image_w;
	n->image_h = image_h;
	n->w = (image_w + 15) / 16 * 16;
	n->h = (image_h + 15) / 16 * 16;
	/* The tensors hold half floats (cnn.h). So a channel takes 2 bytes per
	 * texel, and the input's 3 channels take as much space as 4. */
	const uint64_t full = (uint64_t)n->w * n->h * 2, image = (uint64_t)image_w * image_h * 12;
	const uint64_t row = (uint64_t)n->w * 2;
	n->color = compute_gpu_buffer(&gpu->compute, image, true);
	n->input = compute_gpu_buffer(&gpu->compute, 4 * full, true);
	n->pool1 = compute_gpu_buffer(&gpu->compute, 32 * full / 4, true);
	n->pool2 = compute_gpu_buffer(&gpu->compute, 48 * full / 16, true);
	n->pool3 = compute_gpu_buffer(&gpu->compute, 64 * full / 64, true);
	n->pool4 = compute_gpu_buffer(&gpu->compute, 80 * full / 256, true);
	n->x = compute_gpu_buffer(&gpu->compute, 96 * full / 16, true);
	n->y = compute_gpu_buffer(&gpu->compute, 96 * full / 16, true);
	n->band0 = compute_gpu_buffer(&gpu->compute, 32 * (2 * BAND + 2) * row, true);
	n->band_a = compute_gpu_buffer(&gpu->compute, 64 * (BAND + 6) * row / 2, true);
	n->band_b = compute_gpu_buffer(&gpu->compute, 64 * (BAND + 4) * row / 2, true);
	n->band_c = compute_gpu_buffer(&gpu->compute, 64 * (2 * BAND + 4) * row, true);
	bool ok = n->color && n->input && n->pool1 && n->pool2 && n->pool3 && n->pool4 && n->x && n->y &&
			  n->band0 && n->band_a && n->band_b && n->band_c;
	for (int s = 0; s < 2 && ok; ++s) {
		n->upload[s] = compute_gpu_transfer(&gpu->compute, image, true);
		n->download[s] = compute_gpu_transfer(&gpu->compute, image, false);
		ok = n->upload[s] && n->download[s];
	}
	return ok;
}

static void free_network(Network* n) {
	AeronEmissiveLightGpu* gpu = n->gpu;
	SDL_GPUBuffer* buffers[] = { n->color, n->input, n->pool1, n->pool2,  n->pool3,  n->pool4,
								 n->x,     n->y,     n->band0, n->band_a, n->band_b, n->band_c };
	for (size_t i = 0; i < sizeof buffers / sizeof *buffers; ++i)
		compute_gpu_release(&gpu->compute, buffers[i]);
	for (int s = 0; s < 2; ++s) {
		compute_gpu_release_transfer(&gpu->compute, n->upload[s]);
		compute_gpu_release_transfer(&gpu->compute, n->download[s]);
	}
}

/* Runs `layer` at convolution size h x w on rows [y0, y1), clipped to the
 * tensor. */
static void conv(const Network* n, SDL_GPUCommandBuffer* commands, EmissiveDenoiseLayer layer,
				 CnnConvKind kind, CnnTensor src0, CnnTensor src1, CnnTensor dst, uint32_t h, uint32_t w,
				 int64_t y0, int64_t y1) {
	const CnnTensor none = { 0 };
	cnn_conv(&n->gpu->denoiser, commands, kind, &n->gpu->layers[layer], src0, src1, none, dst, h, w, y0, y1);
}

/* Records the network on the image in `color`, with the input scale
 * `scale`. The output is only written in the bands where needed[b] is set:
 * rows [2 BAND b, 2 BAND (b + 1)) of the image. */
static void record_network(const Network* n, SDL_GPUCommandBuffer* commands, float scale,
						   const uint8_t* needed) {
	AeronEmissiveLightGpu* gpu = n->gpu;
	const uint32_t H = n->h, W = n->w;
	const CnnTensor none = { 0 };
	uint32_t gx, gy;
	InputParams input = { H, W, n->image_h, n->image_w, scale, 1.0f / logf(65505.0f), 0, 0 };
	compute_gpu_groups((H * W + 63) / 64, &gx, &gy, &input.stride);
	emissive_gpu_dispatch(gpu, commands, EMISSIVE_PIPELINE_DENOISE_INPUT, &n->color, 1, n->input, &input,
						  sizeof input, gx, gy, 1);
	const CnnTensor in = cnn_tensor(n->input, 3, H);
	const CnnTensor pool1 = cnn_tensor(n->pool1, 32, H / 2), pool2 = cnn_tensor(n->pool2, 48, H / 4);
	const CnnTensor pool3 = cnn_tensor(n->pool3, 64, H / 8), pool4 = cnn_tensor(n->pool4, 80, H / 16);

	/* The encoder's full size layers, a band at a time. */
	for (int64_t b0 = 0; b0 < H / 2; b0 += BAND) {
		const int64_t f0 = 2 * b0, f1 = f0 + 2 * BAND;
		const CnnTensor e0 = cnn_band(n->band0, 32, f0 - 1, 2 * BAND + 2);
		conv(n, commands, EMISSIVE_ENC_CONV0, CNN_CONV, in, none, e0, H, W, f0 - 1, f1 + 1);
		conv(n, commands, EMISSIVE_ENC_CONV1, CNN_CONV_POOL, e0, none, pool1, H, W, f0, f1);
	}
	conv(n, commands, EMISSIVE_ENC_CONV2, CNN_CONV_POOL, pool1, none, pool2, H / 2, W / 2, 0, H / 2);
	conv(n, commands, EMISSIVE_ENC_CONV3, CNN_CONV_POOL, pool2, none, pool3, H / 4, W / 4, 0, H / 4);
	conv(n, commands, EMISSIVE_ENC_CONV4, CNN_CONV_POOL, pool3, none, pool4, H / 8, W / 8, 0, H / 8);
	conv(n, commands, EMISSIVE_ENC_CONV5A, CNN_CONV, pool4, none, cnn_tensor(n->x, 96, H / 16), H / 16,
		 W / 16, 0, H / 16);
	conv(n, commands, EMISSIVE_ENC_CONV5B, CNN_CONV, cnn_tensor(n->x, 96, H / 16), none,
		 cnn_tensor(n->y, 96, H / 16), H / 16, W / 16, 0, H / 16);
	conv(n, commands, EMISSIVE_DEC_CONV4A, CNN_CONV_UP_CAT, cnn_tensor(n->y, 96, H / 16), pool3,
		 cnn_tensor(n->x, 112, H / 8), H / 8, W / 8, 0, H / 8);
	conv(n, commands, EMISSIVE_DEC_CONV4B, CNN_CONV, cnn_tensor(n->x, 112, H / 8), none,
		 cnn_tensor(n->y, 112, H / 8), H / 8, W / 8, 0, H / 8);
	conv(n, commands, EMISSIVE_DEC_CONV3A, CNN_CONV_UP_CAT, cnn_tensor(n->y, 112, H / 8), pool2,
		 cnn_tensor(n->x, 96, H / 4), H / 4, W / 4, 0, H / 4);
	conv(n, commands, EMISSIVE_DEC_CONV3B, CNN_CONV, cnn_tensor(n->x, 96, H / 4), none,
		 cnn_tensor(n->y, 96, H / 4), H / 4, W / 4, 0, H / 4);
	const CnnTensor d3b = cnn_tensor(n->y, 96, H / 4);

	/* The decoder's half and full size layers, a band at a time, where the
	 * output is needed. Each layer computes the rows that the next one
	 * reads: one more on both sides per 3 x 3 convolution. */
	for (int64_t b0 = 0, b = 0; b0 < H / 2; b0 += BAND, ++b) {
		if (!needed[b])
			continue;
		const int64_t b1 = b0 + BAND < H / 2 ? b0 + BAND : H / 2;
		const CnnTensor d2a = cnn_band(n->band_a, 64, b0 - 3, BAND + 6);
		const CnnTensor d2b = cnn_band(n->band_b, 64, b0 - 2, BAND + 4);
		const CnnTensor d1a = cnn_band(n->band_c, 64, 2 * b0 - 2, 2 * BAND + 4);
		const CnnTensor d1b = cnn_band(n->band0, 32, 2 * b0 - 1, 2 * BAND + 2);
		const CnnTensor d0 = cnn_band(n->band_a, 3, 2 * b0, 2 * BAND);
		conv(n, commands, EMISSIVE_DEC_CONV2A, CNN_CONV_UP_CAT, d3b, pool1, d2a, H / 2, W / 2, b0 - 3,
			 b1 + 3);
		conv(n, commands, EMISSIVE_DEC_CONV2B, CNN_CONV, d2a, none, d2b, H / 2, W / 2, b0 - 2, b1 + 2);
		conv(n, commands, EMISSIVE_DEC_CONV1A, CNN_CONV_UP_CAT, d2b, in, d1a, H, W, 2 * b0 - 2, 2 * b1 + 2);
		conv(n, commands, EMISSIVE_DEC_CONV1B, CNN_CONV, d1a, none, d1b, H, W, 2 * b0 - 1, 2 * b1 + 1);
		conv(n, commands, EMISSIVE_DEC_CONV0, CNN_CONV, d1b, none, d0, H, W, 2 * b0, 2 * b1);
		const int64_t rows = (2 * b1 < (int64_t)n->image_h ? 2 * b1 : (int64_t)n->image_h) - 2 * b0;
		if (rows <= 0)
			continue;
		OutputParams output = { W,        n->image_w,   (uint32_t)(2 * b0), (uint32_t)rows,
								2 * BAND, 1.0f / scale, logf(65505.0f),     0 };
		compute_gpu_groups((uint32_t)(((uint64_t)rows * n->image_w + 63) / 64), &gx, &gy, &output.stride);
		emissive_gpu_dispatch(gpu, commands, EMISSIVE_PIPELINE_DENOISE_OUTPUT, &n->band_a, 1, n->color,
							  &output, sizeof output, gx, gy, 1);
	}
}

/* ---- The images ---------------------------------------------------------- */

typedef struct Prep {
	const EmissiveDenoiseInput* in;
	uint32_t tiles_x;
	uint32_t* tile_of; /* per tile of the grid: its index, or NONE */
	/* The texels of each chart: [chart_first[c], chart_first[c + 1]) of
	 * chart_texels. */
	uint32_t chart_count;
	uint32_t *chart_first, *chart_texels;
	/* The entries of each emitter: [emitter_first[e], emitter_first[e + 1])
	 * of emitter_entries. */
	uint32_t *emitter_first, *emitter_entries;
	uint32_t* entry_tile;
	uint32_t* entry_of_tile; /* per tile: the entry of the emitter being prepared, or NONE */
	uint32_t* stamp;         /* per chart: 1 + the last emitter that reached it */
	uint32_t* reached;
	uint8_t* needed; /* per band of the network */
	/* The image, and the work space of the fill. */
	float* image;
	uint8_t* filled;
	uint32_t *queue, *padding;
	uint32_t padding_count;
	float* next;
} Prep;

static void free_prep(Prep* p) {
	free(p->tile_of);
	free(p->chart_first);
	free(p->chart_texels);
	free(p->emitter_first);
	free(p->emitter_entries);
	free(p->entry_tile);
	free(p->entry_of_tile);
	free(p->stamp);
	free(p->reached);
	free(p->needed);
	free(p->image);
	free(p->filled);
	free(p->queue);
	free(p->padding);
	free(p->next);
}

static bool make_prep(Prep* p, const EmissiveDenoiseInput* in, uint32_t bands) {
	p->in = in;
	const size_t texels = (size_t)in->width * in->height;
	const uint32_t entries = in->reach_first[in->tile_count];
	const uint32_t emitter_count = in->emitters->count;
	p->tiles_x = in->width / TILE;
	const size_t grid = (size_t)p->tiles_x * (in->height / TILE);
	uint32_t chart_count = 0;
	for (size_t k = 0; k < texels; ++k)
		if (in->owner[k] != NONE && in->charts[in->owner[k]] >= 0 &&
			(uint32_t)in->charts[in->owner[k]] + 1 > chart_count)
			chart_count = (uint32_t)in->charts[in->owner[k]] + 1;
	p->chart_count = chart_count;
	p->tile_of = malloc((grid + 1) * sizeof *p->tile_of);
	p->chart_first = calloc((size_t)chart_count + 2, sizeof *p->chart_first);
	p->chart_texels = malloc((texels + 1) * sizeof *p->chart_texels);
	p->emitter_first = calloc((size_t)emitter_count + 2, sizeof *p->emitter_first);
	p->emitter_entries = malloc(((size_t)entries + 1) * sizeof *p->emitter_entries);
	p->entry_tile = malloc(((size_t)entries + 1) * sizeof *p->entry_tile);
	p->entry_of_tile = malloc(((size_t)in->tile_count + 1) * sizeof *p->entry_of_tile);
	p->stamp = calloc((size_t)chart_count + 1, sizeof *p->stamp);
	p->reached = malloc(((size_t)chart_count + 1) * sizeof *p->reached);
	p->needed = malloc(bands);
	p->image = malloc(texels * 3 * sizeof *p->image);
	p->filled = malloc(texels);
	p->queue = malloc(texels * sizeof *p->queue);
	p->padding = malloc(texels * sizeof *p->padding);
	p->next = malloc(texels * 3 * sizeof *p->next);
	if (!p->tile_of || !p->chart_first || !p->chart_texels || !p->emitter_first || !p->emitter_entries ||
		!p->entry_tile || !p->entry_of_tile || !p->stamp || !p->reached || !p->needed || !p->image ||
		!p->filled || !p->queue || !p->padding || !p->next)
		return false;
	memset(p->tile_of, 0xFF, grid * sizeof *p->tile_of);
	for (uint32_t i = 0; i < in->tile_count; ++i)
		p->tile_of[(size_t)in->tiles[i].y * p->tiles_x + in->tiles[i].x] = i;
	memset(p->entry_of_tile, 0xFF, (size_t)in->tile_count * sizeof *p->entry_of_tile);
	/* Counting sorts: the texels by chart, the entries by emitter. */
	for (size_t k = 0; k < texels; ++k)
		if (in->owner[k] != NONE && in->charts[in->owner[k]] >= 0)
			++p->chart_first[in->charts[in->owner[k]] + 2];
	for (uint32_t c = 0; c < chart_count; ++c)
		p->chart_first[c + 2] += p->chart_first[c + 1];
	for (size_t k = 0; k < texels; ++k)
		if (in->owner[k] != NONE && in->charts[in->owner[k]] >= 0)
			p->chart_texels[p->chart_first[in->charts[in->owner[k]] + 1]++] = (uint32_t)k;
	for (uint32_t i = 0; i < in->tile_count; ++i)
		for (uint32_t r = in->reach_first[i]; r < in->reach_first[i + 1]; ++r) {
			p->entry_tile[r] = i;
			++p->emitter_first[in->reach[r] + 2];
		}
	for (uint32_t e = 0; e < emitter_count; ++e)
		p->emitter_first[e + 2] += p->emitter_first[e + 1];
	for (uint32_t r = 0; r < entries; ++r)
		p->emitter_entries[p->emitter_first[in->reach[r] + 1]++] = r;
	return true;
}

typedef struct SmoothJob {
	Prep* p;
	uint32_t w, h;
} SmoothJob;

/* The average of each padding texel's neighbours, into `next`. */
static void smooth_chunk(void* context, int index) {
	const SmoothJob* job = context;
	const Prep* p = job->p;
	const uint32_t w = job->w, h = job->h;
	const uint32_t first = (uint32_t)index * SMOOTH_CHUNK;
	const uint32_t end = first + SMOOTH_CHUNK < p->padding_count ? first + SMOOTH_CHUNK : p->padding_count;
	for (uint32_t i = first; i < end; ++i) {
		const uint32_t k = p->padding[i], x = k % w, y = k / w;
		float sum[3] = { 0.0f, 0.0f, 0.0f };
		float count = 0.0f;
		const uint32_t around[4] = { x > 0 ? k - 1 : NONE, x + 1 < w ? k + 1 : NONE, y > 0 ? k - w : NONE,
									 y + 1 < h ? k + w : NONE };
		for (int a = 0; a < 4; ++a) {
			if (around[a] == NONE)
				continue;
			for (int c = 0; c < 3; ++c)
				sum[c] += p->image[3 * (size_t)around[a] + c];
			count += 1.0f;
		}
		for (int c = 0; c < 3; ++c)
			p->next[3 * (size_t)i + c] = sum[c] / count;
	}
}

static void smooth_store(void* context, int index) {
	const SmoothJob* job = context;
	Prep* p = job->p;
	const uint32_t first = (uint32_t)index * SMOOTH_CHUNK;
	const uint32_t end = first + SMOOTH_CHUNK < p->padding_count ? first + SMOOTH_CHUNK : p->padding_count;
	for (uint32_t i = first; i < end; ++i)
		memcpy(&p->image[3 * (size_t)p->padding[i]], &p->next[3 * (size_t)i], 3 * sizeof *p->image);
}

/* Open Image Denoise's autoexposure: the average luminance in bins of at
 * most 16 x 16 texels, then 0.18 / 2^(the mean log2 of the bins' averages
 * above 1e-8). */
static float autoexposure(const float* image, uint32_t w, uint32_t h) {
	const uint32_t bins_h = (h + 15) / 16, bins_w = (w + 15) / 16;
	float sum = 0.0f;
	int count = 0;
	for (uint32_t i = 0; i < bins_h; ++i)
		for (uint32_t j = 0; j < bins_w; ++j) {
			const uint32_t y0 = (uint32_t)((size_t)i * h / bins_h),
						   y1 = (uint32_t)((size_t)(i + 1) * h / bins_h);
			const uint32_t x0 = (uint32_t)((size_t)j * w / bins_w),
						   x1 = (uint32_t)((size_t)(j + 1) * w / bins_w);
			float luminance = 0.0f;
			for (uint32_t y = y0; y < y1; ++y)
				for (uint32_t x = x0; x < x1; ++x) {
					const float* c = &image[((size_t)y * w + x) * 3];
					const float r = isnan(c[0]) ? 0.0f : fmaxf(c[0], 0.0f);
					const float g = isnan(c[1]) ? 0.0f : fmaxf(c[1], 0.0f);
					const float b = isnan(c[2]) ? 0.0f : fmaxf(c[2], 0.0f);
					luminance += 0.212671f * r + 0.715160f * g + 0.072169f * b;
				}
			luminance /= (float)((y1 - y0) * (x1 - x0));
			if (luminance > 1e-8f) {
				sum += log2f(luminance);
				++count;
			}
		}
	return count > 0 ? 0.18f / exp2f(sum / (float)count) : 1.0f;
}

/* Builds emitter e's image: its light at the texels of the charts that it
 * reaches, from the nearest of them elsewhere, then smoothed there. Sets
 * the bands that the network must output. Returns the input scale. */
static float prepare(Prep* p, uint32_t e, const float* values, uint32_t bands) {
	const EmissiveDenoiseInput* in = p->in;
	const uint32_t w = in->width, h = in->height;
	const size_t texels = (size_t)w * h;
	const uint32_t channels = in->emitters->block[e].channels;
	memset(p->needed, 0, bands);
	uint32_t reached_count = 0;
	for (uint32_t j = p->emitter_first[e]; j < p->emitter_first[e + 1]; ++j) {
		const uint32_t r = p->emitter_entries[j], i = p->entry_tile[r];
		const AeronFlightEmissiveTile* tile = &in->tiles[i];
		p->entry_of_tile[i] = r;
		p->needed[tile->y * TILE / (2 * BAND)] = 1;
		for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
			const uint32_t t = in->owner[(size_t)(tile->y * TILE + k / TILE) * w + tile->x * TILE + k % TILE];
			const int32_t c = t == NONE ? -1 : in->charts[t];
			if (c >= 0 && p->stamp[c] != e + 1) {
				p->stamp[c] = e + 1;
				p->reached[reached_count++] = (uint32_t)c;
			}
		}
	}
	/* The reached charts' texels, in the order of the charts. */
	memset(p->filled, 0, texels);
	uint32_t tail = 0;
	for (uint32_t n = 0; n < reached_count; ++n) {
		const uint32_t c = p->reached[n];
		for (uint32_t j = p->chart_first[c]; j < p->chart_first[c + 1]; ++j) {
			const uint32_t k = p->chart_texels[j], x = k % w, y = k / w;
			const uint32_t tile = p->tile_of[(size_t)(y / TILE) * p->tiles_x + x / TILE];
			const uint32_t r = tile == NONE ? NONE : p->entry_of_tile[tile];
			float* v = &p->image[3 * (size_t)k];
			if (r == NONE) {
				v[0] = v[1] = v[2] = 0.0f;
			} else {
				const float* src = &values[in->offset[r] + (y % TILE) * TILE + x % TILE];
				for (uint32_t c3 = 0; c3 < 3; ++c3)
					v[c3] = src[(channels == 3 ? c3 : 0) * TILE_TEXELS];
			}
			p->filled[k] = 1;
			p->queue[tail++] = k;
		}
	}
	for (uint32_t j = p->emitter_first[e]; j < p->emitter_first[e + 1]; ++j)
		p->entry_of_tile[p->entry_tile[p->emitter_entries[j]]] = NONE;
	/* The fill: breadth first from the reached texels, so that each other
	 * texel takes the value of a nearest one. */
	p->padding_count = 0;
	for (uint32_t head = 0; head < tail; ++head) {
		const uint32_t k = p->queue[head], x = k % w, y = k / w;
		const uint32_t around[4] = { x > 0 ? k - 1 : NONE, x + 1 < w ? k + 1 : NONE, y > 0 ? k - w : NONE,
									 y + 1 < h ? k + w : NONE };
		for (int a = 0; a < 4; ++a) {
			const uint32_t n = around[a];
			if (n == NONE || p->filled[n])
				continue;
			p->filled[n] = 2;
			memcpy(&p->image[3 * (size_t)n], &p->image[3 * (size_t)k], 3 * sizeof *p->image);
			p->queue[tail++] = n;
			p->padding[p->padding_count++] = n;
		}
	}
	SmoothJob smooth = { p, w, h };
	const int chunks = (int)((p->padding_count + SMOOTH_CHUNK - 1) / SMOOTH_CHUNK);
	for (int step = 0; step < SMOOTH_STEPS; ++step) {
		envmap_parallel_for(chunks, in->jobs, smooth_chunk, &smooth);
		envmap_parallel_for(chunks, in->jobs, smooth_store, &smooth);
	}
	return autoexposure(p->image, w, h);
}

/* Copies the denoised light of emitter e from `image` to its entries, which
 * still hold the light before the denoiser. A one-channel emitter takes the
 * average of the three channels.
 *
 * The network's last layer has a ReLU, as in Open Image Denoise, so a channel
 * that the network puts below 0 comes out as exactly 0. At dark texels this
 * turns a grey into a pure colour, such as pure green, and that colour spoils
 * the BC6H encoding of the texel's 4 x 4 block. So when the denoiser gives 0
 * to a channel that was above 0 before it, and another channel is still above
 * 0, the texel gets the grey of the same luminance. */
static void copy_back(const Prep* p, uint32_t e, const float* image, float* values) {
	const EmissiveDenoiseInput* in = p->in;
	const uint32_t w = in->width;
	const bool rgb = in->emitters->block[e].channels == 3;
	for (uint32_t j = p->emitter_first[e]; j < p->emitter_first[e + 1]; ++j) {
		const uint32_t r = p->emitter_entries[j];
		const AeronFlightEmissiveTile* tile = &in->tiles[p->entry_tile[r]];
		float* dst = &values[in->offset[r]];
		for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
			const size_t at = (size_t)(tile->y * TILE + k / TILE) * w + tile->x * TILE + k % TILE;
			if (in->owner[at] == NONE)
				continue;
			const float* v = &image[3 * at];
			if (rgb) {
				float out[3];
				bool zeroed = false, lit = false;
				for (uint32_t c = 0; c < 3; ++c) {
					out[c] = fmaxf(v[c], 0.0f);
					zeroed = zeroed || (out[c] == 0.0f && dst[c * TILE_TEXELS + k] > 0.0f);
					lit = lit || out[c] > 0.0f;
				}
				if (zeroed && lit)
					out[0] = out[1] = out[2] = emissive_luminance(out);
				for (uint32_t c = 0; c < 3; ++c)
					dst[c * TILE_TEXELS + k] = out[c];
			} else
				dst[k] = fmaxf((v[0] + v[1] + v[2]) / 3.0f, 0.0f);
		}
	}
}

/* ---- The denoiser -------------------------------------------------------- */

/* Uploads the prepared image of slot s, runs the network and downloads the
 * result. */
static SDL_GPUFence* submit(const Network* n, const Prep* p, int s, float scale) {
	AeronEmissiveLightGpu* gpu = n->gpu;
	const uint32_t bytes = n->image_w * n->image_h * 12;
	void* mapped = SDL_MapGPUTransferBuffer(gpu->compute.device, n->upload[s], false);
	if (!mapped)
		return NULL;
	memcpy(mapped, p->image, bytes);
	SDL_UnmapGPUTransferBuffer(gpu->compute.device, n->upload[s]);
	SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(gpu->compute.device);
	if (!commands)
		return NULL;
	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
	SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { n->upload[s], 0 },
						  &(SDL_GPUBufferRegion) { n->color, 0, bytes }, false);
	SDL_EndGPUCopyPass(copy);
	record_network(n, commands, scale, p->needed);
	copy = SDL_BeginGPUCopyPass(commands);
	SDL_DownloadFromGPUBuffer(copy, &(SDL_GPUBufferRegion) { n->color, 0, bytes },
							  &(SDL_GPUTransferBufferLocation) { n->download[s], 0 });
	SDL_EndGPUCopyPass(copy);
	return compute_gpu_submit(commands);
}

/* TEST ONLY (AERON_TEST_DENOISE_DUMP=folder, AERON_TEST_DENOISE_EMITTERS=
 * comma-separated emitters): writes, for each emitter in the list,
 * e<e>-in.f32 (the prepared image), e<e>-out.f32 (the network's output) and
 * e<e>-mask.u8 (1 at the texels copied back), each with a u32 width and
 * height first, and adds "e scale channels" to scale.txt. */
static bool test_dump_wanted(uint32_t e) {
	const char* list = getenv("AERON_TEST_DENOISE_EMITTERS");
	if (!getenv("AERON_TEST_DENOISE_DUMP") || !list)
		return false;
	for (const char* c = list; *c;) {
		char* end;
		const unsigned long v = strtoul(c, &end, 10);
		if (end == c)
			break;
		if (v == e)
			return true;
		c = *end == ',' ? end + 1 : end;
	}
	return false;
}

static void test_dump_image(uint32_t e, const char* kind, const float* image, uint32_t w, uint32_t h) {
	char path[1024];
	snprintf(path, sizeof path, "%s/e%u-%s.f32", getenv("AERON_TEST_DENOISE_DUMP"), e, kind);
	FILE* f = fopen(path, "wb");
	if (!f)
		return;
	const uint32_t head[2] = { w, h };
	fwrite(head, 4, 2, f);
	fwrite(image, 12, (size_t)w * h, f);
	fclose(f);
}

static void test_dump_output(const Prep* p, uint32_t e, const float* image) {
	const EmissiveDenoiseInput* in = p->in;
	const uint32_t w = in->width, h = in->height;
	test_dump_image(e, "out", image, w, h);
	uint8_t* mask = calloc((size_t)w * h + 1, 1);
	if (!mask)
		return;
	for (uint32_t j = p->emitter_first[e]; j < p->emitter_first[e + 1]; ++j) {
		const AeronFlightEmissiveTile* tile = &in->tiles[p->entry_tile[p->emitter_entries[j]]];
		for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
			const size_t at = (size_t)(tile->y * TILE + k / TILE) * w + tile->x * TILE + k % TILE;
			mask[at] = in->owner[at] != NONE;
		}
	}
	char path[1024];
	snprintf(path, sizeof path, "%s/e%u-mask.u8", getenv("AERON_TEST_DENOISE_DUMP"), e);
	FILE* f = fopen(path, "wb");
	if (f) {
		const uint32_t head[2] = { w, h };
		fwrite(head, 4, 2, f);
		fwrite(mask, 1, (size_t)w * h, f);
		fclose(f);
	}
	free(mask);
}

/* Waits for slot s and copies back the light of emitter e. */
static bool finish(const Network* n, const Prep* p, int s, SDL_GPUFence* fence, uint32_t e, float* values) {
	if (!compute_gpu_wait(&n->gpu->compute, fence))
		return false;
	const float* image = SDL_MapGPUTransferBuffer(n->gpu->compute.device, n->download[s], false);
	if (!image)
		return false;
	if (test_dump_wanted(e)) /* TEST ONLY */
		test_dump_output(p, e, image);
	copy_back(p, e, image, values);
	SDL_UnmapGPUTransferBuffer(n->gpu->compute.device, n->download[s]);
	return true;
}

EmissiveGpuResult emissive_denoise(AeronEmissiveLightGpu* gpu, const EmissiveDenoiseInput* in,
								   float* values) {
	Network n = { 0 };
	Prep p = { 0 };
	const uint32_t bands = ((in->height + 15) / 16 * 16 / 2 + BAND - 1) / BAND;
	EmissiveGpuResult result = EMISSIVE_GPU_DONE;
	if (!make_prep(&p, in, bands))
		result = EMISSIVE_GPU_OUT_OF_MEMORY;
	else if (!make_network(&n, gpu, in->width, in->height))
		result = EMISSIVE_GPU_NO_ROOM;
	/* Prepare emitter e while the GPU runs the network on the one before,
	 * then submit it, then copy back the one before. */
	SDL_GPUFence* fences[2] = { NULL, NULL };
	uint32_t previous = NONE;
	int s = 0;
	for (uint32_t e = 0; result == EMISSIVE_GPU_DONE && e < in->emitters->count; ++e) {
		if (p.emitter_first[e] == p.emitter_first[e + 1])
			continue;
		const float scale = prepare(&p, e, values, bands);
		if (test_dump_wanted(e)) { /* TEST ONLY */
			test_dump_image(e, "in", p.image, in->width, in->height);
			char path[1024];
			snprintf(path, sizeof path, "%s/scale.txt", getenv("AERON_TEST_DENOISE_DUMP"));
			FILE* f = fopen(path, "a");
			if (f) {
				fprintf(f, "%u %.9g %u\n", e, scale, in->emitters->block[e].channels);
				fclose(f);
			}
		}
		fences[s] = submit(&n, &p, s, scale);
		if (!fences[s]) {
			result = EMISSIVE_GPU_NO_ROOM;
			break;
		}
		if (previous != NONE) {
			const bool done = finish(&n, &p, 1 - s, fences[1 - s], previous, values);
			fences[1 - s] = NULL;
			if (!done) {
				result = EMISSIVE_GPU_NO_ROOM;
				break;
			}
		}
		previous = e;
		s = 1 - s;
	}
	if (result == EMISSIVE_GPU_DONE && previous != NONE) {
		if (!finish(&n, &p, 1 - s, fences[1 - s], previous, values))
			result = EMISSIVE_GPU_NO_ROOM;
		fences[1 - s] = NULL;
	}
	for (int i = 0; i < 2; ++i)
		if (fences[i])
			compute_gpu_wait(&gpu->compute, fences[i]);
	free_network(&n);
	free_prep(&p);
	return result;
}
