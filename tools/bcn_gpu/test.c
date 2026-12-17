/* Compares the quality and speed of the GPU's BC7 and BC6H encoders (bcn_gpu.h)
 * with the CPU's.
 *
 * Usage: aeron_bcn_gpu_test [image...]
 *
 * The images are PNG or JPG files. Without arguments, the test makes its own
 * image, which is too small to measure the speed well. The test also encodes the
 * first image on several threads at once, which must give the same blocks. The
 * exit code is 1 when the GPU fails or its quality is too low. */

#include "bc6h_codec.h"
#include "bc7_codec.h"
#include "bcn_gpu.h"

#include <SDL3/SDL.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BCDEC_IMPLEMENTATION
#include "bcdec.h"
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

enum {
	MADE_SIZE = 1024,
	THREADS = 12, /* must be more than the encoder's batches, to test the waiting */
	GPU_RUNS = 3, /* only the fastest run counts */
};

/* The test fails when the GPU's quality is lower than the CPU's by more than
 * this, in dB. Alpha is nearly exact on both, so a small error changes its dB
 * more. */
#define MAX_RGB_LOSS 0.2
#define MAX_ALPHA_LOSS 1.5

typedef struct Image {
	int width, height; /* are multiples of 4 */
	uint8_t* blocks;   /* has the pixels of `rgba` in the order of the blocks */
	uint8_t* rgba;
	float* linear; /* has RGB pixels */
} Image;

/* These are sums of squared errors, in sRGB steps of 1/255. */
typedef struct Errors {
	double rgb, alpha;
} Errors;

typedef struct Totals {
	double pixels, same_blocks, gpu, cpu;
	Errors gpu_errors, cpu_errors;
} Totals;

static double seconds(void) {
	return (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency();
}

static float to_linear(float s) { return s <= 0.04045f ? s / 12.92f : powf((s + 0.055f) / 1.055f, 2.4f); }

static float to_srgb(float l) {
	l = l < 0.0f ? 0.0f : l > 1.0f ? 1.0f : l;
	return l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
}

static void free_image(Image* image) {
	free(image->blocks);
	free(image->rgba);
	free(image->linear);
	memset(image, 0, sizeof *image);
}

/* The test only encodes whole blocks, so this can drop the last pixels of each
 * row and column. */
static bool make_image(Image* image, const uint8_t* rgba, int width, int height) {
	image->width = width & ~3;
	image->height = height & ~3;
	const size_t count = (size_t)image->width * (size_t)image->height;
	image->blocks = malloc(count * 4u + 1u);
	image->rgba = malloc(count * 4u + 1u);
	image->linear = malloc(count * 3u * sizeof(float) + 1u);
	if (!count || !image->blocks || !image->rgba || !image->linear) {
		free_image(image);
		return false;
	}
	float linear[256];
	for (int i = 0; i < 256; ++i)
		linear[i] = to_linear((float)i / 255.0f);
	for (int y = 0; y < image->height; ++y) {
		for (int x = 0; x < image->width; ++x) {
			const uint8_t* from = rgba + ((size_t)y * (size_t)width + (size_t)x) * 4u;
			const size_t at = (size_t)y * (size_t)image->width + (size_t)x;
			const size_t block = (size_t)(y / 4) * (size_t)(image->width / 4) + (size_t)(x / 4);
			memcpy(image->rgba + at * 4u, from, 4);
			memcpy(image->blocks + block * 64u + (size_t)(y % 4 * 4 + x % 4) * 4u, from, 4);
			for (int c = 0; c < 3; ++c)
				image->linear[at * 3u + (size_t)c] = linear[from[c]];
		}
	}
	return true;
}

static bool load_image(Image* image, const char* path) {
	int width, height, channels;
	stbi_uc* rgba = stbi_load(path, &width, &height, &channels, 4);
	const bool ok = rgba && make_image(image, rgba, width, height);
	if (!ok)
		fprintf(stderr, "%s: can't be read\n", path);
	stbi_image_free(rgba);
	return ok;
}

/* Draws gradients with more noise to the right. The lower half has alpha. */
static bool synthetic_image(Image* image) {
	uint8_t* rgba = malloc((size_t)MADE_SIZE * MADE_SIZE * 4u);
	uint32_t random = 1;
	for (int y = 0; rgba && y < MADE_SIZE; ++y) {
		for (int x = 0; x < MADE_SIZE; ++x) {
			const float u = (float)x / 70.0f, v = (float)y / 90.0f;
			const float base[4] = { 128.0f + 90.0f * sinf(u + v), 120.0f + 80.0f * sinf(u * 1.4f - v),
									110.0f + 100.0f * cosf(v * 1.7f),
									y < MADE_SIZE / 2 ? 255.0f : 130.0f + 120.0f * sinf(u * 2.0f + v) };
			for (int c = 0; c < 4; ++c) {
				random = random * 1664525u + 1013904223u;
				const float noise = ((float)(random >> 16) / 65535.0f - 0.5f) * 24.0f * (float)x / MADE_SIZE;
				const float value = base[c] + (c == 3 ? 0.0f : noise);
				rgba[((size_t)y * MADE_SIZE + (size_t)x) * 4u + (size_t)c] =
					(uint8_t)(value < 0.0f     ? 0.0f
							  : value > 255.0f ? 255.0f
											   : value);
			}
		}
	}
	const bool ok = rgba && make_image(image, rgba, MADE_SIZE, MADE_SIZE);
	free(rgba);
	return ok;
}

static bool encode_gpu(AeronBcnGpu* gpu, BcnGpuCodec codec, const Image* image, uint8_t* out) {
	return codec == BCN_GPU_BC7
			   ? aeron_bcn_gpu_encode_bc7(gpu, image->blocks,
										  (size_t)(image->width / 4) * (size_t)(image->height / 4), out)
			   : aeron_bcn_gpu_encode_bc6h_image(gpu, image->linear, image->width, image->height,
												 SDL_GetNumLogicalCPUCores(), out);
}

static void measure(BcnGpuCodec codec, const uint8_t* blocks, const Image* image, Errors* errors) {
	const int blocks_x = image->width / 4;
	for (int b = 0; b < blocks_x * (image->height / 4); ++b) {
		uint8_t rgba[64];
		float rgb[48];
		if (codec == BCN_GPU_BC7)
			bcdec_bc7(blocks + (size_t)b * 16u, rgba, 16);
		else
			bcdec_bc6h_float(blocks + (size_t)b * 16u, rgb, 12, 0);
		for (int i = 0; i < 16; ++i) {
			const size_t at = (size_t)(b / blocks_x * 4 + i / 4) * (size_t)image->width +
							  (size_t)(b % blocks_x * 4 + i % 4);
			for (int c = 0; c < 3; ++c) {
				const double decoded =
					codec == BCN_GPU_BC7 ? rgba[i * 4 + c] : 255.0 * (double)to_srgb(rgb[i * 3 + c]);
				const double d = image->rgba[at * 4u + (size_t)c] - decoded;
				errors->rgb += d * d;
			}
			if (codec == BCN_GPU_BC7) {
				const double d = (double)image->rgba[at * 4u + 3u] - rgba[i * 4 + 3];
				errors->alpha += d * d;
			}
		}
	}
}

static bool compare(AeronBcnGpu* gpu, BcnGpuCodec codec, const Image* image, Totals* totals) {
	const size_t bytes =
		(size_t)image->width * (size_t)image->height; /* a block has 16 pixels and takes 16 bytes */
	uint8_t* gpu_blocks = malloc(bytes);
	uint8_t* cpu_blocks = malloc(bytes);
	bool ok = gpu_blocks && cpu_blocks;
	double best = 0.0;
	for (int run = 0; ok && run < GPU_RUNS; ++run) {
		const double start = seconds();
		if (!(ok = encode_gpu(gpu, codec, image, gpu_blocks)))
			fprintf(stderr, "the GPU failed: %s\n", SDL_GetError());
		const double time = seconds() - start;
		if (run == 0 || time < best)
			best = time;
	}
	if (ok) {
		bc7_codec_clear_cache(); /* otherwise, it skips the blocks of earlier images */
		const double start = seconds();
		ok = (codec == BCN_GPU_BC7 ? bc7_codec_encode_image(cpu_blocks, bytes, image->rgba, image->width,
															image->height, BC7_QUALITY_MED)
								   : bc6h_codec_encode_image(cpu_blocks, bytes, image->linear, image->width,
															 image->height, BC6H_QUALITY_MED)) == bytes;
		totals->cpu += seconds() - start;
	}
	if (ok) {
		totals->gpu += best;
		totals->pixels += (double)bytes;
		for (size_t b = 0; b < bytes; b += 16)
			totals->same_blocks += memcmp(gpu_blocks + b, cpu_blocks + b, 16) == 0;
		measure(codec, gpu_blocks, image, &totals->gpu_errors);
		measure(codec, cpu_blocks, image, &totals->cpu_errors);
	}
	free(gpu_blocks);
	free(cpu_blocks);
	return ok;
}

typedef struct ThreadTest {
	AeronBcnGpu* gpu;
	BcnGpuCodec codec;
	const Image* image;
	const uint8_t* expected;
} ThreadTest;

static int SDLCALL thread_test(void* user) {
	const ThreadTest* t = user;
	const size_t bytes = (size_t)t->image->width * (size_t)t->image->height;
	uint8_t* blocks = malloc(bytes);
	const bool ok =
		blocks && encode_gpu(t->gpu, t->codec, t->image, blocks) && memcmp(blocks, t->expected, bytes) == 0;
	free(blocks);
	return ok ? 0 : 1;
}

/* Checks that several threads that share the encoder get the same blocks as one
 * thread alone. */
static bool check_threads(AeronBcnGpu* gpu, BcnGpuCodec codec, const Image* image) {
	uint8_t* expected = malloc((size_t)image->width * (size_t)image->height);
	SDL_Thread* threads[THREADS] = { NULL };
	ThreadTest test = { gpu, codec, image, expected };
	bool ok = expected && encode_gpu(gpu, codec, image, expected);
	for (int i = 0; ok && i < THREADS; ++i)
		ok = (threads[i] = SDL_CreateThread(thread_test, "encode", &test)) != NULL;
	for (int i = 0; i < THREADS; ++i) {
		int status = 0;
		if (threads[i])
			SDL_WaitThread(threads[i], &status);
		ok = ok && status == 0;
	}
	free(expected);
	return ok;
}

/* Returns 99 dB for an exact image. */
static double psnr(double error, double values) {
	return error > 0.0 ? 10.0 * log10(values * 65025.0 / error) : 99.0;
}

static bool report(BcnGpuCodec codec, const Totals* t) {
	const double mega = t->pixels / 1e6;
	const double cpu_rgb = psnr(t->cpu_errors.rgb, t->pixels * 3.0);
	const double gpu_rgb = psnr(t->gpu_errors.rgb, t->pixels * 3.0);
	bool ok = gpu_rgb >= cpu_rgb - MAX_RGB_LOSS;
	printf("  %.1f Mtexels: CPU %.3f s (%.0f Mtexels/s), GPU %.3f s (%.0f Mtexels/s), %.1f times faster\n",
		   mega, t->cpu, mega / t->cpu, t->gpu, mega / t->gpu, t->cpu / t->gpu);
	printf("  RGB: CPU %.2f dB, GPU %.2f dB\n", cpu_rgb, gpu_rgb);
	if (codec == BCN_GPU_BC7) {
		const double cpu_alpha = psnr(t->cpu_errors.alpha, t->pixels);
		const double gpu_alpha = psnr(t->gpu_errors.alpha, t->pixels);
		printf("  alpha: CPU %.2f dB, GPU %.2f dB\n", cpu_alpha, gpu_alpha);
		ok = ok && gpu_alpha >= cpu_alpha - MAX_ALPHA_LOSS;
	}
	printf("  %.1f%% of the blocks are identical\n", 100.0 * t->same_blocks / (t->pixels / 16.0));
	if (!ok)
		printf("  FAILED: the GPU's quality is too low\n");
	return ok;
}

static bool run(BcnGpuCodec codec, char** paths, int path_count) {
	double start = seconds();
	AeronBcnGpu* gpu = aeron_bcn_gpu_open(codec);
	if (!gpu) {
		fprintf(stderr, "the GPU can't be opened: %s\n", SDL_GetError());
		return false;
	}
	printf("%s on %s, opened in %.1f s\n", codec == BCN_GPU_BC7 ? "BC7" : "BC6H", aeron_bcn_gpu_name(gpu),
		   seconds() - start);
	fflush(stdout);
	Totals totals = { 0 };
	bool ok = true, threads_ok = true;
	for (int i = 0; ok && i < (path_count ? path_count : 1); ++i) {
		Image image = { 0 };
		ok = (path_count ? load_image(&image, paths[i]) : synthetic_image(&image)) &&
			 compare(gpu, codec, &image, &totals);
		if (ok && i == 0)
			threads_ok = check_threads(gpu, codec, &image);
		free_image(&image);
	}
	ok = ok && report(codec, &totals);
	printf("  %d threads at once: %s\n\n", THREADS, threads_ok ? "same blocks" : "FAILED");
	fflush(stdout);
	aeron_bcn_gpu_close(gpu);
	return ok && threads_ok;
}

int main(int argc, char** argv) {
	/* SDL needs its offscreen driver to open the GPU without a display, for
	 * example over SSH. */
	if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
		SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
		if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
			fprintf(stderr, "SDL can't start: %s\n", SDL_GetError());
			return 1;
		}
	}
	bc7_codec_init();
	bc6h_codec_init();
	const bool bc7 = run(BCN_GPU_BC7, argv + 1, argc - 1);
	const bool bc6h = run(BCN_GPU_BC6H, argv + 1, argc - 1);
	SDL_QuitSubSystem(SDL_INIT_VIDEO);
	return bc7 && bc6h ? 0 : 1;
}
