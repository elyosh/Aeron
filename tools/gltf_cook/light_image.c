#include "light_image.h"

#include "emissive_light_model.h"
#include "png_write.h"

#include <math.h>
#include <stdlib.h>

static float to_srgb(float c) {
	c = fminf(fmaxf(c, 0.0f), 1.0f);
	return c <= 0.0031308f ? 12.92f * c : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

static int compare_floats(const void* a, const void* b) {
	const float x = *(const float*)a, y = *(const float*)b;
	return (x > y) - (x < y);
}

/* Returns the exposure that maps the median light to 0.25, over the pixels
 * whose `use` is set. */
float light_image_exposure(const float* rgb, const uint8_t* use, size_t count) {
	float* values = malloc((count + 1) * sizeof *values);
	size_t n = 0;
	for (size_t i = 0; values && i < count; ++i)
		if (use[i])
			values[n++] = emissive_luminance(&rgb[3 * i]);
	float scale = 1.0f;
	if (n) {
		qsort(values, n, sizeof *values, compare_floats);
		scale = values[n / 2] > 0.0f ? 0.25f / values[n / 2] : 1.0f;
	}
	free(values);
	return scale;
}

/* Writes the pixels as a PNG, tone mapped with `scale` and a curve that
 * keeps detail up to 16 times the median. The pixels whose `use` is 0 get
 * `other[kind]`. */
bool light_image_write(const char* path, int width, int height, const float* rgb, const uint8_t* use,
					   const uint8_t* kind, const uint8_t other[][3], float scale) {
	uint8_t* rgba = malloc((size_t)width * height * 4);
	if (!rgba)
		return false;
	const float white = 4.0f;
	for (size_t i = 0; i < (size_t)width * height; ++i) {
		for (int c = 0; c < 3; ++c) {
			const float x = scale * rgb[3 * i + c];
			const float mapped = x * (1.0f + x / (white * white)) / (1.0f + x);
			rgba[4 * i + c] =
				use[i] ? (uint8_t)lrintf(255.0f * to_srgb(mapped)) : other[kind ? kind[i] : 0][c];
		}
		rgba[4 * i + 3] = 255;
	}
	const bool ok = write_png_rgba(path, width, height, rgba);
	free(rgba);
	return ok;
}
