/*
 * Restores an 8-bit texture (texture_restore.h) from a PNG and writes the
 * result as a PNG, to test the GPU runner against PyTorch.
 *
 * Usage: aeron_texture_restore [--float] [--repeat <n>] [--weights <file.tza>] <in.png> <out.png>
 *   --float    uses 32-bit values in the convolutions, even when the GPU has 16-bit types
 *   --repeat   runs the network n times and prints the time of each run
 *   --weights  reads the network's weights from this file (default:
 *              texture_restore.tza, found with cnn_network_path)
 */

#include "cnn.h"
#include "texture_restore.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

static void* read_file(const char* path, size_t* size) {
	FILE* f = fopen(path, "rb");
	if (!f)
		return NULL;
	void* data = NULL;
	if (fseek(f, 0, SEEK_END) == 0) {
		const long length = ftell(f);
		if (length > 0 && fseek(f, 0, SEEK_SET) == 0 && (data = malloc((size_t)length)) != NULL &&
			fread(data, 1, (size_t)length, f) != (size_t)length) {
			free(data);
			data = NULL;
		}
		*size = length > 0 ? (size_t)length : 0;
	}
	fclose(f);
	return data;
}

int main(int argc, char** argv) {
	bool half = true;
	int repeat = 1, arg = 1;
	const char* weights_path = NULL;
	for (; arg < argc && argv[arg][0] == '-'; ++arg) {
		if (strcmp(argv[arg], "--float") == 0)
			half = false;
		else if (strcmp(argv[arg], "--repeat") == 0 && arg + 1 < argc)
			repeat = atoi(argv[++arg]);
		else if (strcmp(argv[arg], "--weights") == 0 && arg + 1 < argc)
			weights_path = argv[++arg];
		else
			break;
	}
	if (argc - arg != 2 || repeat < 1) {
		fprintf(stderr, "usage: %s [--float] [--repeat <n>] [--weights <file.tza>] <in.png> <out.png>\n",
				argv[0]);
		return 2;
	}
	char found[4096];
	if (!weights_path) {
		if (!cnn_network_path(TEXTURE_RESTORE_WEIGHTS, found, sizeof found)) {
			fprintf(stderr, "can't find %s in networks/ beside the program\n", TEXTURE_RESTORE_WEIGHTS);
			return 1;
		}
		weights_path = found;
	}
	size_t size = 0;
	void* weights = read_file(weights_path, &size);
	if (!weights) {
		fprintf(stderr, "can't read %s\n", weights_path);
		return 1;
	}
	int width, height, channels;
	uint8_t* image = stbi_load(argv[arg], &width, &height, &channels, 4);
	if (!image) {
		fprintf(stderr, "can't read %s: %s\n", argv[arg], stbi_failure_reason());
		free(weights);
		return 1;
	}
	const Uint64 t0 = SDL_GetTicksNS();
	AeronTextureRestore* d = aeron_texture_restore_open(weights, size, half);
	free(weights);
	if (!d) {
		fprintf(stderr, "can't open the network: %s\n", SDL_GetError());
		return 1;
	}
	printf("opened in %.0f ms, %s values\n", (double)(SDL_GetTicksNS() - t0) / 1e6,
		   aeron_texture_restore_half(d) ? "16-bit" : "32-bit");
	const size_t bytes = (size_t)width * height * 4;
	uint8_t* work = malloc(bytes);
	int status = 0;
	for (int r = 0; r < repeat && work; ++r) {
		memcpy(work, image, bytes);
		const Uint64 t = SDL_GetTicksNS();
		if (!aeron_texture_restore_run(d, work, (uint32_t)width, (uint32_t)height)) {
			fprintf(stderr, "the network failed: %s\n", SDL_GetError());
			status = 1;
			break;
		}
		const double seconds = (double)(SDL_GetTicksNS() - t) / 1e9;
		printf("run %d: %.1f ms, %.3f s per million texels\n", r + 1, seconds * 1e3,
			   seconds / ((double)width * height / 1e6));
	}
	if (status == 0 && work) {
		/* Keep the source's alpha. An image without alpha is written without
		   alpha. */
		const int out_channels = channels == 2 || channels == 4 ? 4 : 3;
		if (out_channels == 3)
			for (size_t i = 0; i < (size_t)width * height; ++i)
				memmove(&work[3 * i], &work[4 * i], 3);
		if (!stbi_write_png(argv[arg + 1], width, height, out_channels, work, width * out_channels)) {
			fprintf(stderr, "can't write %s\n", argv[arg + 1]);
			status = 1;
		}
	}
	free(work);
	stbi_image_free(image);
	aeron_texture_restore_close(d);
	SDL_Quit();
	return status;
}
