/* Pictures for the sprite flipbook writer (sprite_flipbook.h): 8-bit sRGB to linear colour, and placing and
 * resizing a picture on its canvas. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sprite_flipbook.h"
#include "srgb8.h"

void sprite_linear_from_srgb8(const uint8_t* rgba, size_t pixels, float* out) {
	for (size_t p = 0; p < pixels; ++p) {
		const float a = rgba[p * 4 + 3] / 255.0f;
		for (int c = 0; c < 3; ++c)
			out[p * 4 + c] = srgb8_to_linear(rgba[p * 4 + c]) * a;
		out[p * 4 + 3] = a;
	}
}

/* The input samples and weights of each output sample along one axis: the average of the samples it covers
 * when shrinking, and the linear interpolation between sample centres when growing. */
typedef struct Taps {
	int    width; /* taps per output sample */
	int*   first; /* each output sample's first input sample */
	float* weight;
} Taps;

static Taps make_taps(int in, int out) {
	const double f = (double)in / out;
	Taps         t = { f > 1 ? (int)ceil(f) + 1 : 2, malloc(sizeof(int) * (size_t)out), NULL };
	t.weight       = calloc((size_t)out * t.width, sizeof(float));
	for (int o = 0; o < out; ++o) {
		float* w = t.weight + (size_t)o * t.width;
		if (f > 1) {
			const double x0 = o * f, x1 = x0 + f;
			t.first[o] = (int)x0;
			for (int k = 0; k < t.width; ++k) {
				const int i = t.first[o] + k;
				if (i < in && i < x1)
					w[k] = (float)((fmin(x1, i + 1.0) - fmax(x0, (double)i)) / f);
			}
		} else {
			const double x = fmin(fmax((o + 0.5) * f - 0.5, 0.0), in - 1.0);
			t.first[o]     = (int)x;
			w[0]           = (float)(1.0 - (x - t.first[o]));
			w[1]           = t.first[o] + 1 < in ? (float)(x - t.first[o]) : 0.0f;
			if (t.first[o] + 1 >= in)
				w[0] = 1.0f;
		}
	}
	return t;
}

/* Resizes a sw×sh picture of 4 floats per pixel to dw×dh, written into a canvas `stride` pixels wide. */
static void resize_rgba(const float* src, int sw, int sh, float* dst, int dw, int dh, int stride) {
	const Taps across = make_taps(sw, dw), down = make_taps(sh, dh);
	float*     rows = calloc((size_t)dw * sh * 4, sizeof(float));
	for (int y = 0; y < sh; ++y)
		for (int x = 0; x < dw; ++x)
			for (int k = 0; k < across.width; ++k) {
				const int   i = across.first[x] + k;
				const float w = across.weight[(size_t)x * across.width + k];
				if (i < sw && w != 0.0f)
					for (int c = 0; c < 4; ++c)
						rows[((size_t)y * dw + x) * 4 + c] += w * src[((size_t)y * sw + i) * 4 + c];
			}
	for (int y = 0; y < dh; ++y)
		for (int x = 0; x < dw; ++x) {
			float* o = dst + ((size_t)y * stride + x) * 4;
			o[0] = o[1] = o[2] = o[3] = 0.0f;
			for (int k = 0; k < down.width; ++k) {
				const int   i = down.first[y] + k;
				const float w = down.weight[(size_t)y * down.width + k];
				if (i < sh && w != 0.0f)
					for (int c = 0; c < 4; ++c)
						o[c] += w * rows[((size_t)i * dw + x) * 4 + c];
			}
		}
	free(rows), free(across.first), free(across.weight), free(down.first), free(down.weight);
}

void sprite_place_picture(const float* picture, int width, int height, float* canvas, int stride, int x,
						  int y, int to_width, int to_height) {
	float* corner = canvas + ((size_t)y * stride + x) * 4;
	if (width == to_width && height == to_height)
		for (int row = 0; row < height; ++row)
			memcpy(corner + (size_t)row * stride * 4, picture + (size_t)row * width * 4,
				   sizeof(float) * (size_t)width * 4);
	else
		resize_rgba(picture, width, height, corner, to_width, to_height, stride);
}
