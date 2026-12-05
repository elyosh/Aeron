/*
 * Flat flipbooks: pictures of premultiplied colour and opacity, unlit, with a flow from each stored frame
 * to the next so the game can blend them at any speed. effect_bake flipbook writes them from PNG files or an
 * EmberGen export, effect_bake volume-flipbook from a volume's renders, and a game's importer can write them
 * from its own pictures.
 *
 * A flat flipbook is NAME.yaml (`kind: flat`), its colour pages NAME_colour.ktx2 (BC7, sRGB, premultiplied,
 * LEVELS mip levels) and its flow pages NAME_flow.ktx2 (flipbook_bake.h). The YAML gives `box_px`, the
 * largest side of the box of the visible pixels in the picture where it's largest, so that a game can size
 * the flipbook by what it shows. Each frame is cropped to what it shows. The pictures
 * are laid out on a canvas whose sides are rounded up to CROP_ALIGN, so that crops start and end on 4 x 4
 * blocks at every mip level; the canvas's extra pixels are transparent, and the YAML gives the pictures' own
 * size.
 *
 * The flows are optical flows (aeron/tools/imgbake/optical_flow.h) between the pictures as stored.
 */
#ifndef FLAT_FLIPBOOK_H
#define FLAT_FLIPBOOK_H

#include <stddef.h>

#include "flipbook_bake.h"

/* The flows are computed on the pictures scaled to this many pixels on their longer side, or on the pictures
 * themselves when they're smaller. */
#define FLOW_SIDE 256

/* Returns the canvas side for a picture side: rounded up to CROP_ALIGN. */
int flat_canvas_side(int side);

/* What a flat flipbook is made from. */
typedef struct FlatBake {
	const char* out_dir;
	const char* base;          /* the files are OUT_DIR/BASE.yaml, BASE_colour.ktx2 and BASE_flow.ktx2 */
	const char* comment;       /* the YAML file's first line, after "# " */
	int         width, height; /* the pictures' size */
	int         count;
	/* each picture, on its canvas: 4 floats per pixel, the linear colour premultiplied by the opacity,
	 * divided by `brightness` */
	float* const* pictures;
	const double* times;      /* each picture's time from the first, in seconds, increasing */
	const int*    numbers;    /* each picture's number in its source, for messages */
	double        duration;   /* from the first picture to the end of the last, in seconds */
	double        brightness; /* the colour is stored divided by this; written when above 0 */
	double        max_error;  /* above 0: keep only the pictures needed within this error, as --max-error */
	/* receives the report's lines and the errors; NULL reports nothing */
	FlipbookReport report;
	void*          report_context;
} FlatBake;

/* Bakes and writes the flipbook. It runs on g_threads threads (tool_threads.h), and the BC7 encoder on as
 * many as bc7_codec_set_max_threads allows. Sends the FRAMES, KEEP, FLOW, BOX and PAGES lines, and any error,
 * to `bake->report`. Returns 0 after an error. */
int flat_flipbook_write(const FlatBake* bake, StepTimes* steps);

/* Returns the brightness of HDR pictures: the largest 99.9th percentile, over the pictures, of the brightest
 * channel of their lit pixels. Their colour is stored divided by it. `pixels` is the number of pixels of each
 * canvas. */
double flat_brightness_peak(float* const* pictures, int count, size_t pixels);

/* ---- Pictures for the writer (flat_pictures.c) ---- */

/* Turns `pixels` pixels of 8-bit sRGB colour with straight alpha, such as PNG files have, into 4 floats per
 * pixel: the linear colour premultiplied by the opacity. Premultiplying in linear light is what the GPU's
 * sRGB decode expects; premultiplying the sRGB bytes would darken half-transparent edges. */
void flat_linear_from_srgb8(const uint8_t* rgba, size_t pixels, float* out);

/* Puts a picture of 4 floats per pixel, `width` × `height`, on a canvas `stride` pixels wide, with its top
 * left corner at x, y. When `to_width` × `to_height` differs from its size, resizes it to that: shrinking
 * averages the pixels that each new pixel covers, and growing interpolates linearly. */
void flat_place_picture(const float* picture, int width, int height, float* canvas, int stride, int x, int y,
						int to_width, int to_height);

#endif
