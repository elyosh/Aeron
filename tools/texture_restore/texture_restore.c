#include "texture_restore.h"

#include "cnn.h"
#include "tza.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Limits the number of residual blocks in a group. */
#define MAX_BLOCKS 16

/* CMakeLists.txt embeds the input and output shaders in the library. */
extern const ComputeShaders texture_restore_shaders;

/* Each residual block computes x + c2(ReLU(c1(x))). */
typedef struct Res {
	CnnConv c1, c2;
} Res;

typedef struct Blocks {
	Res res[MAX_BLOCKS];
	uint32_t count;
} Blocks;

struct AeronTextureRestore {
	ComputeGpu gpu;
	Cnn cnn;
	SDL_GPUComputePipeline *input_pipeline, *output_pipeline;
	/* Hold the network as texture_restore_model.py builds it: a channels at
	 * full size, b at 1/2, and c at 1/4 and 1/8 (with 4 levels). */
	uint32_t levels, a, b, c;
	CnnConv inp, down1, down1b, down2, down2b, down3, down3b, up0, up0b, up1, up1b, up2, up2b, latent, fuse,
		final;
	Blocks start, middle, end, detail;
	/* Hold the GPU memory of the last image: its size, the network's size,
	 * the image and the tensors. s, content and output have 3 channels each:
	 * the input, the content map and the output. Each level has 3 tensors
	 * that the layers use in turn. */
	uint32_t width, height, h, w;
	SDL_GPUBuffer* image;
	SDL_GPUBuffer *s, *content, *output;
	SDL_GPUBuffer *full[3], *half_size[3], *quarter[3], *eighth[3];
	SDL_GPUTransferBuffer *upload, *download;
};

/* ---- The weights ---------------------------------------------------------- */

typedef struct Weights {
	const uint8_t* file;
	size_t size;
} Weights;

static bool has(const Weights* weights, const char* name) {
	TzaTensor t;
	return tza_find(weights->file, weights->size, name, &t);
}

/* Loads the convolution `name`, which must take `ic` input channels and
 * give `oc` output channels (0 accepts any count from the file). When
 * `relu` is set, the layer gets a ReLU with slope `leak` below 0. */
static bool load_conv(AeronTextureRestore* d, const Weights* weights, const char* name, uint32_t ic,
					  uint32_t oc, bool relu, float leak, CnnConv* out) {
	if (!cnn_load_conv(&d->gpu, weights->file, weights->size, name, ic, 0, oc, out))
		return false;
	out->relu = relu;
	out->leak = leak;
	return true;
}

/* Loads the residual blocks `<name>.0`, `<name>.1`, ... of width `c`. */
static bool load_blocks(AeronTextureRestore* d, const Weights* weights, const char* name, uint32_t c,
						Blocks* out) {
	char key[64];
	for (out->count = 0;; ++out->count) {
		snprintf(key, sizeof key, "%s.%u.c1.weight", name, out->count);
		if (!has(weights, key))
			break;
		if (out->count == MAX_BLOCKS) {
			SDL_SetError("the restoration network has too many blocks in %s", name);
			return false;
		}
		Res* r = &out->res[out->count];
		snprintf(key, sizeof key, "%s.%u.c1", name, out->count);
		if (!load_conv(d, weights, key, c, c, true, 0.0f, &r->c1))
			return false;
		snprintf(key, sizeof key, "%s.%u.c2", name, out->count);
		if (!load_conv(d, weights, key, c, c, false, 0.0f, &r->c2))
			return false;
	}
	return true;
}

static bool load_network(AeronTextureRestore* d, const Weights* w) {
	d->levels = has(w, "down3.weight") ? 4 : 3;
	/* Apply a ReLU where a lower level joins the level above, unless the
	 * network has linear_merge. */
	const bool merge_relu = !has(w, "linear_merge");
	/* Each lower level starts with a leaky ReLU, or a plain ReLU when the
	 * leak is 0. */
	TzaTensor leak_tensor;
	const float leak =
		tza_find(w->file, w->size, "down_leak", &leak_tensor) ? tza_value(&leak_tensor, 0) : 0.0f;
	if (!load_conv(d, w, "inp", 3, 0, false, 0.0f, &d->inp))
		return false;
	d->a = d->inp.oc;
	if (!load_blocks(d, w, "start", d->a, &d->start) ||
		!load_conv(d, w, "down1", d->a, 0, false, 0.0f, &d->down1))
		return false;
	d->b = d->down1.oc;
	if (!load_conv(d, w, "down1b", d->b, d->b, true, leak, &d->down1b) ||
		!load_conv(d, w, "down2", d->b, 0, false, 0.0f, &d->down2))
		return false;
	d->c = d->down2.oc;
	const uint32_t a = d->a, b = d->b, c = d->c;
	bool ok =
		load_conv(d, w, "down2b", c, c, true, leak, &d->down2b) && load_blocks(d, w, "middle", c, &d->middle);
	if (ok && d->levels == 4)
		ok = load_conv(d, w, "down3", c, c, false, 0.0f, &d->down3) &&
			 load_conv(d, w, "down3b", c, c, true, leak, &d->down3b) &&
			 load_conv(d, w, "up0", c, c, false, 0.0f, &d->up0) &&
			 load_conv(d, w, "up0b", c, c, merge_relu, 0.0f, &d->up0b);
	ok = ok && load_conv(d, w, "up1", c, b, false, 0.0f, &d->up1) &&
		 load_conv(d, w, "up1b", b, b, merge_relu, 0.0f, &d->up1b) &&
		 load_conv(d, w, "up2", b, a, false, 0.0f, &d->up2) &&
		 load_conv(d, w, "up2b", a, a, merge_relu, 0.0f, &d->up2b) && load_blocks(d, w, "end", a, &d->end) &&
		 load_conv(d, w, "latent", a, 3, false, 0.0f, &d->latent);
	/* fuse takes the content map, then the input: 3 channels each. */
	ok = ok && cnn_load_conv(&d->gpu, w->file, w->size, "fuse", 3, 3, a, &d->fuse) &&
		 load_blocks(d, w, "detail", a, &d->detail) && load_conv(d, w, "final", a, 3, false, 0.0f, &d->final);
	return ok;
}

static void free_blocks(AeronTextureRestore* d, Blocks* blocks) {
	for (uint32_t i = 0; i < MAX_BLOCKS; ++i) {
		cnn_free_conv(&d->gpu, &blocks->res[i].c1);
		cnn_free_conv(&d->gpu, &blocks->res[i].c2);
	}
}

/* ---- Opening and closing -------------------------------------------------- */

AeronTextureRestore* aeron_texture_restore_open(const void* weights, size_t size, bool half) {
	AeronTextureRestore* d = calloc(1, sizeof *d);
	if (!d) {
		SDL_OutOfMemory();
		return NULL;
	}
	if (!compute_gpu_open(&d->gpu, compute_shader_formats(&texture_restore_shaders, "texture_restore_input")))
		goto fail;
	const uint32_t kinds = 1u << CNN_CONV | 1u << CNN_CONV_DOWN | 1u << CNN_CONV_UP | 1u << CNN_CONV_CAT;
	if (!cnn_open(&d->cnn, &d->gpu, kinds, half ? CNN_HALF : CNN_FLOAT) ||
		!(d->input_pipeline =
			  compute_gpu_pipeline(&d->gpu, &texture_restore_shaders, "texture_restore_input", 1, 64, 1)) ||
		!(d->output_pipeline =
			  compute_gpu_pipeline(&d->gpu, &texture_restore_shaders, "texture_restore_output", 1, 64, 1)))
		goto fail;
	const Weights w = { weights, size };
	if (!load_network(d, &w))
		goto fail;
	return d;
fail:
	aeron_texture_restore_close(d);
	return NULL;
}

static void free_tensors(AeronTextureRestore* d) {
	SDL_GPUBuffer** buffers[] = { &d->image, &d->s, &d->content, &d->output };
	for (size_t i = 0; i < SDL_arraysize(buffers); ++i) {
		compute_gpu_release(&d->gpu, *buffers[i]);
		*buffers[i] = NULL;
	}
	for (int i = 0; i < 3; ++i) {
		compute_gpu_release(&d->gpu, d->full[i]);
		compute_gpu_release(&d->gpu, d->half_size[i]);
		compute_gpu_release(&d->gpu, d->quarter[i]);
		compute_gpu_release(&d->gpu, d->eighth[i]);
		d->full[i] = d->half_size[i] = d->quarter[i] = d->eighth[i] = NULL;
	}
	compute_gpu_release_transfer(&d->gpu, d->upload);
	compute_gpu_release_transfer(&d->gpu, d->download);
	d->upload = d->download = NULL;
	d->width = d->height = d->h = d->w = 0;
}

void aeron_texture_restore_close(AeronTextureRestore* d) {
	if (!d)
		return;
	if (d->gpu.device) {
		free_tensors(d);
		CnnConv* convs[] = { &d->inp,    &d->down1,  &d->down1b, &d->down2, &d->down2b, &d->down3,
							 &d->down3b, &d->up0,    &d->up0b,   &d->up1,   &d->up1b,   &d->up2,
							 &d->up2b,   &d->latent, &d->fuse,   &d->final };
		for (size_t i = 0; i < SDL_arraysize(convs); ++i)
			cnn_free_conv(&d->gpu, convs[i]);
		free_blocks(d, &d->start);
		free_blocks(d, &d->middle);
		free_blocks(d, &d->end);
		free_blocks(d, &d->detail);
		if (d->input_pipeline)
			SDL_ReleaseGPUComputePipeline(d->gpu.device, d->input_pipeline);
		if (d->output_pipeline)
			SDL_ReleaseGPUComputePipeline(d->gpu.device, d->output_pipeline);
		cnn_close(&d->cnn);
	}
	compute_gpu_close(&d->gpu);
	free(d);
}

bool aeron_texture_restore_half(const AeronTextureRestore* d) { return d->cnn.half; }

/* ---- Running -------------------------------------------------------------- */

/* Makes the GPU memory for an image of width x height, whose network size
 * is h x w, unless the last image had that size. */
static bool make_tensors(AeronTextureRestore* d, uint32_t width, uint32_t height, uint32_t h, uint32_t w) {
	if (d->image && d->width == width && d->height == height)
		return true;
	free_tensors(d);
	ComputeGpu* gpu = &d->gpu;
	const uint64_t image = (uint64_t)width * height * 4, rgb = cnn_tensor_bytes(3, h, w);
	bool ok = (d->image = compute_gpu_buffer(gpu, image, true)) &&
			  (d->s = compute_gpu_buffer(gpu, rgb, true)) &&
			  (d->content = compute_gpu_buffer(gpu, rgb, true)) &&
			  (d->output = compute_gpu_buffer(gpu, rgb, true)) &&
			  (d->upload = compute_gpu_transfer(gpu, image, true)) &&
			  (d->download = compute_gpu_transfer(gpu, image, false));
	for (int i = 0; i < 3 && ok; ++i) {
		ok = (d->full[i] = compute_gpu_buffer(gpu, cnn_tensor_bytes(d->a, h, w), true)) &&
			 (d->half_size[i] = compute_gpu_buffer(gpu, cnn_tensor_bytes(d->b, h / 2, w / 2), true)) &&
			 (d->quarter[i] = compute_gpu_buffer(gpu, cnn_tensor_bytes(d->c, h / 4, w / 4), true));
		if (ok && d->levels == 4)
			ok = (d->eighth[i] = compute_gpu_buffer(gpu, cnn_tensor_bytes(d->c, h / 8, w / 8), true)) != NULL;
	}
	if (!ok) {
		free_tensors(d);
		return false;
	}
	d->width = width;
	d->height = height;
	d->h = h;
	d->w = w;
	return true;
}

/* Records the convolution `layer` of size h x w on whole tensors. It reads
 * `src0`, and `src1` after it with CNN_CONV_CAT, and writes `dst`. When
 * `add` is set, its texels are added to the result. */
static void conv(const AeronTextureRestore* d, SDL_GPUCommandBuffer* commands, CnnConvKind kind,
				 const CnnConv* layer, SDL_GPUBuffer* src0, SDL_GPUBuffer* src1, SDL_GPUBuffer* add,
				 SDL_GPUBuffer* dst, uint32_t h, uint32_t w) {
	const uint32_t rows0 = kind == CNN_CONV_DOWN ? 2 * h : kind == CNN_CONV_UP ? h / 2 : h;
	const CnnTensor none = { 0 };
	cnn_conv(&d->cnn, commands, kind, layer, cnn_tensor(src0, layer->c0, rows0),
			 src1 ? cnn_tensor(src1, layer->c1, h) : none, add ? cnn_tensor(add, layer->oc, h) : none,
			 cnn_tensor(dst, layer->oc, h), h, w, 0, h);
}

/* Records residual blocks on the tensor t[*x], using t's other two tensors
 * as work space. Sets *x to the index of the result. */
static void res_blocks(const AeronTextureRestore* d, SDL_GPUCommandBuffer* commands, const Blocks* blocks,
					   SDL_GPUBuffer* const t[3], int* x, uint32_t h, uint32_t w) {
	for (uint32_t i = 0; i < blocks->count; ++i) {
		const int mid = (*x + 1) % 3, y = (*x + 2) % 3;
		conv(d, commands, CNN_CONV, &blocks->res[i].c1, t[*x], NULL, NULL, t[mid], h, w);
		conv(d, commands, CNN_CONV, &blocks->res[i].c2, t[mid], NULL, t[*x], t[y], h, w);
		*x = y;
	}
}

typedef struct InputParams {
	uint32_t h, w, image_h, image_w;
	uint32_t repeat, stride, pad[2];
} InputParams;

typedef struct OutputParams {
	uint32_t h, w, image_h, image_w;
	uint32_t stride, pad[3];
} OutputParams;

/* Records the network on the image, as texture_restore_model.py's forward
 * does. */
static void record_network(const AeronTextureRestore* d, SDL_GPUCommandBuffer* commands) {
	const uint32_t h = d->h, w = d->w;
	uint32_t gx, gy;
	/* PyTorch's runner mirrors the image to pad it, or repeats its last row
	 * and column when the image is too small to mirror. */
	const uint32_t ph = h - d->height, pw = w - d->width;
	const uint32_t smaller = d->height < d->width ? d->height : d->width;
	InputParams input = { h, w, d->height, d->width, smaller > (ph > pw ? ph : pw) ? 0u : 1u, 0, { 0, 0 } };
	compute_gpu_groups((h * w + 63) / 64, &gx, &gy, &input.stride);
	compute_gpu_dispatch(commands, d->input_pipeline, &d->image, 1, d->s, &input, sizeof input, gx, gy, 1);

	SDL_GPUBuffer* const* F = d->full;
	SDL_GPUBuffer* const* H = d->half_size;
	SDL_GPUBuffer* const* Q = d->quarter;
	SDL_GPUBuffer* const* E = d->eighth;
	/* Run the encoder: n1 at full size, n2 at 1/2, n at 1/4. */
	int x = 0;
	conv(d, commands, CNN_CONV, &d->inp, d->s, NULL, NULL, F[0], h, w);
	res_blocks(d, commands, &d->start, F, &x, h, w);
	const int n1 = x;
	conv(d, commands, CNN_CONV_DOWN, &d->down1, F[n1], NULL, NULL, H[0], h / 2, w / 2);
	conv(d, commands, CNN_CONV, &d->down1b, H[0], NULL, NULL, H[1], h / 2, w / 2);
	conv(d, commands, CNN_CONV_DOWN, &d->down2, H[1], NULL, NULL, Q[0], h / 4, w / 4);
	conv(d, commands, CNN_CONV, &d->down2b, Q[0], NULL, NULL, Q[1], h / 4, w / 4);
	int q = 1;
	if (d->levels == 4) {
		/* Q[1] is n3. The middle blocks run at 1/8. */
		int e = 1;
		conv(d, commands, CNN_CONV_DOWN, &d->down3, Q[1], NULL, NULL, E[0], h / 8, w / 8);
		conv(d, commands, CNN_CONV, &d->down3b, E[0], NULL, NULL, E[1], h / 8, w / 8);
		res_blocks(d, commands, &d->middle, E, &e, h / 8, w / 8);
		conv(d, commands, CNN_CONV_UP, &d->up0, E[e], NULL, NULL, Q[0], h / 4, w / 4);
		conv(d, commands, CNN_CONV, &d->up0b, Q[0], NULL, Q[1], Q[2], h / 4, w / 4);
		q = 2;
	} else {
		res_blocks(d, commands, &d->middle, Q, &q, h / 4, w / 4);
	}
	/* Run the decoder: upsample to 1/2 and join n2 (H[1]), then upsample to
	 * full size and join n1. */
	conv(d, commands, CNN_CONV_UP, &d->up1, Q[q], NULL, NULL, H[0], h / 2, w / 2);
	conv(d, commands, CNN_CONV, &d->up1b, H[0], NULL, H[1], H[2], h / 2, w / 2);
	const int up = (n1 + 1) % 3, joined = (n1 + 2) % 3;
	conv(d, commands, CNN_CONV_UP, &d->up2, H[2], NULL, NULL, F[up], h, w);
	conv(d, commands, CNN_CONV, &d->up2b, F[up], NULL, F[n1], F[joined], h, w);
	x = joined;
	res_blocks(d, commands, &d->end, F, &x, h, w);
	/* The content map is the input plus a correction. */
	conv(d, commands, CNN_CONV, &d->latent, F[x], NULL, d->s, d->content, h, w);
	/* Run the detail stage on the content map and the input. `final`
	 * merges PyTorch's `wide` and `out` into one layer (export_tza.py). */
	x = (x + 1) % 3;
	conv(d, commands, CNN_CONV_CAT, &d->fuse, d->content, d->s, NULL, F[x], h, w);
	res_blocks(d, commands, &d->detail, F, &x, h, w);
	conv(d, commands, CNN_CONV, &d->final, F[x], NULL, d->content, d->output, h, w);

	OutputParams output = { h, w, d->height, d->width, 0, { 0, 0, 0 } };
	compute_gpu_groups((d->height * d->width + 63) / 64, &gx, &gy, &output.stride);
	compute_gpu_dispatch(commands, d->output_pipeline, &d->output, 1, d->image, &output, sizeof output, gx,
						 gy, 1);
}

/* Runs the network on the whole image in one pass. */
static bool run_pass(AeronTextureRestore* d, uint8_t* rgba, uint32_t width, uint32_t height) {
	const uint32_t m = 1u << (d->levels - 1);
	const uint32_t h = (height + m - 1) / m * m, w = (width + m - 1) / m * m;
	if (!make_tensors(d, width, height, h, w))
		return false;
	SDL_GPUDevice* device = d->gpu.device;
	const uint32_t bytes = width * height * 4;
	void* mapped = SDL_MapGPUTransferBuffer(device, d->upload, false);
	if (!mapped)
		return false;
	memcpy(mapped, rgba, bytes);
	SDL_UnmapGPUTransferBuffer(device, d->upload);
	SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(device);
	if (!commands)
		return false;
	SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
	SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation) { d->upload, 0 },
						  &(SDL_GPUBufferRegion) { d->image, 0, bytes }, false);
	SDL_EndGPUCopyPass(copy);
	record_network(d, commands);
	copy = SDL_BeginGPUCopyPass(commands);
	SDL_DownloadFromGPUBuffer(copy, &(SDL_GPUBufferRegion) { d->image, 0, bytes },
							  &(SDL_GPUTransferBufferLocation) { d->download, 0 });
	SDL_EndGPUCopyPass(copy);
	if (!compute_gpu_wait(&d->gpu, compute_gpu_submit(commands)))
		return false;
	const void* result = SDL_MapGPUTransferBuffer(device, d->download, false);
	if (!result)
		return false;
	memcpy(rgba, result, bytes);
	SDL_UnmapGPUTransferBuffer(device, d->download);
	return true;
}

/* ---- Tiles ---------------------------------------------------------------- */

/* Returns whether every buffer of a network size h x w stays within
 * COMPUTE_GPU_MAX_BUFFER. */
static bool fits(const AeronTextureRestore* d, uint32_t h, uint32_t w) {
	const uint64_t sizes[] = { (uint64_t)h * w * 4,
							   cnn_tensor_bytes(3, h, w),
							   cnn_tensor_bytes(d->a, h, w),
							   cnn_tensor_bytes(d->b, h / 2, w / 2),
							   cnn_tensor_bytes(d->c, h / 4, w / 4),
							   d->levels == 4 ? cnn_tensor_bytes(d->c, h / 8, w / 8) : 0 };
	for (size_t i = 0; i < SDL_arraysize(sizes); ++i) {
		if (sizes[i] > COMPUTE_GPU_MAX_BUFFER)
			return false;
	}
	return true;
}

/* Returns how far into a tile, in texels, its cut edges change the
 * network's result, since each layer pads its input with zeros there. A 3x3
 * convolution moves the change 1 texel of its level further, a stride-2
 * convolution halves the distance (rounding up) and an upsampling doubles
 * it. The levels follow record_network. */
static uint32_t reach(const AeronTextureRestore* d) {
	const uint32_t n1 = 1 + 2 * d->start.count; /* inp, start */
	const uint32_t n2 = (n1 + 2) / 2 + 1;       /* down1, down1b */
	uint32_t r = (n2 + 2) / 2 + 1;              /* down2, down2b */
	if (d->levels == 4) {
		const uint32_t n3 = r;
		r = (r + 2) / 2 + 1 + 2 * d->middle.count; /* down3, down3b, middle */
		r = SDL_max(2 * r + 2, n3);                /* up0, up0b, joined with n3 */
	} else {
		r += 2 * d->middle.count;
	}
	r = SDL_max(2 * r + 2, n2);             /* up1, up1b, joined with n2 */
	r = SDL_max(2 * r + 2, n1);             /* up2, up2b, joined with n1 */
	r += 2 * d->end.count + 1;              /* end, latent */
	return r + 1 + 2 * d->detail.count + 1; /* fuse, detail, final */
}

/* Limits the number of tiles along a side of an image. */
#define MAX_TILES 64u

/* Returns where tile i of n tiles of `size` texels starts along a side of
 * `length` texels. Tiles start on a multiple of m. The first starts at 0
 * and the last ends at the end of the side. */
static uint32_t tile_start(uint32_t length, uint32_t n, uint32_t size, uint32_t i, uint32_t m) {
	return i + 1 == n ? length - size : (uint32_t)((uint64_t)i * (length - size) / (n - 1) / m * m);
}

/* Returns the smallest tile size, a multiple of m, for n tiles along a side
 * of `length` texels (a multiple of m), where each tile overlaps the next
 * by at least twice `margin`. Then each texel is at least `margin` away
 * from the cut edges of one of the tiles. Returns 0 if n tiles can't do
 * it. */
static uint32_t tile_size(uint32_t length, uint32_t n, uint32_t margin, uint32_t m) {
	if (n == 1)
		return length;
	uint32_t size = (uint32_t)(((uint64_t)length + (uint64_t)(n - 1) * 2 * margin + n - 1) / n);
	for (size = (size + m - 1) / m * m; size < length; size += m) {
		bool ok = size > 2 * margin;
		for (uint32_t i = 1; i < n && ok; ++i)
			ok = tile_start(length, n, size, i, m) - tile_start(length, n, size, i - 1, m) <=
				 size - 2 * margin;
		if (ok)
			return size;
	}
	return 0;
}

/* kept_from and kept_to return the range of a side that tile i keeps: from
 * the middle of its overlap with the previous tile to the middle of its
 * overlap with the next tile. */
static uint32_t kept_from(uint32_t length, uint32_t n, uint32_t size, uint32_t i, uint32_t m) {
	if (i == 0)
		return 0;
	return (tile_start(length, n, size, i - 1, m) + size + tile_start(length, n, size, i, m)) / 2;
}

static uint32_t kept_to(uint32_t length, uint32_t n, uint32_t size, uint32_t i, uint32_t m) {
	return i + 1 == n ? length : kept_from(length, n, size, i + 1, m);
}

/* Returns the texel that padded texel i copies, as the PyTorch runner pads
 * a side of `size` texels (texture_restore_input.comp.hlsl). */
static uint32_t source(uint32_t i, uint32_t size, bool repeat) {
	if (i < size)
		return i;
	return repeat ? size - 1 : 2 * (size - 1) - i;
}

bool aeron_texture_restore_run(AeronTextureRestore* d, uint8_t* rgba, uint32_t width, uint32_t height) {
	if (!width || !height) {
		SDL_SetError("the texture is empty");
		return false;
	}
	const uint32_t m = 1u << (d->levels - 1);
	const uint32_t h = (height + m - 1) / m * m, w = (width + m - 1) / m * m;
	if (fits(d, h, w))
		return run_pass(d, rgba, width, height);

	/* The image is too large for one pass, so split it into tiles of one
	 * size, with the layout that does the least work. Each tile keeps only
	 * the texels that its cut edges don't reach, so the result is the same
	 * as in one pass. */
	const uint32_t margin = (reach(d) + m - 1) / m * m;
	uint32_t sizes_x[MAX_TILES + 1];
	for (uint32_t n = 1; n <= MAX_TILES; ++n)
		sizes_x[n] = tile_size(w, n, margin, m);
	uint32_t ny = 0, nx = 0, th = 0, tw = 0;
	uint64_t least = UINT64_MAX;
	for (uint32_t y = 1; y <= MAX_TILES; ++y) {
		const uint32_t size_y = tile_size(h, y, margin, m);
		for (uint32_t x = 1; size_y && x <= MAX_TILES; ++x) {
			if (!sizes_x[x] || !fits(d, size_y, sizes_x[x]))
				continue;
			const uint64_t work = (uint64_t)y * size_y * x * sizes_x[x];
			if (work < least) {
				least = work;
				ny = y, nx = x, th = size_y, tw = sizes_x[x];
			}
			break; /* more tiles across only add overlap */
		}
	}
	if (!ny) {
		SDL_SetError("the texture is too large for the restoration network");
		return false;
	}
	/* The result goes to a copy, since the tiles read the image around
	 * what they keep. */
	const size_t row = (size_t)width * 4;
	uint8_t* result = SDL_malloc(row * height);
	uint8_t* tile = SDL_malloc((size_t)tw * th * 4);
	if (!result || !tile) {
		SDL_free(result);
		SDL_free(tile);
		return SDL_OutOfMemory();
	}
	memcpy(result, rgba, row * height);
	const uint32_t smaller = height < width ? height : width;
	const bool repeat = smaller <= SDL_max(h - height, w - width);
	bool ok = true;
	for (uint32_t ty = 0; ty < ny && ok; ++ty) {
		for (uint32_t tx = 0; tx < nx && ok; ++tx) {
			const uint32_t y0 = tile_start(h, ny, th, ty, m), x0 = tile_start(w, nx, tw, tx, m);
			const uint32_t inside = x0 < width ? SDL_min(tw, width - x0) : 0;
			for (uint32_t y = 0; y < th; ++y) {
				const uint8_t* src = rgba + source(y0 + y, height, repeat) * row;
				uint8_t* dst = tile + (size_t)y * tw * 4;
				memcpy(dst, src + (size_t)x0 * 4, (size_t)inside * 4);
				for (uint32_t x = inside; x < tw; ++x)
					memcpy(dst + (size_t)x * 4, src + (size_t)source(x0 + x, width, repeat) * 4, 4);
			}
			ok = run_pass(d, tile, tw, th);
			const uint32_t ky0 = kept_from(h, ny, th, ty, m),
						   ky1 = SDL_min(kept_to(h, ny, th, ty, m), height);
			const uint32_t kx0 = kept_from(w, nx, tw, tx, m), kx1 = SDL_min(kept_to(w, nx, tw, tx, m), width);
			for (uint32_t y = ky0; ok && y < ky1 && kx0 < kx1; ++y) {
				memcpy(result + y * row + (size_t)kx0 * 4, tile + ((size_t)(y - y0) * tw + (kx0 - x0)) * 4,
					   (size_t)(kx1 - kx0) * 4);
			}
		}
	}
	if (ok)
		memcpy(rgba, result, row * height);
	SDL_free(result);
	SDL_free(tile);
	return ok;
}
