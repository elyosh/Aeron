/*
 * effect_bake volume-flipbook [--pixels N] [--sun X,Y,Z] [--ambient A] [--peak P] FOLDER NAME
 *
 * Bakes the sprite flipbook of an explosion volume (sprite_flipbook.h), which a game can draw where it
 * doesn't draw the volume itself. FOLDER holds NAME.volume and NAME.yaml. Writes FOLDER/NAME_flipbook.yaml
 * and its pages, from pictures N pixels wide (512 by default).
 *
 * The volume is drawn alone (volume_render.h), seen from far away along its z axis so the view is nearly
 * flat: a picture every 64 ms from the volume's start, for as long as the volume lasts. Each frame of the
 * flipbook has the time of its picture, and the flows between them let the game blend the pictures at any
 * moment. Each picture covers the volume's extent (AeronVolumeEffect_Extent), centred on its origin. Effects
 * draw the flipbook at the size of the volume's largest smoke box, so the sprite and the volume match.
 *
 * Each frame is drawn twice, over black and over white: the black picture is the premultiplied colour, and
 * the difference gives the alpha. The colour is stored divided by `peak`. By default `peak` is the 99.9th
 * percentile of the lit pixels in the brightest frame; brighter pixels are clipped. The flipbook stores the
 * peak as its brightness, which the game multiplies the sprites by, so they're as bright as the volume. The
 * sun and the ambient light are baked in. The sun is in camera space (x right, y up, z away from the camera),
 * from the upper left on the camera's side by default.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "aeron/config_file.h"
#include "aeron/vfs.h"
#include "effect_bake.h"
#include "sprite_flipbook.h"
#include "tool_threads.h"
#include "volume_render.h"

/* Time between two pictures, in seconds. */
#define FLIPBOOK_FRAME_SECONDS 0.064
/* Camera distance, in volume extents. The view is nearly flat. */
#define CAMERA_DISTANCE 50.0

typedef struct PackExtent {
	int    frames;
	double frame_seconds, extent, reach;
} PackExtent;

static int flipbook_error(const char* message, const char* detail) {
	fprintf(stderr, "volume-flipbook: %s%s%s\n", message, detail ? ": " : "", detail ? detail : "");
	return 0;
}

/* Prints why the command stops, and returns `code`. */
static int flipbook_exit(int code, const char* message, const char* detail) {
	flipbook_error(message, detail);
	return code;
}

/* Reads the pack's frame count and rate, and its extent as aeron measures it: the largest side of the frames'
 * smoke boxes, grown by a voxel on each side. Also sets `reach`, the farthest a box goes from the grid's
 * centre along any axis. */
static int read_pack_extent(const char* folder, const char* name, PackExtent* out) {
	AeronVfs*        vfs  = AeronVfs_Create(NULL);
	AeronConfigFile* file = NULL;
	AeronConfigError error;
	char             path[512];
	memset(&error, 0, sizeof error);
	snprintf(path, sizeof path, "%s.yaml", name);
	if (!vfs || !AeronVfs_SetRoot(vfs, AERON_VFS_ROOT_ASSET, folder) ||
		!AeronConfigFile_LoadYamlEx(vfs, AERON_VFS_ROOT_ASSET, path, &file, &error)) {
		AeronVfs_Destroy(vfs);
		return flipbook_error("the pack's YAML can't be read", path);
	}
	const AeronConfigNode* root   = AeronConfigFile_Root(file);
	const AeronConfigNode* frames = AeronConfigNode_MapGet(root, "frame");
	const int              grid   = (int)AeronConfigNode_Int(AeronConfigNode_MapGet(root, "grid"), 0);
	const double           voxel  = AeronConfigNode_Float(AeronConfigNode_MapGet(root, "voxel"), 0);
	out->frames                   = (int)AeronConfigNode_Int(AeronConfigNode_MapGet(root, "frames"), 0);
	out->frame_seconds            = AeronConfigNode_Float(AeronConfigNode_MapGet(root, "frame_seconds"), 0);
	out->extent = out->reach = 0;
	int ok                   = grid > 0 && voxel > 0 && out->frames > 0 && out->frame_seconds > 0 &&
							   (int)AeronConfigNode_SequenceCount(frames) == out->frames;
	for (int f = 0; ok && f < out->frames; ++f) {
		const AeronConfigNode* box =
			AeronConfigNode_MapGet(AeronConfigNode_SequenceGet(frames, (size_t)f), "box");
		if (AeronConfigNode_SequenceCount(box) != 6) {
			ok = 0;
			break;
		}
		int b[6];
		for (int k = 0; k < 6; ++k)
			b[k] = (int)AeronConfigNode_Int(AeronConfigNode_SequenceGet(box, (size_t)k), -1);
		if (b[3] < b[0])
			continue; /* no smoke */
		for (int a = 0; a < 3; ++a) {
			const int lo = b[a] - 1 > 0 ? b[a] - 1 : 0, hi = b[3 + a] + 2 < grid ? b[3 + a] + 2 : grid;
			out->extent = fmax(out->extent, (hi - lo) * voxel);
			out->reach  = fmax(out->reach, fmax(0.5 * grid - lo, hi - 0.5 * grid) * voxel);
		}
	}
	AeronConfigFile_Destroy(file);
	AeronVfs_Destroy(vfs);
	return ok && out->extent > 0
			   ? 1
			   : flipbook_error("the YAML has no frames with smoke, or isn't a pack's YAML", path);
}

/* Combines the pictures over black and over white into pictures of linear premultiplied colour and alpha, 4
 * floats per pixel, each on a canvas of sprite_canvas_side(pixels). Returns the malloc'd pictures, or NULL
 * after printing an error. */
static float** combine_frames(float* const* black, float* const* white, int game_frames, int pixels) {
	const int    canvas   = sprite_canvas_side(pixels);
	float**      pictures = calloc((size_t)game_frames, sizeof(float*));
	const size_t n        = (size_t)pixels * pixels;
	for (int i = 0; pictures && i < game_frames; ++i) {
		const float *b = black[i], *w = white[i];
		pictures[i] = calloc((size_t)canvas * canvas * 4, sizeof(float));
		if (!pictures[i]) {
			flipbook_error("out of memory", NULL);
			for (int j = 0; j < i; ++j)
				free(pictures[j]);
			free(pictures);
			return NULL;
		}
		for (size_t p = 0; p < n; ++p) {
			const double through =
				((w[p * 3] - b[p * 3]) + (w[p * 3 + 1] - b[p * 3 + 1]) + (w[p * 3 + 2] - b[p * 3 + 2])) / 3.0;
			float* o = pictures[i] + ((p / pixels) * canvas + p % pixels) * 4;
			for (int c = 0; c < 3; ++c)
				o[c] = b[p * 3 + c] > 0 ? b[p * 3 + c] : 0;
			o[3] = (float)(through < 0 ? 1 : through > 1 ? 0 : 1 - through);
		}
	}
	return pictures;
}

static int parse_vector(const char* s, double v[3]) {
	return sscanf(s, "%lf,%lf,%lf", &v[0], &v[1], &v[2]) == 3;
}

int volume_flipbook_main(int argc, char** argv) {
	double      sun[3] = { -0.45, 0.55, -0.70 }, ambient = 0.0, peak = 0.0;
	const char* pos[2];
	int         npos = 0, pixels = 512;
	for (int i = 2; i < argc; ++i) {
		if (!strcmp(argv[i], "--pixels") && i + 1 < argc)
			pixels = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--sun") && i + 1 < argc) {
			if (!parse_vector(argv[++i], sun))
				return flipbook_exit(2, "--sun needs X,Y,Z", NULL);
		} else if (!strcmp(argv[i], "--ambient") && i + 1 < argc)
			ambient = atof(argv[++i]);
		else if (!strcmp(argv[i], "--peak") && i + 1 < argc)
			peak = atof(argv[++i]);
		else if (argv[i][0] == '-' && argv[i][1] == '-') {
			return flipbook_exit(2, "unknown option", argv[i]);
		} else if (npos < 2)
			pos[npos++] = argv[i];
		else
			return flipbook_exit(2, "expected only FOLDER NAME", argv[i]);
	}
	if (npos < 2)
		return flipbook_exit(2, "give FOLDER NAME", NULL);
	if (pixels < 4 || pixels > 2048)
		return flipbook_exit(2, "--pixels must be from 4 to 2048", NULL);
	g_threads          = SDL_GetNumLogicalCPUCores();
	g_threads          = g_threads < 1 ? 1 : g_threads > MAX_THREADS ? MAX_THREADS : g_threads;
	const char* folder = pos[0];
	const char* name   = pos[1];
	PackExtent  pack;
	if (!read_pack_extent(folder, name, &pack))
		return 1;
	if (pack.reach > 0.5 * pack.extent * 1.001)
		fprintf(stderr,
				"volume-flipbook: the smoke reaches %.0f%% past the sprite's edge, measured from the "
				"volume's centre, and is cut off there\n",
				100.0 * (pack.reach / (0.5 * pack.extent) - 1.0));
	const int game_frames = (int)ceil(pack.frames * pack.frame_seconds / FLIPBOOK_FRAME_SECONDS - 1e-6);
	if (game_frames < 1 || game_frames > 1024)
		return flipbook_exit(1, "the volume lasts too long: a flipbook holds at most 1024 pictures of 64 ms",
							 NULL);
	/* the camera far enough that the view is nearly flat, its field of view holding the volume's extent */
	const double       distance = CAMERA_DISTANCE * pack.extent;
	const VolumeRender render   = { folder,
									name,
									pixels,
									game_frames,
									1.0 / FLIPBOOK_FRAME_SECONDS,
									distance,
									2.0 * atan(0.5 * pack.extent / distance) * 180.0 / 3.14159265358979,
									{ sun[0], sun[1], sun[2] },
									ambient };
	float**            black    = calloc((size_t)game_frames, sizeof(float*));
	float**            white    = calloc((size_t)game_frames, sizeof(float*));
	float**            pictures = NULL;
	int                ok       = black && white && volume_render(&render, black, white) &&
								  (pictures = combine_frames(black, white, game_frames, pixels)) != NULL;
	for (int i = 0; i < game_frames; ++i) {
		free(black ? black[i] : NULL);
		free(white ? white[i] : NULL);
	}
	free(black), free(white);
	const size_t canvas = (size_t)sprite_canvas_side(pixels) * sprite_canvas_side(pixels);
	if (ok && !(peak > 0))
		peak = sprite_brightness_peak(pictures, game_frames, canvas);
	if (ok && !(peak > 0))
		ok = flipbook_error("the volume is empty in every picture", NULL);
	if (ok) {
		double* times   = malloc(sizeof(double) * (size_t)game_frames);
		int*    numbers = malloc(sizeof(int) * (size_t)game_frames);
		for (int i = 0; i < game_frames; ++i) {
			times[i] = i * FLIPBOOK_FRAME_SECONDS, numbers[i] = i;
			for (size_t p = 0; p < canvas; ++p)
				for (int c = 0; c < 3; ++c)
					pictures[i][p * 4 + c] = (float)(pictures[i][p * 4 + c] / peak);
		}
		char base[300], comment[600];
		snprintf(base, sizeof base, "%s_flipbook", name);
		snprintf(comment, sizeof comment,
				 "%s_flipbook: sprite flipbook of the volume %s, written by effect_bake volume-flipbook. Its "
				 "colour "
				 "times its brightness is the volume's radiance.",
				 name, name);
		StepTimes        steps = { 0 };
		const SpriteBake bake  = { .out_dir    = folder,
								   .base       = base,
								   .comment    = comment,
								   .width      = pixels,
								   .height     = pixels,
								   .count      = game_frames,
								   .pictures   = pictures,
								   .times      = times,
								   .numbers    = numbers,
								   .duration   = pack.frames * pack.frame_seconds,
								   .brightness = peak,
								   .max_error  = 0,
								   .report     = flipbook_print_line };
		steps.mark             = now_s();
		ok                     = sprite_flipbook_write(&bake, &steps);
		if (ok)
			printf("%s_flipbook: %d frames of %d px, brightness %.4g\n", name, game_frames, pixels, peak);
		free(times), free(numbers);
	}
	for (int i = 0; pictures && i < game_frames; ++i)
		free(pictures[i]);
	free(pictures);
	return ok ? 0 : 1;
}
