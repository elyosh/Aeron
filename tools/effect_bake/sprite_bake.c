/*
 * effect_bake sprite [options] SOURCE OUT_DIR NAME
 *
 * Bakes a sprite flipbook (sprite_flipbook.h), OUT_DIR/NAME_sprite.yaml and its pages. SOURCE is either:
 *   - a folder of PNG files, all the same size, 8-bit sRGB with straight alpha. They play in natural name
 *     order (puff_2.png before puff_10.png), at --fps N frames per second;
 *   - or an EmberGen export as for a six-way flipbook (sixway.h), of which only cam_front and export.json are
 *     read. The pictures are cam_front's Render All, premultiplied, with Render All.A as the opacity, at
 *     export.json's playback_fps or --fps.
 *     The look fitted from the SDR layer is applied to them, as for six-way flipbooks. The colour is stored
 *     divided by its peak, which the YAML gives as `brightness`.
 * Options:
 *   --pixels W: the pictures' width, keeping their aspect. PNGs keep their size by default, and EmberGen's
 *     pictures become 512 pixels wide;
 *   --frames FIRST-LAST: the PNG files at these positions, counted from 0, or these EmberGen frames;
 *   --max-error E: keep only the frames needed to rebuild the others within E: 0.03 by default, 0 keeps every
 *     frame;
 *   --threads N (all cores).
 */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "bc7_codec.h"
#include "effect_bake.h"
#include "exr_read.h"
#include "png_read.h"
#include "sixway_look.h"
#include "sprite_flipbook.h"
#include "tool_text.h"
#include "tool_threads.h"

/* Default width of the pictures from an EmberGen export. */
#define EMBERGEN_PIXELS 512
/* Below this opacity, a pixel's colour is light alone, and the look is applied to it as it is. */
#define LOOK_MIN_ALPHA 1e-3

static const char* const USAGE =
	"usage: effect_bake sprite [--fps N] [--pixels W] [--max-error E] [--frames FIRST-LAST] "
	"[--threads N] SOURCE OUT_DIR NAME\n";

typedef struct Options {
	int         pixels, first, last, threads;
	double      fps, max_error;
	const char *source, *out_dir, *name;
} Options;

/* Parses the command line. Returns 0, or an exit code after printing an error. */
static int parse_options(int argc, char** argv, Options* options) {
	*options = (Options) { 0, -1, -1, SDL_GetNumLogicalCPUCores(), 0, DEFAULT_MAX_ERROR, NULL, NULL, NULL };
	const char* positional[3];
	int         count = 0;
	for (int i = 2; i < argc; ++i) {
		const char* arg = argv[i];
		if (!strcmp(arg, "--fps") && i + 1 < argc)
			options->fps = atof(argv[++i]);
		else if (!strcmp(arg, "--pixels") && i + 1 < argc)
			options->pixels = atoi(argv[++i]);
		else if (!strcmp(arg, "--max-error") && i + 1 < argc)
			options->max_error = atof(argv[++i]);
		else if (!strcmp(arg, "--threads") && i + 1 < argc)
			options->threads = atoi(argv[++i]);
		else if (!strcmp(arg, "--frames") && i + 1 < argc) {
			if (sscanf(argv[++i], "%d-%d", &options->first, &options->last) != 2 || options->first < 0 ||
				options->last < options->first) {
				fprintf(stderr, "--frames needs FIRST-LAST\n");
				return 2;
			}
		} else if (arg[0] == '-' && arg[1]) {
			fprintf(stderr, "%s: unknown option\n%s", arg, USAGE);
			return 2;
		} else if (count < 3)
			positional[count++] = arg;
		else {
			fprintf(stderr, "%s: expected only SOURCE OUT_DIR NAME\n", arg);
			return 2;
		}
	}
	if (count != 3 || options->pixels < 0 || options->pixels > 8192) {
		fputs(USAGE, stderr);
		return 2;
	}
	options->source = positional[0], options->out_dir = positional[1], options->name = positional[2];
	return 0;
}

/* ---- PNG files ---- */

/* Compares names with their runs of digits as numbers, so puff_2 comes before puff_10. */
static int natural_compare(const void* a, const void* b) {
	const char *x = *(const char* const*)a, *y = *(const char* const*)b;
	while (*x && *y) {
		if (isdigit((unsigned char)*x) && isdigit((unsigned char)*y)) {
			while (*x == '0' && isdigit((unsigned char)x[1]))
				++x;
			while (*y == '0' && isdigit((unsigned char)y[1]))
				++y;
			const char *xs = x, *ys = y;
			while (isdigit((unsigned char)*x))
				++x;
			while (isdigit((unsigned char)*y))
				++y;
			if (x - xs != y - ys)
				return x - xs < y - ys ? -1 : 1;
			const int c = strncmp(xs, ys, (size_t)(x - xs));
			if (c)
				return c;
		} else {
			const int cx = tolower((unsigned char)*x), cy = tolower((unsigned char)*y);
			if (cx != cy)
				return cx - cy;
			++x, ++y;
		}
	}
	return (unsigned char)*x - (unsigned char)*y;
}

/* The pictures read from the source, on their canvases, and their times. */
typedef struct Source {
	int     width, height, count;
	float** pictures;
	double* times;
	int*    numbers;
	double  duration, brightness;
} Source;

/* Reads the PNG files of a folder. Returns 0 after printing an error. */
static int read_pngs(const Options* options, Source* source) {
	int    found = 0;
	char** names = SDL_GlobDirectory(options->source, "*.png", SDL_GLOB_CASEINSENSITIVE, &found);
	if (!names || found < 1) {
		fprintf(stderr, "%s: no PNG files\n", options->source);
		SDL_free(names);
		return 0;
	}
	qsort(names, (size_t)found, sizeof(char*), natural_compare);
	const int first = options->first >= 0 ? options->first : 0;
	const int last =
		options->first >= 0 ? (options->last < found - 1 ? options->last : found - 1) : found - 1;
	if (first > last) {
		fprintf(stderr, "%s: no PNG files at positions %d to %d (there are %d)\n", options->source,
				options->first, options->last, found);
		SDL_free(names);
		return 0;
	}
	if (!(options->fps > 0)) {
		fprintf(stderr, "PNG files have no frame rate: give --fps N\n");
		SDL_free(names);
		return 0;
	}
	source->count    = last - first + 1;
	source->pictures = calloc((size_t)source->count, sizeof(float*));
	source->times    = malloc(sizeof(double) * (size_t)source->count);
	source->numbers  = malloc(sizeof(int) * (size_t)source->count);
	int ok = 1, w0 = 0, h0 = 0, cw = 0, odd = 0;
	for (int i = 0; ok && i < source->count; ++i) {
		char     path[1200], err[256];
		uint8_t* rgba = NULL;
		int      w = 0, h = 0;
		snprintf(path, sizeof path, "%s/%s", options->source, names[first + i]);
		if (!read_png_rgba(path, &rgba, &w, &h, err, sizeof err)) {
			fprintf(stderr, "%s: %s\n", path, err);
			ok = 0;
			break;
		}
		if (i == 0) {
			w0 = w, h0 = h;
			source->width  = options->pixels ? options->pixels : w;
			source->height = options->pixels ? (int)lround((double)h * options->pixels / w) : h;
			source->height = source->height < 1 ? 1 : source->height;
			cw             = sprite_canvas_side(source->width);
		}
		if (w != w0 || h != h0) {
			if (!odd++)
				fprintf(stderr, "the PNG files must all be %d x %d, as %s is; these differ:\n", w0, h0,
						names[first]);
			fprintf(stderr, "  %s: %d x %d\n", names[first + i], w, h);
			free(rgba);
			continue;
		}
		float* linear = malloc(sizeof(float) * (size_t)w * h * 4);
		sprite_linear_from_srgb8(rgba, (size_t)w * h, linear);
		free(rgba);
		source->pictures[i] = calloc((size_t)cw * sprite_canvas_side(source->height) * 4, sizeof(float));
		sprite_place_picture(linear, w, h, source->pictures[i], cw, 0, 0, source->width, source->height);
		free(linear);
		source->times[i]   = i / options->fps;
		source->numbers[i] = first + i;
	}
	SDL_free(names);
	if (odd)
		ok = 0;
	source->duration = source->count / options->fps;
	if (ok)
		printf("PICTURES %d PNG files of %d x %d, at %g frames per second\n", source->count, w0, h0,
			   options->fps);
	return ok;
}

/* ---- EmberGen exports ---- */

/* Reading cam_front's pictures, one per thread. */
typedef struct ExportRead {
	const char*       dir;
	const char*       prefix;
	const int*        numbers;
	const SixwayLook* look;
	Source*           source;
	int *             widths, *heights; /* each picture's size, to check they're all the same */
	int               failed;
	char              err[600];
} ExportRead;

static void read_export_picture(void* context, int i, int thread) {
	(void)thread;
	static const char* const channels[4] = { "Render All.R", "Render All.G", "Render All.B", "Render All.A" };
	ExportRead*              job         = context;
	Source*                  source      = job->source;
	char                     path[1400], err[512];
	float*                   in[4] = { NULL, NULL, NULL, NULL };
	int                      w = 0, h = 0;
	snprintf(path, sizeof path, "%s/%s%d.exr", job->dir, job->prefix, job->numbers[i]);
	if (!exr_read_channels(path, 4, channels, &w, &h, in, err, sizeof err)) {
		job->failed = 1;
		snprintf(job->err, sizeof job->err, "%s: %s", path, err);
		return;
	}
	/* the look, applied to the straight colour of each pixel, then premultiplied again */
	float* rgba = malloc(sizeof(float) * (size_t)w * h * 4);
	for (size_t p = 0; p < (size_t)w * h; ++p) {
		const double a = fmin(fmax(isfinite(in[3][p]) ? in[3][p] : 0.0, 0.0), 1.0);
		double       colour[3], treated[3];
		for (int c = 0; c < 3; ++c) {
			const double v = isfinite(in[c][p]) ? fmax(in[c][p], 0.0) : 0.0;
			colour[c]      = a > LOOK_MIN_ALPHA ? v / a : v;
		}
		sixway_look_apply(job->look, colour, treated);
		for (int c = 0; c < 3; ++c)
			rgba[p * 4 + c] = (float)(fmax(treated[c], 0.0) * (a > LOOK_MIN_ALPHA ? a : 1.0));
		rgba[p * 4 + 3] = (float)a;
	}
	for (int c = 0; c < 4; ++c)
		free(in[c]);
	job->widths[i] = w, job->heights[i] = h;
	const int width  = source->width;
	const int height = (int)lround((double)h * width / w);
	source->pictures[i] =
		calloc((size_t)sprite_canvas_side(width) * sprite_canvas_side(height) * 4, sizeof(float));
	sprite_place_picture(rgba, w, h, source->pictures[i], sprite_canvas_side(width), 0, 0, width, height);
	free(rgba);
}

/* Reads cam_front's pictures of an EmberGen export. Returns 0 after printing an error. */
static int read_export(const Options* options, Source* source, double start) {
	char dir[1100], prefix[256];
	int* all = NULL;
	snprintf(dir, sizeof dir, "%s/cam_front", options->source);
	const int found = sixway_list_frames(dir, prefix, sizeof prefix, &all);
	int       count = 0;
	for (int i = 0; i < found; ++i)
		if (options->first < 0 || (all[i] >= options->first && all[i] <= options->last))
			all[count++] = all[i];
	if (count < 1) {
		fprintf(stderr, "%s: no pictures\n", dir);
		free(all);
		return 0;
	}
	double fps = options->fps;
	if (!(fps > 0)) {
		char path[1200];
		snprintf(path, sizeof path, "%s/export.json", options->source);
		char* json = read_file(path, NULL);
		fps        = json ? json_number_at(json, "playback_fps", 0) : 0;
		free(json);
		if (!(fps > 0)) {
			fprintf(stderr,
					"%s: no playback_fps (playback rate in frames per second). Add it, or give --fps N\n",
					path);
			free(all);
			return 0;
		}
	}
	SixwayLook look;
	char       err[1024];
	if (!sixway_look_from_export(options->source, &look, err, sizeof err)) {
		fprintf(stderr, "%s\nTo fit the look, export cam_front's Render All in SDR too\n", err);
		free(all);
		return 0;
	}
	printf("LOOK fitted on %d frames from layer \"%s\": exposure %.4f, mean error against EmberGen's display "
		   "%.4f with "
		   "the look and %.4f without (%.1f s)\n",
		   look.frames, look.sdr_layer, look.exposure, look.gap_look, look.gap_agx, now_s() - start);
	source->count    = count;
	source->width    = options->pixels ? options->pixels : EMBERGEN_PIXELS;
	source->pictures = calloc((size_t)count, sizeof(float*));
	source->times    = malloc(sizeof(double) * (size_t)count);
	source->numbers  = all;
	int*       sizes = malloc(sizeof(int) * (size_t)count * 2);
	ExportRead job   = { dir, prefix, all, &look, source, sizes, sizes + count, 0, "" };
	parallel_for(count, read_export_picture, &job);
	int odd = 0;
	for (int i = 1; !job.failed && i < count; ++i)
		if (sizes[i] != sizes[0] || sizes[count + i] != sizes[count]) {
			if (!odd++)
				fprintf(stderr, "the pictures must all be %d x %d, as frame %d is; these differ:\n", sizes[0],
						sizes[count], all[0]);
			fprintf(stderr, "  frame %d: %d x %d\n", all[i], sizes[i], sizes[count + i]);
		}
	if (!job.failed)
		source->height = (int)lround((double)sizes[count] * source->width / sizes[0]);
	free(sizes);
	if (job.failed || odd) {
		if (job.failed)
			fprintf(stderr, "%s\n", job.err);
		return 0;
	}
	for (int i = 0; i < count; ++i)
		source->times[i] = (all[i] - all[0]) / fps;
	source->duration = source->times[count - 1] + 1.0 / fps;
	/* stored divided by its peak, so that its brightest pixels fit in 8 bits */
	const size_t canvas = (size_t)sprite_canvas_side(source->width) * sprite_canvas_side(source->height);
	source->brightness  = sprite_brightness_peak(source->pictures, count, canvas);
	if (!(source->brightness > 0)) {
		fprintf(stderr, "%s: every picture is empty\n", dir);
		return 0;
	}
	for (int i = 0; i < count; ++i)
		for (size_t p = 0; p < canvas; ++p)
			for (int c = 0; c < 3; ++c)
				source->pictures[i][p * 4 + c] = (float)(source->pictures[i][p * 4 + c] / source->brightness);
	printf("PICTURES %d frames of cam_front at %g frames per second, %d x %d pixels; brightness %.4g\n",
		   count, fps, source->width, source->height, source->brightness);
	return 1;
}

/* ---- Command ---- */

int sprite_bake_main(int argc, char** argv) {
	Options   options;
	const int bad = parse_options(argc, argv, &options);
	if (bad)
		return bad;
	g_threads = options.threads < 1 ? 1 : options.threads > MAX_THREADS ? MAX_THREADS : options.threads;
	bc7_codec_init();
	bc7_codec_set_max_threads((unsigned)g_threads);
	const double start = now_s();
	StepTimes    steps = { 0 };
	steps.mark         = start;
	Source source;
	memset(&source, 0, sizeof source);
	char cam_front[1100];
	snprintf(cam_front, sizeof cam_front, "%s/cam_front", options.source);
	const int ok   = SDL_GetPathInfo(cam_front, NULL) ? read_export(&options, &source, start)
													  : read_pngs(&options, &source);
	int       code = ok ? 0 : 1;
	if (ok) {
		flipbook_step_end(&steps, "pictures");
		SDL_CreateDirectory(options.out_dir);
		char base[300], comment[400];
		snprintf(base, sizeof base, "%s_sprite", options.name);
		snprintf(comment, sizeof comment, "%s: sprite flipbook written by effect_bake sprite", options.name);
		const SpriteBake bake = { .out_dir    = options.out_dir,
								  .base       = base,
								  .comment    = comment,
								  .width      = source.width,
								  .height     = source.height,
								  .count      = source.count,
								  .pictures   = source.pictures,
								  .times      = source.times,
								  .numbers    = source.numbers,
								  .duration   = source.duration,
								  .brightness = source.brightness,
								  .max_error  = options.max_error,
								  .report     = flipbook_print_line };
		code                  = sprite_flipbook_write(&bake, &steps) ? 0 : 1;
		if (!code)
			flipbook_print_done(&steps, start);
	}
	for (int i = 0; source.pictures && i < source.count; ++i)
		free(source.pictures[i]);
	free(source.pictures), free(source.times), free(source.numbers);
	return code;
}
