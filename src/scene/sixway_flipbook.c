/*
 * Flipbook files, read for a pool of flipbooks (flipbook_pool.c): six-way
 * flipbooks (aeron/scene/sixway_flipbook.h), and sprite flipbooks
 * (`kind: sprite`), which the pool loads as flat flipbooks. A file without
 * `kind` is a six-way flipbook.
 *
 * Both kinds give the pictures' size and the frames: their time, their
 * crop's page and rectangle, where the crop is in the picture, and the same
 * for their flow to the next frame. A six-way flipbook also gives each
 * frame's fire and where it shows, the light the explosion casts, the colour
 * treatment and the cells, which are uploaded whole. A sprite flipbook has
 * one colour map instead of the six-way maps, its flows are optional, and it
 * can give `brightness`. The pool loads the maps' pages, and
 * AeronSixwayInternal_OpenMap checks each map's file against the
 * description.
 *
 * This file also answers the questions of sixway_flipbook.h, and works out
 * which frames a sprite or a particle shows at a given time, with its loop,
 * for flipbooks of either kind (AeronSixwayInternal_Picture,
 * AeronSixwayInternal_Loop).
 */

#include "sixway_flipbook_internal.h"

#include "aeron/config_file.h"
#include "aeron/log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIXWAY_LOG "aeron.sixway"
/* a texture array's file, at most */
#define MAX_MAP_BYTES ((size_t)512 << 20)

static const char* const MAP_NAMES[MAP_COUNT] = { "light", "shares", "fire", "shape", "flow" };

/* ---- loading ---- */

static const AeronConfigNode* node_at(const AeronConfigNode* n, const char* key) {
	return n ? AeronConfigNode_MapGet(n, key) : NULL;
}

/* A list of `count` integers; 0 when it isn't one. */
static int node_ints(const AeronConfigNode* n, int* out, int count) {
	if (!n || AeronConfigNode_Type(n) != AERON_CONFIG_SEQUENCE || (int)AeronConfigNode_SequenceCount(n) != count)
		return 0;
	for (int i = 0; i < count; ++i)
		out[i] = (int)AeronConfigNode_Int(AeronConfigNode_SequenceGet(n, (size_t)i), 0);
	return 1;
}

static int hdr_format(AeronTextureFormat f) {
	return f == AERON_TEXTURE_FORMAT_BC6H_RGB_UFLOAT || f == AERON_TEXTURE_FORMAT_BC6H_RGB_FLOAT;
}

Ktx2* AeronSixwayInternal_OpenMap(AeronVfs* vfs, AeronVfsRoot root, const char* path, int m,
								  const AeronSixwayFlipbook* a, uint8_t** bytes) {
	size_t size = 0;
	*bytes      = NULL;
	if (!AeronVfs_ReadAll(vfs, root, path, MAX_MAP_BYTES, bytes, &size)) {
		Aeron_LogError(SIXWAY_LOG, "%s: can't read it", path);
		return NULL;
	}
	Ktx2* ktx = ktx2_open_mem(*bytes, size, path);
	if (!ktx) {
		Aeron_LogError(SIXWAY_LOG, "%s: not a KTX2 file this renderer reads", path);
		free(*bytes);
		*bytes = NULL;
		return NULL;
	}
	const AeronTextureFormat f       = ktx2_format(ktx);
	const int                is_flow = m == MAP_FLOW;
	const int                side    = is_flow ? a->flow_size : a->page_size;
	const int                layers  = is_flow ? a->flow_pages : m == MAP_FIRE ? a->fire_pages : a->pages;
	const int                levels  = is_flow ? 1 : a->levels;
	/* a sprite flipbook's colour is BC7 in sRGB */
	const int srgb      = a->sprite && !is_flow;
	const int bc7       = m == MAP_SHARES || m == MAP_SHAPE;
	const int format_ok = srgb      ? f == AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB
						  : bc7     ? f == AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM
						  : is_flow ? f == AERON_TEXTURE_FORMAT_BC5_RG_UNORM
									: hdr_format(f);
	int ok = 1;
	if (!format_ok || ktx2_face_count(ktx) != 1 || ktx2_width(ktx) != side || ktx2_height(ktx) != side ||
		ktx2_layer_count(ktx) != layers || ktx2_level_count(ktx) != levels) {
		Aeron_LogError(SIXWAY_LOG, "%s: expected %d pages of %d x %d pixels with %d levels in %s", path,
					   layers, side, side, levels,
					   srgb      ? "BC7 sRGB"
					   : bc7     ? "BC7"
					   : is_flow ? "BC5"
								 : "BC6H");
		ok = 0;
	} else if (!Aeron_TextureFormatSupported(f, AERON_TEXTURE_USAGE_SAMPLED)) {
		Aeron_LogError(SIXWAY_LOG, "%s: this device can't sample its format", path);
		ok = 0;
	}
	if (!ok) {
		ktx2_close(ktx);
		free(*bytes);
		*bytes = NULL;
		return NULL;
	}
	return ktx;
}

/* The cells (`file` beside the YAML file): "SIXCELL1", then little-endian uint32 values: the version (1), a cell's
 * size in pixels, the cells across the picture, the frames, the rectangles; per frame its first rectangle and how
 * many; then the rectangles, four bytes each: x0, y0, x1, y1 in cells, the ends excluded. The rectangles go to a
 * storage buffer, uploaded with `cmd`, which the vertex shader reads. */
static int load_cells(AeronVfs* vfs, AeronVfsRoot root, const char* folder, const char* file, AeronSixwayFlipbook* a,
					  AeronCommandBuffer* cmd) {
	char path[512];
	snprintf(path, sizeof path, "%s%s", folder, file);
	uint8_t* bytes = NULL;
	size_t   size  = 0;
	if (!AeronVfs_ReadAll(vfs, root, path, MAX_MAP_BYTES, &bytes, &size)) {
		Aeron_LogError(SIXWAY_LOG, "%s: can't read it", path);
		return 0;
	}
	uint32_t head[5] = { 0 };
	int      ok      = size >= 28 && !memcmp(bytes, "SIXCELL1", 8);
	if (ok)
		memcpy(head, bytes + 8, sizeof head);
	const size_t table = 28, rects = table + (size_t)a->frames * 8;
	ok = ok && head[0] == 1 && head[1] > 0 && head[2] * head[1] == (uint32_t)a->pixels && head[2] <= 255 &&
		 head[3] == (uint32_t)a->frames && head[4] > 0 && size == rects + (size_t)head[4] * 4;
	for (int f = 0; ok && f < a->frames; ++f) {
		memcpy(&a->frame[f].cell_first, bytes + table + (size_t)f * 8, 4);
		memcpy(&a->frame[f].cell_count, bytes + table + (size_t)f * 8 + 4, 4);
		ok = a->frame[f].cell_first <= head[4] && a->frame[f].cell_count <= head[4] - a->frame[f].cell_first;
	}
	for (uint32_t r = 0; ok && r < head[4]; ++r) {
		const uint8_t* q = bytes + rects + (size_t)r * 4;
		ok = q[0] < q[2] && q[1] < q[3] && q[2] <= head[2] && q[3] <= head[2];
	}
	for (int f = 0; ok && f < a->frames; ++f) {
		SixFrame* fr    = &a->frame[f];
		fr->cell_box[0] = fr->cell_box[1] = 255, fr->cell_box[2] = fr->cell_box[3] = 0;
		for (uint32_t r = 0; r < fr->cell_count; ++r) {
			const uint8_t* q = bytes + rects + (size_t)(fr->cell_first + r) * 4;
			for (int t = 0; t < 2; ++t) {
				fr->cell_box[t]     = q[t] < fr->cell_box[t] ? q[t] : fr->cell_box[t];
				fr->cell_box[2 + t] = q[2 + t] > fr->cell_box[2 + t] ? q[2 + t] : fr->cell_box[2 + t];
			}
		}
	}
	if (!ok) {
		Aeron_LogError(SIXWAY_LOG, "%s: not cells for these %d frames of %d pixels", path, a->frames, a->pixels);
		free(bytes);
		return 0;
	}
	a->cell_size = (int)head[1];
	a->cells     = Aeron_CreateBuffer(&(AeronBufferDesc) {
		.size = head[4] * 4, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "six-way cells" });
	ok = a->cells && Aeron_UploadBufferDataCmd(cmd, a->cells, 0, bytes + rects, head[4] * 4);
	free(bytes);
	if (!ok)
		Aeron_LogError(SIXWAY_LOG, "%s: the cells can't be uploaded", path);
	return ok;
}

/* Frame f of the YAML file's `frames`; 0 when it doesn't fit the pages. */
static int read_frame(const AeronConfigNode* n, AeronSixwayFlipbook* a, int f) {
	SixFrame* fr = &a->frame[f];
	fr->time     = (float)AeronConfigNode_Float(node_at(n, "time"), -1.0);
	fr->smoke_m  = (float)AeronConfigNode_Float(node_at(n, "smoke_m"), 0.0);
	fr->page     = (int)AeronConfigNode_Int(node_at(n, "page"), -2);
	fr->flow_page = -1;
	if (!node_ints(node_at(n, "rect"), fr->rect, 4) || !node_ints(node_at(n, "at"), fr->at, 2) || fr->page < -1 ||
		fr->page >= a->pages || !(fr->time >= 0.0f) || (f > 0 && !(fr->time > a->frame[f - 1].time)))
		return 0;
	if (fr->page >= 0 && (fr->rect[2] <= 8 || fr->rect[3] <= 8 || fr->rect[0] < 0 || fr->rect[1] < 0 ||
						  fr->rect[0] + fr->rect[2] > a->page_size || fr->rect[1] + fr->rect[3] > a->page_size))
		return 0;
	fr->fire_page              = -1;
	const AeronConfigNode* ff = node_at(n, "fire_page");
	if (ff) {
		fr->fire_page = (int)AeronConfigNode_Int(ff, -1);
		if (!node_ints(node_at(n, "fire_rect"), fr->fire_rect, 4) || !node_ints(node_at(n, "fire_at"), fr->fire_at, 2) ||
			fr->fire_page < 0 || fr->fire_page >= a->fire_pages || fr->fire_rect[2] <= 8 || fr->fire_rect[3] <= 8 ||
			fr->fire_rect[0] < 0 || fr->fire_rect[1] < 0 || fr->fire_rect[0] + fr->fire_rect[2] > a->page_size ||
			fr->fire_rect[1] + fr->fire_rect[3] > a->page_size)
			return 0;
	}
	const AeronConfigNode* fp = node_at(n, "flow_page");
	if (fp) {
		fr->flow_page = (int)AeronConfigNode_Int(fp, -1);
		if (!node_ints(node_at(n, "flow_rect"), fr->flow_rect, 4) || !node_ints(node_at(n, "flow_at"), fr->flow_at, 2) ||
			fr->flow_page < 0 || fr->flow_page >= a->flow_pages || fr->flow_rect[2] < 1 || fr->flow_rect[3] < 1 ||
			fr->flow_rect[0] < 0 || fr->flow_rect[1] < 0 || fr->flow_rect[0] + fr->flow_rect[2] > a->flow_size ||
			fr->flow_rect[1] + fr->flow_rect[3] > a->flow_size)
			return 0;
	}
	return 1;
}

/* The folder of `yaml_path`, with its last '/', in `folder`; "" without one. */
static void folder_of(const char* yaml_path, char folder[512]) {
	folder[0]         = '\0';
	const char* slash = strrchr(yaml_path, '/');
	if (slash && (size_t)(slash - yaml_path + 1) < 512) {
		memcpy(folder, yaml_path, (size_t)(slash - yaml_path + 1));
		folder[slash - yaml_path + 1] = '\0';
	}
}

/* The path of map `key`'s file in `maps`, beside the YAML file (in `folder`). Returns 0, after logging why,
 * when it isn't a file name. */
static int map_path(const AeronConfigNode* maps, const char* key, const char* folder, const char* yaml_path,
					char out[512]) {
	const AeronConfigNode* file = node_at(maps, key);
	const char*            name = file ? AeronConfigNode_String(file, NULL) : NULL;
	if (!name || strchr(name, '/') || strchr(name, '\\')) {
		Aeron_LogError(SIXWAY_LOG, "%s: maps needs %s, a file name in the same folder", yaml_path, key);
		return 0;
	}
	snprintf(out, 512, "%s%s", folder, name);
	return 1;
}

/* The rest of sprite flipbook `a` after its frames: its maps' files. Returns 0 after logging why. */
static int read_sprite(const AeronConfigNode* r, AeronSixwayFlipbook* a, const char* yaml_path,
					   char map_paths[MAP_COUNT][512]) {
	const AeronConfigNode* maps = node_at(r, "maps");
	char                   folder[512];
	folder_of(yaml_path, folder);
	map_paths[MAP_FLOW][0] = '\0';
	return map_path(maps, "colour", folder, yaml_path, map_paths[0]) &&
		   (a->flow_pages == 0 || map_path(maps, "flow", folder, yaml_path, map_paths[MAP_FLOW]));
}

AeronSixwayFlipbook* AeronSixwayInternal_Read(AeronVfs* vfs, AeronVfsRoot root, const char* yaml_path,
												 AeronCommandBuffer* cmd, char map_paths[MAP_COUNT][512]) {
	AeronConfigFile* cfg = NULL;
	AeronConfigError err;
	memset(&err, 0, sizeof err);
	if (!yaml_path || !AeronConfigFile_LoadYamlEx(vfs, root, yaml_path, &cfg, &err)) {
		Aeron_LogError(SIXWAY_LOG, "%s: can't read it (%s)", yaml_path ? yaml_path : "(null)", err.message);
		return NULL;
	}
	AeronSixwayFlipbook* a = calloc(1, sizeof *a);
	const AeronConfigNode*  r = AeronConfigFile_Root(cfg);
	if (!a) {
		AeronConfigFile_Destroy(cfg);
		return NULL;
	}
	const AeronConfigNode* pages  = node_at(r, "pages");
	const AeronConfigNode* fpages = node_at(r, "flow_pages");
	const AeronConfigNode* firep  = node_at(r, "fire_pages");
	const AeronConfigNode* frames = node_at(r, "frames");
	const AeronConfigNode* maps   = node_at(r, "maps");
	const AeronConfigNode* kind      = node_at(r, "kind");
	const char*            kind_name = kind ? AeronConfigNode_String(kind, NULL) : "sixway";
	if (!kind_name || (strcmp(kind_name, "sixway") != 0 && strcmp(kind_name, "sprite") != 0)) {
		Aeron_LogError(SIXWAY_LOG, "%s: kind must be sixway or sprite", yaml_path);
		AeronConfigFile_Destroy(cfg);
		free(a);
		return NULL;
	}
	a->sprite = strcmp(kind_name, "sprite") == 0;
	if (a->sprite) {
		/* [width, height] */
		int size[2] = { 0, 0 };
		node_ints(node_at(r, "pixels"), size, 2);
		a->pixels = size[0], a->height = size[1];
		a->brightness = (float)AeronConfigNode_Float(node_at(r, "brightness"), 1.0);
	} else {
		a->pixels = a->height = (int)AeronConfigNode_Int(node_at(r, "pixels"), 0);
	}
	a->picture_m  = (float)AeronConfigNode_Float(node_at(r, "picture_m"), 0.0);
	a->box_m      = (float)AeronConfigNode_Float(node_at(r, "box_m"), 0.0);
	a->duration   = (float)AeronConfigNode_Float(node_at(r, "duration_s"), 0.0);
	a->page_size  = (int)AeronConfigNode_Int(node_at(pages, "size"), 0);
	a->pages      = (int)AeronConfigNode_Int(node_at(pages, "count"), 0);
	a->levels     = (int)AeronConfigNode_Int(node_at(pages, "levels"), 0);
	a->flow_size  = (int)AeronConfigNode_Int(node_at(fpages, "size"), 0);
	a->flow_pages = (int)AeronConfigNode_Int(node_at(fpages, "count"), 0);
	a->flow_range = (float)AeronConfigNode_Float(node_at(fpages, "range"), 0.0);
	a->fire_pages = (int)AeronConfigNode_Int(node_at(firep, "count"), 0);
	a->frames     = frames && AeronConfigNode_Type(frames) == AERON_CONFIG_SEQUENCE ? (int)AeronConfigNode_SequenceCount(frames) : 0;
	/* both kinds: the frames, their pages and their times; a sprite flipbook's flows are optional */
	const int flows_ok = a->flow_size > 0 && a->flow_pages > 0 && a->flow_range > 0.0f;
	int       ok = a->pixels > 0 && a->height > 0 && a->duration > 0.0f && a->page_size > 0 && a->pages > 0 &&
				   a->levels >= 1 && a->frames >= 1 && maps && (flows_ok || (a->sprite && !fpages));
	if (ok && a->sprite)
		ok = a->brightness > 0.0f;
	else if (ok)
		ok = a->picture_m > 0.0f && a->page_size >= a->pixels && a->fire_pages > 0 &&
			 (int)AeronConfigNode_Int(node_at(firep, "size"), 0) == a->page_size &&
			 (int)AeronConfigNode_Int(node_at(firep, "levels"), 0) == a->levels;
	if (!ok && a->sprite)
		Aeron_LogError(
			SIXWAY_LOG,
			"%s: a sprite flipbook needs pixels ([width, height]), duration_s, pages, maps and frames; "
			"flow_pages, when it's there, needs size, count and range; brightness must be above 0",
			yaml_path);
	else if (!ok)
		Aeron_LogError(SIXWAY_LOG,
					   "%s: it needs pixels, picture_m, duration_s, pages, fire_pages (the pages' size and levels), flow_pages, maps "
					   "and frames",
					   yaml_path);
	a->frame = ok ? calloc((size_t)a->frames, sizeof *a->frame) : NULL;
	ok       = ok && a->frame;
	for (int f = 0; ok && f < a->frames; ++f)
		if (!read_frame(AeronConfigNode_SequenceGet(frames, (size_t)f), a, f)) {
			Aeron_LogError(SIXWAY_LOG, "%s: frame %d doesn't fit: its time must come after the frame before's, and its "
									"rectangles inside their pages",
						   yaml_path, f);
			ok = 0;
		}
	if (a->sprite) {
		ok = ok && read_sprite(r, a, yaml_path, map_paths);
		AeronConfigFile_Destroy(cfg);
		if (!ok) {
			AeronSixwayInternal_Free(a);
			return NULL;
		}
		return a;
	}
	/* the light curve: one RGB value per frame */
	const AeronConfigNode* light = node_at(r, "light");
	a->light_peak                = (float)AeronConfigNode_Float(node_at(r, "light_peak_fit_units"), 0.0);
	a->fire_peak                 = fmaxf((float)AeronConfigNode_Float(node_at(r, "fire_peak"), 0.0), 0.0f);
	a->has_light = ok && light && a->light_peak > 0.0f && (int)AeronConfigNode_SequenceCount(light) == a->frames;
	for (int f = 0; a->has_light && f < a->frames; ++f) {
		const AeronConfigNode* v = AeronConfigNode_SequenceGet(light, (size_t)f);
		if (AeronConfigNode_SequenceCount(v) != 3) {
			Aeron_LogWarn(SIXWAY_LOG, "%s: the light's frame %d isn't three numbers; the explosion casts no light", yaml_path, f);
			a->has_light = 0;
			break;
		}
		for (int c = 0; c < 3; ++c)
			a->frame[f].light[c] = (float)AeronConfigNode_Float(AeronConfigNode_SequenceGet(v, (size_t)c), 0.0);
	}
	if (ok && AeronColourTreatment_Read(&a->treatment, node_at(r, "colour_treatment"), yaml_path, SIXWAY_LOG) &&
		!AeronColourTreatment_MakeTables(&a->treatment, &a->treatment_tables)) {
		Aeron_LogError(SIXWAY_LOG, "%s: the colour treatment's tables can't be made", yaml_path);
		ok = 0;
	}
	/* the maps' files and the cells, beside the YAML file */
	if (ok) {
		char folder[512];
		folder_of(yaml_path, folder);
		/* the maps before light, shares and shape */
		if (node_at(maps, "responses_a")) {
			Aeron_LogError(SIXWAY_LOG, "%s: baked in an older format; bake it again with effect_bake sixway", yaml_path);
			ok = 0;
		}
		for (int m = 0; ok && m < MAP_COUNT; ++m)
			ok = map_path(maps, MAP_NAMES[m], folder, yaml_path, map_paths[m]);
		const AeronConfigNode* cells = node_at(maps, "cells");
		const char*            cells_name = cells ? AeronConfigNode_String(cells, NULL) : NULL;
		if (ok && (!cells_name || strchr(cells_name, '/') || strchr(cells_name, '\\'))) {
			Aeron_LogError(SIXWAY_LOG, "%s: maps needs cells, a file name in the same folder", yaml_path);
			ok = 0;
		}
		if (ok)
			ok = load_cells(vfs, root, folder, cells_name, a, cmd);
	}
	AeronConfigFile_Destroy(cfg);
	if (!ok) {
		AeronSixwayInternal_Free(a);
		return NULL;
	}
	return a;
}

void AeronSixwayInternal_Free(AeronSixwayFlipbook* a) {
	if (!a)
		return;
	if (a->cells)
		Aeron_DestroyBuffer(a->cells);
	AeronColourTreatment_FreeTables(&a->treatment_tables);
	free(a->frame);
	free(a);
}

float AeronSixwayFlipbook_FirePeak(const AeronSixwayFlipbook* a) { return a ? a->fire_peak : 0.0f; }

float AeronSixwayFlipbook_Duration(const AeronSixwayFlipbook* a) {
	return a ? a->duration : 0.0f;
}

float AeronSixwayFlipbook_PictureSize(const AeronSixwayFlipbook* a) {
	return a ? a->picture_m : 0.0f;
}

float AeronSixwayFlipbook_BoxSize(const AeronSixwayFlipbook* a) {
	return a ? a->box_m : 0.0f;
}

SixTimes AeronSixwayInternal_Times(const AeronSixwayFlipbook* a) {
	return (SixTimes) { &a->frame[0].time, sizeof a->frame[0], a->frames, a->duration, 0 };
}

/* Frame `i`'s time. */
static float time_of(const SixTimes* t, int i) {
	return *(const float*)((const char*)t->first + (size_t)i * t->stride);
}

/* The frames around `time`: frame *fa, and *s, how far toward the next one (0 at the last frame and without
 * flows). */
static void frames_at(const SixTimes* t, float time, int* fa, float* s) {
	int i = 0;
	while (i + 1 < t->frames && time_of(t, i + 1) <= time)
		++i;
	*fa = i;
	*s  = 0.0f;
	if (!t->hold && i + 1 < t->frames && time > time_of(t, i))
		*s = fminf((time - time_of(t, i)) / (time_of(t, i + 1) - time_of(t, i)), 1.0f);
}

/* The moment at `time`, without a loop. */
static SixMoment moment_at(const SixTimes* t, float time) {
	SixMoment m;
	frames_at(t, time, &m.a, &m.s);
	m.b    = m.a + 1 < t->frames ? m.a + 1 : m.a;
	m.flow = 1;
	if (m.a == m.b)
		m.s = 0.0f;
	return m;
}

int AeronSixwayInternal_Loop(const SixTimes* t, const AeronSixwayFlipbookLoop* loop, float* from, float* to,
							 int* last_frame, int* from_frame) {
	const float end   = fminf(loop->to, t->duration);
	const float start = fmaxf(loop->from, 0.0f);
	if (!(end > start))
		return 0;
	int nearest = 0;
	for (int i = 1; i < t->frames; ++i)
		if (fabsf(time_of(t, i) - start) < fabsf(time_of(t, nearest) - start))
			nearest = i;
	if (!(end > time_of(t, nearest)))
		return 0;
	int last = nearest;
	while (last + 1 < t->frames && time_of(t, last + 1) < end)
		++last;
	*from = time_of(t, nearest), *to = end, *last_frame = last, *from_frame = nearest;
	return 1;
}

float AeronSixwayInternal_Picture(const SixTimes* t, float time, const AeronSixwayFlipbookLoop* loop,
								  SixMoment* now, SixMoment* earlier) {
	*earlier         = (SixMoment) { 0 };
	const float to      = fminf(loop->to, t->duration);
	float       from    = fmaxf(loop->from, 0.0f);
	float       loop_to = to;
	if (!(to > from)) {
		*now = moment_at(t, time);
		return 0.0f;
	}
	/* with a blend, over the loop's last `blend` seconds, the picture fades toward the stretch just before
	 * `from` */
	const float blend = fminf(fminf(loop->blend, from), to - from);
	if (blend > 0.0f) {
		const float length = to - from;
		const float at     = time < to ? time : from + fmodf(time - from, length);
		*now               = moment_at(t, at);
		if (!(at > to - blend))
			return 0.0f;
		*earlier = moment_at(t, at - length);
		return fminf((at - (to - blend)) / blend, 1.0f);
	}
	/* without one, `from` moves to its nearest stored frame f, and from the last stored frame k before `to`
	 * until `to`, frame k cross-fades to frame f; without flows, frame k shows until `to` */
	int k, f;
	if (!AeronSixwayInternal_Loop(t, loop, &from, &loop_to, &k, &f)) {
		*now = moment_at(t, time);
		return 0.0f;
	}
	const float at = time < loop_to ? time : from + fmodf(time - from, loop_to - from);
	if (at < time_of(t, k)) {
		*now = moment_at(t, at);
		return 0.0f;
	}
	/* a loop of one stored frame holds it */
	now->a    = k;
	now->b    = f;
	now->flow = 0;
	now->s =
		k == f || t->hold ? 0.0f : fminf(fmaxf((at - time_of(t, k)) / (loop_to - time_of(t, k)), 0.0f), 1.0f);
	return 0.0f;
}

/* The light of moment `m` in `rgb`, before the asset's scale; returns half its smoke's largest side. */
static float moment_light(const AeronSixwayFlipbook* a, const SixMoment* m, float rgb[3]) {
	for (int c = 0; c < 3; ++c)
		rgb[c] = (1.0f - m->s) * a->frame[m->a].light[c] + m->s * a->frame[m->b].light[c];
	return 0.5f * a->frame[m->s < 0.5f ? m->a : m->b].smoke_m;
}

int AeronSixwayFlipbook_Light(const AeronSixwayFlipbook* a, float time, const AeronSixwayFlipbookLoop* loop,
							float rgb[3], float* radius) {
	if (!a || !a->has_light || !rgb)
		return 0;
	static const AeronSixwayFlipbookLoop none = { 0.0f, 0.0f, 0.0f };
	const SixTimes                       times = AeronSixwayInternal_Times(a);
	SixMoment                          now, earlier;
	const float w = AeronSixwayInternal_Picture(&times, time, loop ? loop : &none, &now, &earlier);
	float                              lit[3], lit_earlier[3] = { 0.0f, 0.0f, 0.0f };
	float                              half = moment_light(a, &now, lit);
	if (w > 0.0f) {
		const float half_earlier = moment_light(a, &earlier, lit_earlier);
		half                     = w < 0.5f ? half : half_earlier;
	}
	/* the fire's radiance in the units the sprite is drawn in: times the colour treatment's exposure */
	const float scale = a->light_peak * AeronColourTreatment_Exposure(&a->treatment);
	for (int c = 0; c < 3; ++c)
		rgb[c] = ((1.0f - w) * lit[c] + w * lit_earlier[c]) * scale;
	if (radius)
		*radius = half;
	return 1;
}
