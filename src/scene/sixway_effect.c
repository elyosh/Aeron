/*
 * Six-way effects (aeron/scene/sixway_effect.h): explosions drawn as lit
 * sprites from a six-way flipbook.
 *
 * Loading: the YAML file gives the pictures' size, the frames (their time,
 * their crop's page and rectangle, where the crop is in the picture, and the
 * same for their fire, where it shows, and for their flow to the next frame),
 * the light the explosion casts and the colour treatment. The six texture
 * arrays and the cells are uploaded whole.
 *
 * Each view: Prepare picks the view's sprites, at most MAX_SPRITES, the
 * largest on screen, and each one's two frames; AeronSceneSixwayFx_Draw
 * makes one light list for each group of sprites, fills each lit sprite's
 * light grid from its group's list in a compute pass
 * (scene_sixway_light.comp), then
 * draws them after the depth prepass into an image and the explosion layer,
 * each sprite as the cells of frame A's step (NAME_cells.bin) where either
 * frame has something,
 * both of the viewport's size (scene_sixway.vert/.frag), and Composite
 * blends the image over the scene (scene_volume_composite.frag). The sprites
 * with corners on the previous frame stamp their motion in the prepass
 * (scene_sixway_vel.vert/.frag).
 */

#include "internal.h"

#include "colour_treatment.h"
#include "light_list.h"

#include "aeron/config_file.h"
#include "aeron/log.h"
#include "aeron/scene/image_cache.h"
#include "aeron/scene/ktx2_reader.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIX_LOG "aeron.sixway"
/* the sprites a view draws, and the frame's list of sprites for every view */
#define MAX_SPRITES AERON_SCENE_MAX_SIXWAY_EFFECTS
#define MAX_LISTED (AERON_SCENE_MAX_SIXWAY_EFFECTS * AERON_MAX_VIEWS)
/* A light this close to the sprite's centre, as a share of its half width, is its own explosion's: the fire's
 * glow already lights the smoke, as for the volume effects. */
#define OWN_LIGHT_FRACTION 1e-3f
/* a texture array's file, at most */
#define MAX_MAP_BYTES ((size_t)512 << 20)

enum { MAP_RESPONSES_A, MAP_RESPONSES_B, MAP_FIRE, MAP_COLOUR, MAP_DEPTH, MAP_FLOW, MAP_COUNT };

static const char* const MAP_NAMES[MAP_COUNT] = { "responses_a", "responses_b", "fire", "colour", "depth", "flow" };

typedef struct SixFrame {
	float time, smoke_m;
	/* the crop: its page (-1 without smoke), its rectangle there (x, y, width, height), where it starts in the
	 * picture; its flow to the next frame, the same at a quarter of the size (page -1: none) */
	int page, rect[4], at[2];
	int flow_page, flow_rect[4], flow_at[2];
	/* the fire's own crop, where it shows (page -1: none) */
	int fire_page, fire_rect[4], fire_at[2];
	/* the cells its step to the next frame draws: its first rectangle in the asset's cells and how many */
	uint32_t cell_first, cell_count;
	float light[3];
} SixFrame;

struct AeronSixwayEffectAsset {
	int                  frames, pixels, page_size, pages, levels, flow_size, flow_pages, fire_pages;
	/* the cells' rectangles (NAME_cells.bin), for the vertex shader, and a cell's width in pixels */
	AeronBuffer*         cells;
	int                  cell_size;
	float                picture_m, box_m, duration, flow_range;
	SixFrame*            frame;
	AeronTexture*        maps[MAP_COUNT];
	int                  has_light;
	float                light_peak;
	AeronColourTreatment       treatment;
	AeronColourTreatmentTables treatment_tables;
};

/* ---- the GPU blocks (the shaders' cbuffers) ---- */

typedef struct SixwayVS {
	float view_proj[16];
	float corners[4][4];
	/* x the frame step's first rectangle in the cells, y a cell's share of the picture's width */
	float cells[4];
	float axis_right[4], axis_up[4], axis_toward[4];
	float environment_basis[3][4];
	float ambient[4];
} SixwayVS;

typedef struct SixwaySpriteFS {
	float            frame_a[4], frame_a_box[4], frame_b[4], frame_b_box[4], flow[4], flow_box[4], timing[4], scales[4];
	float            axis_right[4], axis_up[4], axis_toward[4];
	float            sun[6][4];
	float            lights[4], camera[4], forward[4], viewport[4];
	float            treatment_weights[4], treatment_range[4], treatment_on[4];
	float            fire_a[4], fire_a_box[4], fire_b[4], fire_b_box[4];
	float            grid_centre[4], light_grid[4];
	AeronSceneFogGPU fog;
} SixwaySpriteFS;

/* scene_sixway_light.comp's job: a sprite's light grid and its light list (light_list.h) */
typedef struct SixwayLightJob {
	float                 centre[4], right[4], up[4], toward[4];
	float                 counts[4];
	uint32_t              indices[AERON_SCENE_LIGHT_LIST_MAX];
	AeronSceneFarLightGPU far[AERON_SCENE_LIGHT_LIST_FAR_MAX];
	float                 slot[4];
} SixwayLightJob;

/* The light grids (scene_sixway_light.hlsli): GRID cells along each axis of a sprite, GRID_TEXELS texels per cell,
 * one grid per sprite along z. */
#define GRID 16
#define GRID_TEXELS 5

typedef struct SixwayVelVS {
	float view_proj[16], unjittered_view_proj[16], prev_view_proj[16];
	float params[4];
	float corners[4][4], prev_corners[4][4];
} SixwayVelVS;


/* scene_volume_composite.frag's block */
typedef struct SixwayCompositeUniforms {
	float uv_scale[4];
} SixwayCompositeUniforms;

/* A sprite of the frame, and for the view being rendered its frames and axes. */
typedef struct SixDraw {
	AeronSceneSixwayEffectDesc desc;
	float                      prev_corners[4][3];
	int                        has_prev;
	/* this view: drawn, and its frames A and B, how far between them, its axes, centre and half width */
	int   shown, a, b;
	float s;
	float right[3], up[3], toward[3], centre[3], half_width;
	/* its light grid's first texel along z, or -1 without one */
	int grid;
	/* its rectangle on screen, in the viewport's pixels, and its whole area there */
	int   rect[4];
	float area;
} SixDraw;

typedef struct AeronSceneSixwayFx {
	SixDraw list[MAX_LISTED];
	int     count;
	/* GPU objects, made at the first frame with sprites; `failed` turns the sprites off for good */
	int                    tried, failed;
	AeronShader *          vs, *fs, *vel_vs, *vel_fs, *quad_vs, *composite_fs;
	AeronGraphicsPipeline *pipe, *vel_pipe, *temporal_vel_pipe, *composite_pipe;
	/* the light grids: their pass, the texture and the jobs */
	AeronComputePipeline* light_pipe;
	AeronTexture*         grids;
	AeronBuffer*          jobs;
	SixwayLightJob        job_list[MAX_SPRITES];
	int                   job_count;
	/* the light list of each group of the view's sprites, kept by its first sprite */
	SixwayLightJob         group_list[MAX_SPRITES];
	int                    group_lit[MAX_SPRITES];
	AeronTextureFormat     composite_format;
	AeronSampleCount       composite_samples;
	AeronSampler *         linear, *point;
	AeronRenderTarget *    color_rt, *layer_rt;
	int                    w, h;
	/* this view's blocks of each sprite, in the order drawn, the same in every pass */
	SixwayVS       sprite_vs[MAX_SPRITES];
	SixwaySpriteFS sprite_fs[MAX_SPRITES];
	/* the view being rendered: sprites to draw, drawn into color_rt and layer_rt, and the composite's scissor */
	int        shown, drawn;
	AeronRectI rect;
} AeronSceneSixwayFx;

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

/* Map m's texture array, `file` beside the YAML file (`folder`, with its '/'), checked against what the YAML file
 * says, and uploaded with `cmd`. */
static AeronTexture* load_map(AeronVfs* vfs, AeronVfsRoot root, const char* folder, const char* file, int m,
							  const AeronSixwayEffectAsset* a, AeronCommandBuffer* cmd) {
	char path[512];
	snprintf(path, sizeof path, "%s%s", folder, file);
	uint8_t* bytes = NULL;
	size_t   size  = 0;
	if (!AeronVfs_ReadAll(vfs, root, path, MAX_MAP_BYTES, &bytes, &size)) {
		Aeron_LogError(SIX_LOG, "%s: can't read it", path);
		return NULL;
	}
	Ktx2* ktx = ktx2_open_mem(bytes, size, path);
	if (!ktx) {
		Aeron_LogError(SIX_LOG, "%s: not a KTX2 file this renderer reads", path);
		free(bytes);
		return NULL;
	}
	const AeronTextureFormat f       = ktx2_format(ktx);
	const int                is_flow = m == MAP_FLOW;
	const int                side   = is_flow ? a->flow_size : a->page_size;
	const int                layers = is_flow ? a->flow_pages : m == MAP_FIRE ? a->fire_pages : a->pages;
	const int                levels = is_flow ? 1 : a->levels;
	const int format_ok = m == MAP_COLOUR ? f == AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM
					   : (m == MAP_DEPTH || is_flow) ? f == AERON_TEXTURE_FORMAT_BC5_RG_UNORM
													  : hdr_format(f);
	AeronTexture* tex = NULL;
	if (!format_ok || ktx2_face_count(ktx) != 1 || ktx2_width(ktx) != side || ktx2_height(ktx) != side ||
		ktx2_layer_count(ktx) != layers || ktx2_level_count(ktx) != levels)
		Aeron_LogError(SIX_LOG, "%s: expected %d pages of %d x %d pixels with %d levels in %s", path, layers, side, side,
					   levels, m == MAP_COLOUR ? "BC7" : (m == MAP_DEPTH || is_flow) ? "BC5" : "BC6H");
	else if (!Aeron_TextureFormatSupported(f, AERON_TEXTURE_USAGE_SAMPLED))
		Aeron_LogError(SIX_LOG, "%s: this device can't sample its format", path);
	else
		tex = Aeron_ImageUploadKtx2Array(cmd, ktx, path);
	ktx2_close(ktx);
	free(bytes);
	return tex;
}

/* The cells (`file` beside the YAML file): "SIXCELL1", then little-endian uint32 values: the version (1), a cell's
 * size in pixels, the cells across the picture, the frames, the rectangles; per frame its first rectangle and how
 * many; then the rectangles, four bytes each: x0, y0, x1, y1 in cells, the ends excluded. The rectangles go to a
 * storage buffer, uploaded with `cmd`, which the vertex shader reads. */
static int load_cells(AeronVfs* vfs, AeronVfsRoot root, const char* folder, const char* file, AeronSixwayEffectAsset* a,
					  AeronCommandBuffer* cmd) {
	char path[512];
	snprintf(path, sizeof path, "%s%s", folder, file);
	uint8_t* bytes = NULL;
	size_t   size  = 0;
	if (!AeronVfs_ReadAll(vfs, root, path, MAX_MAP_BYTES, &bytes, &size)) {
		Aeron_LogError(SIX_LOG, "%s: can't read it", path);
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
	if (!ok) {
		Aeron_LogError(SIX_LOG, "%s: not cells for these %d frames of %d pixels", path, a->frames, a->pixels);
		free(bytes);
		return 0;
	}
	a->cell_size = (int)head[1];
	a->cells     = Aeron_CreateBuffer(&(AeronBufferDesc) {
		.size = head[4] * 4, .usage = AERON_BUFFER_USAGE_STORAGE, .debug_name = "six-way cells" });
	ok = a->cells && Aeron_UploadBufferDataCmd(cmd, a->cells, 0, bytes + rects, head[4] * 4);
	free(bytes);
	if (!ok)
		Aeron_LogError(SIX_LOG, "%s: the cells can't be uploaded", path);
	return ok;
}

/* Frame f of the YAML file's `frames`; 0 when it doesn't fit the pages. */
static int read_frame(const AeronConfigNode* n, AeronSixwayEffectAsset* a, int f) {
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

AeronSixwayEffectAsset* AeronSixwayEffect_Load(AeronVfs* vfs, AeronVfsRoot root, const char* yaml_path) {
	AeronConfigFile* cfg = NULL;
	AeronConfigError err;
	memset(&err, 0, sizeof err);
	if (!yaml_path || !AeronConfigFile_LoadYamlEx(vfs, root, yaml_path, &cfg, &err)) {
		Aeron_LogError(SIX_LOG, "%s: can't read it (%s)", yaml_path ? yaml_path : "(null)", err.message);
		return NULL;
	}
	AeronSixwayEffectAsset* a = calloc(1, sizeof *a);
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
	a->pixels     = (int)AeronConfigNode_Int(node_at(r, "pixels"), 0);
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
	int ok = a->pixels > 0 && a->picture_m > 0.0f && a->duration > 0.0f && a->page_size >= a->pixels && a->pages > 0 &&
			 a->levels >= 1 && a->flow_size > 0 && a->flow_pages > 0 && a->flow_range > 0.0f && a->frames >= 1 && maps &&
			 a->fire_pages > 0 && (int)AeronConfigNode_Int(node_at(firep, "size"), 0) == a->page_size &&
			 (int)AeronConfigNode_Int(node_at(firep, "levels"), 0) == a->levels;
	if (!ok)
		Aeron_LogError(SIX_LOG,
					   "%s: it needs pixels, picture_m, duration_s, pages, fire_pages (the pages' size and levels), flow_pages, maps "
					   "and frames",
					   yaml_path);
	a->frame = ok ? calloc((size_t)a->frames, sizeof *a->frame) : NULL;
	ok       = ok && a->frame;
	for (int f = 0; ok && f < a->frames; ++f)
		if (!read_frame(AeronConfigNode_SequenceGet(frames, (size_t)f), a, f)) {
			Aeron_LogError(SIX_LOG, "%s: frame %d doesn't fit: its time must come after the frame before's, and its "
									"rectangles inside their pages",
						   yaml_path, f);
			ok = 0;
		}
	/* the light curve: one RGB value per frame */
	const AeronConfigNode* light = node_at(r, "light");
	a->light_peak                = (float)AeronConfigNode_Float(node_at(r, "light_peak_fit_units"), 0.0);
	a->has_light = ok && light && a->light_peak > 0.0f && (int)AeronConfigNode_SequenceCount(light) == a->frames;
	for (int f = 0; a->has_light && f < a->frames; ++f) {
		const AeronConfigNode* v = AeronConfigNode_SequenceGet(light, (size_t)f);
		if (AeronConfigNode_SequenceCount(v) != 3) {
			Aeron_LogWarn(SIX_LOG, "%s: the light's frame %d isn't three numbers; the explosion casts no light", yaml_path, f);
			a->has_light = 0;
			break;
		}
		for (int c = 0; c < 3; ++c)
			a->frame[f].light[c] = (float)AeronConfigNode_Float(AeronConfigNode_SequenceGet(v, (size_t)c), 0.0);
	}
	if (ok && AeronColourTreatment_Read(&a->treatment, node_at(r, "colour_treatment"), yaml_path, SIX_LOG) &&
		!AeronColourTreatment_MakeTables(&a->treatment, &a->treatment_tables)) {
		Aeron_LogError(SIX_LOG, "%s: the colour treatment's tables can't be made", yaml_path);
		ok = 0;
	}
	/* the texture arrays, beside the YAML file */
	if (ok) {
		char        folder[512] = "";
		const char* slash       = strrchr(yaml_path, '/');
		if (slash && (size_t)(slash - yaml_path + 1) < sizeof folder) {
			memcpy(folder, yaml_path, (size_t)(slash - yaml_path + 1));
			folder[slash - yaml_path + 1] = '\0';
		}
		AeronCommandBuffer* cmd = Aeron_AcquireCommandBuffer();
		ok                      = cmd != NULL;
		for (int m = 0; ok && m < MAP_COUNT; ++m) {
			const AeronConfigNode* file = node_at(maps, MAP_NAMES[m]);
			const char*            name = file ? AeronConfigNode_String(file, NULL) : NULL;
			if (!name || strchr(name, '/') || strchr(name, '\\')) {
				Aeron_LogError(SIX_LOG, "%s: maps needs %s, a file name in the same folder", yaml_path, MAP_NAMES[m]);
				ok = 0;
				break;
			}
			a->maps[m] = load_map(vfs, root, folder, name, m, a, cmd);
			ok         = a->maps[m] != NULL;
		}
		const AeronConfigNode* cells = node_at(maps, "cells");
		const char*            cells_name = cells ? AeronConfigNode_String(cells, NULL) : NULL;
		if (ok && (!cells_name || strchr(cells_name, '/') || strchr(cells_name, '\\'))) {
			Aeron_LogError(SIX_LOG, "%s: maps needs cells, a file name in the same folder", yaml_path);
			ok = 0;
		}
		if (ok)
			ok = load_cells(vfs, root, folder, cells_name, a, cmd);
		if (cmd && ok)
			ok = Aeron_SubmitCommandBuffer(cmd);
		else if (cmd)
			Aeron_CancelCommandBuffer(cmd);
	}
	AeronConfigFile_Destroy(cfg);
	if (!ok) {
		AeronSixwayEffect_Release(a);
		return NULL;
	}
	return a;
}

void AeronSixwayEffect_Release(AeronSixwayEffectAsset* a) {
	if (!a)
		return;
	for (int m = 0; m < MAP_COUNT; ++m)
		if (a->maps[m])
			Aeron_DestroyTexture(a->maps[m]);
	if (a->cells)
		Aeron_DestroyBuffer(a->cells);
	AeronColourTreatment_FreeTables(&a->treatment_tables);
	free(a->frame);
	free(a);
}

float AeronSixwayEffect_Duration(const AeronSixwayEffectAsset* a) {
	return a ? a->duration : 0.0f;
}

float AeronSixwayEffect_PictureSize(const AeronSixwayEffectAsset* a) {
	return a ? a->picture_m : 0.0f;
}

float AeronSixwayEffect_BoxSize(const AeronSixwayEffectAsset* a) {
	return a ? a->box_m : 0.0f;
}

/* The frames around `time`: frame *fa, and *fb how far toward the next one (0 at the last). */
static void frames_at(const AeronSixwayEffectAsset* a, float time, int* fa, float* s) {
	int i = 0;
	while (i + 1 < a->frames && a->frame[i + 1].time <= time)
		++i;
	*fa = i;
	*s  = 0.0f;
	if (i + 1 < a->frames && time > a->frame[i].time)
		*s = fminf((time - a->frame[i].time) / (a->frame[i + 1].time - a->frame[i].time), 1.0f);
}

int AeronSixwayEffect_Light(const AeronSixwayEffectAsset* a, float time, float rgb[3], float* radius) {
	if (!a || !a->has_light || !rgb)
		return 0;
	int   f;
	float s;
	frames_at(a, time, &f, &s);
	const int   g     = f + 1 < a->frames ? f + 1 : f;
	/* the fire's radiance in the units the sprite is drawn in: times the colour treatment's exposure */
	const float scale = a->light_peak * AeronColourTreatment_Exposure(&a->treatment);
	for (int c = 0; c < 3; ++c)
		rgb[c] = ((1.0f - s) * a->frame[f].light[c] + s * a->frame[g].light[c]) * scale;
	if (radius)
		*radius = 0.5f * a->frame[s < 0.5f ? f : g].smoke_m;
	return 1;
}

/* ---- the frame's list ---- */

static AeronSceneSixwayFx* six_of(AeronScene3D* s) {
	if (!s->sixway_fx)
		s->sixway_fx = calloc(1, sizeof *s->sixway_fx);
	return s->sixway_fx;
}

void AeronSceneSixwayFx_Begin(AeronScene3D* s) {
	if (s->sixway_fx)
		s->sixway_fx->count = 0;
}

int AeronScene_AddSixwayEffect(AeronScene3D* s, const AeronSceneSixwayEffectDesc* desc) {
	AeronSceneSixwayFx* fx = s ? six_of(s) : NULL;
	if (!fx || !desc || !desc->asset || !isfinite(desc->time) || fx->count >= MAX_LISTED)
		return 0;
	for (int c = 0; c < 4; ++c)
		for (int t = 0; t < 3; ++t)
			if (!isfinite(desc->corners[c][t]))
				return 0;
	SixDraw* d = &fx->list[fx->count++];
	memset(d, 0, sizeof *d);
	d->desc = *desc;
	d->has_prev = desc->prev_corners != NULL;
	memcpy(d->prev_corners, desc->prev_corners ? desc->prev_corners : desc->corners, sizeof d->prev_corners);
	d->desc.prev_corners = NULL;
	return 1;
}

/* ---- GPU objects ---- */

/* the nearest first: each sprite goes under what is drawn (premultiplied colour and opacity) */
static const AeronBlendStateDesc UNDER = { .enabled   = 1,
										   .src_color = AERON_BLEND_ONE_MINUS_DST_ALPHA,
										   .dst_color = AERON_BLEND_ONE,
										   .color_op  = AERON_BLEND_OP_ADD,
										   .src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
										   .dst_alpha = AERON_BLEND_ONE,
										   .alpha_op  = AERON_BLEND_OP_ADD };

/* The prepass's velocity pipeline: `targets` 2 (normal, velocity) or 3 (and the temporal depth), as the billboards'. */
static AeronGraphicsPipeline* velocity_pipeline(AeronSceneSixwayFx* fx, int targets) {
	AeronColorTargetStateDesc cts[3]     = { 0 };
	cts[0].format                        = AERON_TEXTURE_FORMAT_R16G16_SNORM;
	cts[0].blend.color_write_mask_enable = 1;
	cts[0].blend.color_write_mask        = 0x0;
	cts[1].format                        = AERON_TEXTURE_FORMAT_R16G16_FLOAT;
	cts[2].format                        = AERON_TEXTURE_FORMAT_R32_FLOAT;
	cts[2].blend.color_write_mask_enable = 1;
	cts[2].blend.color_write_mask        = 0x0;
	return Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader      = fx->vel_vs,
		.fragment_shader    = fx->vel_fs,
		.primitive_type     = AERON_PRIMITIVE_TRIANGLES,
		.cull_mode          = AERON_CULL_NONE,
		.depth_format       = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.depth              = { .depth_test = 1, .depth_write = 0, .compare = AERON_COMPARE_GREATER_EQUAL },
		.color_target_count = (uint32_t)targets,
		.color_targets      = cts,
		.sample_count       = AERON_SAMPLE_COUNT_1,
	});
}

static int fx_create(AeronSceneSixwayFx* fx) {
	if (fx->tried)
		return !fx->failed;
	fx->tried = 1;
	/* the environment; the sprite's block; the asset's cells */
	fx->vs    = AeronSceneInternal_CompileShader("scene_sixway.vert", AERON_SHADER_STAGE_VERTEX, 1, 1, 1);
	/* the six maps, the scene's depth, the colour treatment's two tables and the light grids; the sprite's block; the
	 * fog volume */
	fx->fs = AeronSceneInternal_CompileFogShader("scene_sixway.frag", AERON_SHADER_STAGE_FRAGMENT, 10, 1, 0, 1);
	fx->light_pipe = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
		.name                            = "scene_sixway_light.comp",
		.readonly_storage_buffer_count   = 2,
		.readwrite_storage_texture_count = 1,
		.uniform_buffer_count            = 1,
		.thread_count_x                  = 4,
		.thread_count_y                  = 4,
		.thread_count_z                  = 4,
	});
	fx->grids = Aeron_CreateTexture(&(AeronTextureDesc) {
		.width      = GRID * GRID_TEXELS,
		.height     = GRID,
		.depth      = GRID * MAX_SPRITES,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE,
		.debug_name = "six-way light grids",
	});
	fx->jobs = Aeron_CreateBuffer(&(AeronBufferDesc) { .size       = sizeof fx->job_list,
													   .usage      = AERON_BUFFER_USAGE_STORAGE | AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ,
													   .debug_name = "six-way light jobs" });
	fx->vel_vs       = AeronSceneInternal_CompileShader("scene_sixway_vel.vert", AERON_SHADER_STAGE_VERTEX, 0, 1, 0);
	fx->vel_fs       = AeronSceneInternal_CompileShader("scene_sixway_vel.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	fx->quad_vs      = AeronSceneInternal_CompileShader("scene_fullscreen_quad.vert", AERON_SHADER_STAGE_VERTEX, 0, 0, 0);
	fx->composite_fs = AeronSceneInternal_CompileShader("scene_volume_composite.frag", AERON_SHADER_STAGE_FRAGMENT, 1, 1, 0);
	fx->linear       = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
																 .mag_filter = AERON_FILTER_LINEAR,
																 .mip_filter = AERON_FILTER_LINEAR,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .max_lod    = 1000.0f });
	fx->point        = Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_NEAREST,
																 .mag_filter = AERON_FILTER_NEAREST,
																 .mip_filter = AERON_FILTER_NEAREST,
																 .address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
																 .address_w  = AERON_ADDRESS_CLAMP_TO_EDGE });
	if (fx->vs && fx->fs) {
		/* the image "under"; the layer: the nearest start and the farthest end with MAX, the opacity "under" */
		const AeronColorTargetStateDesc targets[2] = {
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT, UNDER },
			{ AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
			  { .enabled   = 1,
				.src_color = AERON_BLEND_ONE,
				.dst_color = AERON_BLEND_ONE,
				.color_op  = AERON_BLEND_OP_MAX,
				.src_alpha = AERON_BLEND_ONE_MINUS_DST_ALPHA,
				.dst_alpha = AERON_BLEND_ONE,
				.alpha_op  = AERON_BLEND_OP_ADD } },
		};
		fx->pipe = Aeron_CreateGraphicsPipeline(&(AeronGraphicsPipelineDesc) {
			.vertex_shader      = fx->vs,
			.fragment_shader    = fx->fs,
			.primitive_type     = AERON_PRIMITIVE_TRIANGLES,
			.cull_mode          = AERON_CULL_NONE,
			.color_target_count = 2,
			.color_targets      = targets,
			.sample_count       = AERON_SAMPLE_COUNT_1,
		});
	}
	if (fx->vel_vs && fx->vel_fs) {
		fx->vel_pipe          = velocity_pipeline(fx, 2);
		fx->temporal_vel_pipe = velocity_pipeline(fx, 3);
	}
	fx->failed = !fx->pipe || !fx->light_pipe || !fx->grids || !fx->jobs || !fx->quad_vs || !fx->composite_fs || !fx->linear || !fx->point;
	if (fx->failed)
		Aeron_LogError(SIX_LOG, "the six-way sprites' shaders can't be made; they are off");
	return !fx->failed;
}

/* The image and the layer, of the viewport's size. */
static int fx_targets(AeronSceneSixwayFx* fx, int w, int h) {
	if (fx->color_rt && fx->layer_rt && fx->w == w && fx->h == h)
		return 1;
	AeronRenderTarget* old[] = { fx->color_rt, fx->layer_rt };
	for (size_t i = 0; i < sizeof old / sizeof old[0]; ++i)
		if (old[i])
			Aeron_DestroyRenderTarget(old[i]);
	fx->color_rt = AeronSceneInternal_CreateColorRt(AERON_TEXTURE_FORMAT_RGBA16_FLOAT, w, h, "six-way sprites");
	/* read as a storage texture by what is drawn after the explosions, as the volume effects' layer */
	fx->layer_rt = Aeron_CreateRenderTarget(&(AeronRenderTargetDesc) {
		.width      = w,
		.height     = h,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_GRAPHICS_STORAGE_READ | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_READ,
		.debug_name = "six-way explosion layer",
	});
	fx->w = w, fx->h = h;
	return fx->color_rt && fx->layer_rt;
}

/* The composite's pipeline, for the forward pass's format and samples. */
static int fx_composite_pipeline(const AeronScene3D* s, AeronSceneSixwayFx* fx) {
	if (fx->composite_pipe && fx->composite_format == s->color_format && fx->composite_samples == s->sample_count)
		return 1;
	if (fx->composite_pipe)
		Aeron_DestroyGraphicsPipeline(fx->composite_pipe);
	/* premultiplied "over"; the target's alpha is kept */
	const AeronBlendStateDesc blend = { .enabled   = 1,
										.src_color = AERON_BLEND_ONE,
										.dst_color = AERON_BLEND_ONE_MINUS_SRC_ALPHA,
										.color_op  = AERON_BLEND_OP_ADD,
										.src_alpha = AERON_BLEND_ZERO,
										.dst_alpha = AERON_BLEND_ONE,
										.alpha_op  = AERON_BLEND_OP_ADD };
	fx->composite_pipe = AeronSceneInternal_CreateFullscreenPipeline(&(AeronGraphicsPipelineDesc) {
		.vertex_shader   = fx->quad_vs,
		.fragment_shader = fx->composite_fs,
		.color_format    = s->color_format,
		.depth_format    = AERON_TEXTURE_FORMAT_D32_FLOAT,
		.blend           = blend,
		.sample_count    = s->sample_count,
	});
	fx->composite_format  = s->color_format;
	fx->composite_samples = s->sample_count;
	if (!fx->composite_pipe)
		Aeron_LogError(SIX_LOG, "the six-way sprites' composite pipeline can't be made");
	return fx->composite_pipe != NULL;
}

void AeronSceneSixwayFx_Release(AeronScene3D* s) {
	AeronSceneSixwayFx* fx = s ? s->sixway_fx : NULL;
	if (!fx)
		return;
	AeronGraphicsPipeline* pipes[] = { fx->pipe, fx->vel_pipe, fx->temporal_vel_pipe, fx->composite_pipe };
	for (size_t i = 0; i < sizeof pipes / sizeof pipes[0]; ++i)
		if (pipes[i])
			Aeron_DestroyGraphicsPipeline(pipes[i]);
	AeronShader* shaders[] = { fx->vs, fx->fs, fx->vel_vs, fx->vel_fs, fx->quad_vs, fx->composite_fs };
	for (size_t i = 0; i < sizeof shaders / sizeof shaders[0]; ++i)
		if (shaders[i])
			Aeron_DestroyShader(shaders[i]);
	if (fx->light_pipe)
		Aeron_DestroyComputePipeline(fx->light_pipe);
	if (fx->grids)
		Aeron_DestroyTexture(fx->grids);
	if (fx->jobs)
		Aeron_DestroyBuffer(fx->jobs);
	if (fx->linear)
		Aeron_DestroySampler(fx->linear);
	if (fx->point)
		Aeron_DestroySampler(fx->point);
	AeronRenderTarget* rts[] = { fx->color_rt, fx->layer_rt };
	for (size_t i = 0; i < sizeof rts / sizeof rts[0]; ++i)
		if (rts[i])
			Aeron_DestroyRenderTarget(rts[i]);
	free(fx);
	s->sixway_fx = NULL;
}

/* ---- each view ---- */

static float dot3(const float a[3], const float b[3]) {
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static float normalize3(float v[3]) {
	const float n = sqrtf(dot3(v, v));
	if (n > 0.0f)
		v[0] /= n, v[1] /= n, v[2] /= n;
	return n;
}

/* A sprite of the view and its area on screen, to keep the largest. */
typedef struct SixRank {
	float area;
	int   index;
} SixRank;

static int rank_larger_first(const void* x, const void* y) {
	const SixRank *a = x, *b = y;
	if (a->area != b->area)
		return a->area > b->area ? -1 : 1;
	return a->index - b->index;
}

int AeronSceneSixwayFx_Prepare(AeronScene3D* s) {
	AeronSceneSixwayFx* fx = s->sixway_fx;
	if (!fx)
		return 1;
	fx->shown = 0, fx->drawn = 0;
	if (fx->count == 0 || !fx_create(fx))
		return 1;
	const AeronSceneCamera* cam = &s->camera;
	const float*            m   = s->jittered_view_proj;
	SixRank                 rank[MAX_LISTED];
	int                     ranked = 0;
	for (int i = 0; i < fx->count; ++i) {
		SixDraw*                      d = &fx->list[i];
		const AeronSixwayEffectAsset* a = d->desc.asset;
		d->shown                        = 0;
		if (d->desc.view_mask && !((d->desc.view_mask >> s->current_view) & 1u))
			continue;
		frames_at(a, d->desc.time, &d->a, &d->s);
		d->b = d->a + 1 < a->frames ? d->a + 1 : d->a;
		if (d->a == d->b)
			d->s = 0.0f;
		if (a->frame[d->a].page < 0 && (d->s <= 0.0f || a->frame[d->b].page < 0))
			continue;
		/* the axes, from the corners: top left, top right, bottom right, bottom left */
		const float(*c)[3] = d->desc.corners;
		for (int t = 0; t < 3; ++t) {
			d->right[t] = c[1][t] - c[0][t];
			d->up[t]    = c[0][t] - c[3][t];
		}
		d->half_width = 0.5f * normalize3(d->right);
		normalize3(d->up);
		d->toward[0] = d->right[1] * d->up[2] - d->right[2] * d->up[1];
		d->toward[1] = d->right[2] * d->up[0] - d->right[0] * d->up[2];
		d->toward[2] = d->right[0] * d->up[1] - d->right[1] * d->up[0];
		if (!(normalize3(d->toward) > 0.0f) || !(d->half_width > 0.0f))
			continue;
		for (int t = 0; t < 3; ++t)
			d->centre[t] = 0.25f * (c[0][t] + c[1][t] + c[2][t] + c[3][t]);
		const float to_cam[3] = { cam->pos[0] - d->centre[0], cam->pos[1] - d->centre[1],
								  cam->pos[2] - d->centre[2] };
		if (dot3(d->toward, to_cam) < 0.0f)
			d->toward[0] = -d->toward[0], d->toward[1] = -d->toward[1], d->toward[2] = -d->toward[2];
		/* its rectangle on screen; the whole viewport when a corner is near or behind the camera */
		int lo[2] = { cam->viewport.width, cam->viewport.height }, hi[2] = { 0, 0 }, whole = 0, seen = 1;
		float nlo[2] = { 1e30f, 1e30f }, nhi[2] = { -1e30f, -1e30f };
		for (int k = 0; k < 4 && !whole; ++k) {
			const float* p = c[k];
			const float  x = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
			const float  y = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
			const float  w = m[12] * p[0] + m[13] * p[1] + m[14] * p[2] + m[15];
			if (w <= cam->near_z * 0.5f) {
				whole = 1;
				break;
			}
			nlo[0] = fminf(nlo[0], x / w), nhi[0] = fmaxf(nhi[0], x / w);
			nlo[1] = fminf(nlo[1], y / w), nhi[1] = fmaxf(nhi[1], y / w);
		}
		if (whole) {
			lo[0] = lo[1] = 0, hi[0] = cam->viewport.width, hi[1] = cam->viewport.height;
		} else {
			seen = nhi[0] > -1.0f && nlo[0] < 1.0f && nhi[1] > -1.0f && nlo[1] < 1.0f;
			lo[0] = (int)floorf((nlo[0] * 0.5f + 0.5f) * (float)cam->viewport.width) - 1;
			hi[0] = (int)ceilf((nhi[0] * 0.5f + 0.5f) * (float)cam->viewport.width) + 1;
			lo[1] = (int)floorf((0.5f - nhi[1] * 0.5f) * (float)cam->viewport.height) - 1;
			hi[1] = (int)ceilf((0.5f - nlo[1] * 0.5f) * (float)cam->viewport.height) + 1;
		}
		if (!seen)
			continue;
		/* its whole size on screen, to keep the largest; one around the camera is the largest */
		d->area    = whole ? 1e30f : (float)(hi[0] - lo[0]) * (float)(hi[1] - lo[1]);
		d->rect[0] = lo[0] < 0 ? 0 : lo[0], d->rect[1] = lo[1] < 0 ? 0 : lo[1];
		d->rect[2] = hi[0] > cam->viewport.width ? cam->viewport.width : hi[0];
		d->rect[3] = hi[1] > cam->viewport.height ? cam->viewport.height : hi[1];
		d->shown = 1;
		rank[ranked++] = (SixRank) { d->area, i };
	}
	/* past MAX_SPRITES, the view drops the smallest on screen */
	if (ranked > MAX_SPRITES) {
		qsort(rank, (size_t)ranked, sizeof rank[0], rank_larger_first);
		for (int k = MAX_SPRITES; k < ranked; ++k)
			fx->list[rank[k].index].shown = 0;
		ranked = MAX_SPRITES;
	}
	int x0 = cam->viewport.width, y0 = cam->viewport.height, x1 = 0, y1 = 0;
	for (int k = 0; k < ranked; ++k) {
		const SixDraw* d = &fx->list[rank[k].index];
		x0 = d->rect[0] < x0 ? d->rect[0] : x0, y0 = d->rect[1] < y0 ? d->rect[1] : y0;
		x1 = d->rect[2] > x1 ? d->rect[2] : x1, y1 = d->rect[3] > y1 ? d->rect[3] : y1;
	}
	if (ranked == 0 || x1 <= x0 || y1 <= y0)
		return 1;
	fx->shown = ranked;
	fx->rect  = (AeronRectI) { cam->viewport.x + x0, cam->viewport.y + y0, x1 - x0, y1 - y0 };
	return 1;
}

int AeronSceneSixwayFx_Wanted(const AeronScene3D* s) {
	return s->sixway_fx && !s->sixway_fx->failed && s->sixway_fx->shown > 0;
}

/* A frame's fire crop for the shaders, as crop_gpu gives its crop (w 0 without fire). */
static void fire_gpu(const SixFrame* f, float frame[4], float box[4]) {
	frame[0] = (float)f->fire_rect[0], frame[1] = (float)f->fire_rect[1], frame[2] = (float)(f->fire_page >= 0 ? f->fire_page : 0);
	frame[3] = f->fire_page >= 0 ? 1.0f : 0.0f;
	box[0] = (float)f->fire_at[0], box[1] = (float)f->fire_at[1], box[2] = (float)f->fire_rect[2], box[3] = (float)f->fire_rect[3];
}

/* A frame's crop for the shaders: its first texel and page (w 1 with smoke), and its place in the picture and size. */
static void crop_gpu(const SixFrame* f, float frame[4], float box[4]) {
	frame[0] = (float)f->rect[0], frame[1] = (float)f->rect[1], frame[2] = (float)(f->page >= 0 ? f->page : 0);
	frame[3] = f->page >= 0 ? 1.0f : 0.0f;
	box[0] = (float)f->at[0], box[1] = (float)f->at[1], box[2] = (float)f->rect[2], box[3] = (float)f->rect[3];
}

void AeronSceneSixwayFx_DrawVelocity(AeronScene3D* s, AeronRenderPass* pass) {
	AeronSceneSixwayFx* fx = s->sixway_fx;
	if (!AeronSceneSixwayFx_Wanted(s))
		return;
	AeronGraphicsPipeline* pipe = s->temporal_active ? fx->temporal_vel_pipe : fx->vel_pipe;
	if (!pipe)
		return;
	Aeron_BindGraphicsPipeline(pass, pipe);
	SixwayVelVS u;
	memset(&u, 0, sizeof u);
	memcpy(u.view_proj, s->jittered_view_proj, sizeof u.view_proj);
	memcpy(u.unjittered_view_proj, s->unjittered_view_proj, sizeof u.unjittered_view_proj);
	memcpy(u.prev_view_proj, s->mb_prev_view_proj, sizeof u.prev_view_proj);
	u.params[0] = s->temporal_active || s->post.mb_camera_blur ? 1.0f : 0.0f;
	const AeronSixwayEffectAsset* bound = NULL;
	for (int i = 0; i < fx->count; ++i) {
		const SixDraw*                d = &fx->list[i];
		const AeronSixwayEffectAsset* a = d->desc.asset;
		if (!d->shown || !d->has_prev || a->frame[d->a].page < 0)
			continue;
		if (a != bound) {
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, a->maps[MAP_COLOUR], fx->linear);
			bound = a;
		}
		for (int c = 0; c < 4; ++c)
			for (int t = 0; t < 3; ++t)
				u.corners[c][t] = d->desc.corners[c][t], u.prev_corners[c][t] = d->prev_corners[c][t];
		SixwaySpriteFS fu; /* the shaders' shared sprite block */
		memset(&fu, 0, sizeof fu);
		crop_gpu(&a->frame[d->a], fu.frame_a, fu.frame_a_box);
		fu.timing[1] = (float)a->pixels;
		fu.timing[2] = 1.0f / (float)a->page_size;
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &u, sizeof u);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fu, sizeof fu);
		Aeron_Draw(pass, 6, 0);
	}
}

/* The light list of a sphere of the smoke (`centre`, `radius`) in `out`: up to AERON_SCENE_LIGHT_LIST_MAX
 * near lights (light_list.h), the brightest at its centre, as indices into the view's lights, and the far
 * ones combined, at its centre; without a light closer than `own` to its centre, its own explosion's (the
 * fire's glow already lights the smoke, as for the volume effects), and without the lights under the weak
 * share of the fitted illuminance everywhere in it. 0 when no light reaches it. */
static int smoke_lights(AeronScene3D* s, const AeronSceneVolumeEffectLighting* lt,
						const float view_rotation[9], const float centre[3], float radius, float own,
						SixwayLightJob* out) {
	memset(out, 0, sizeof *out);
	if (!s->cluster_ready || s->point_light_count == 0)
		return 0;
	const float offset[3] = { centre[0] - s->camera.pos[0], centre[1] - s->camera.pos[1], centre[2] - s->camera.pos[2] };
	float       view_centre[3];
	for (int row = 0; row < 3; ++row)
		view_centre[row] = view_rotation[row * 3 + 0] * offset[0] + view_rotation[row * 3 + 1] * offset[1] +
						   view_rotation[row * 3 + 2] * offset[2];
	uint32_t far_count = 0;
	int      count     = AeronSceneLightList_BuildCapped(
		s->cluster_light_staging, s->point_light_staging, s->point_light_count, s->point_spot_start,
		s->point_tube_start, view_centre, centre, radius, own, s->light_list_far_scratch, out->indices,
		out->far, &far_count);
	count = count > 0 ? count : 0;
	/* at the smoke's nearest point, from the light's nearest point */
	int kept = 0;
	for (int k = 0; k < count; ++k) {
		const AeronScenePointLightGPU* l    = &s->point_light_staging[out->indices[k]];
		const float                    dx   = l->position_range[0] - centre[0], dy = l->position_range[1] - centre[1];
		const float                    dz   = l->position_range[2] - centre[2];
		const float                    near = fmaxf(sqrtf(dx * dx + dy * dy + dz * dz) - radius - l->half_axis[3], fmaxf(fabsf(l->color[3]), 1e-3f));
		const float                    peak = fmaxf(fmaxf(l->color[0], l->color[1]), l->color[2]);
		if (lt->weak_light > 0.0f && peak * lt->point_lights / (near * near) < lt->weak_light * lt->fitted_illuminance)
			continue;
		out->indices[kept++] = out->indices[k];
	}
	out->counts[0] = (float)kept;
	out->counts[1] = (float)far_count;
	out->counts[2] = (float)s->point_spot_start;
	out->counts[3] = (float)s->point_tube_start;
	return kept > 0 || far_count > 0;
}

/* The light grid jobs of the view's sprites, `order` (`shown` of them): one light list for each group of
 * sprites (AeronSceneSixwayEffectDesc.group), over the smoke of all of them, and one grid for each lit
 * sprite, over its own smoke. The sprites of a group can't share a grid: a cell holds the light on the
 * sprite's six responses, which turn with its roll. */
static void light_jobs(AeronScene3D* s, AeronSceneSixwayFx* fx, const AeronSceneVolumeEffectLighting* lt,
					   const float view_rotation[9], const int* order, int shown) {
	/* each sprite's group, kept by its first sprite in `order`; a sprite without a group is its own */
	int leader[MAX_SPRITES];
	for (int k = 0; k < shown; ++k) {
		const uint32_t group = fx->list[order[k]].desc.group;
		leader[k]            = k;
		for (int g = 0; g < k && group != 0; ++g)
			if (fx->list[order[g]].desc.group == group) {
				leader[k] = leader[g];
				break;
			}
	}
	for (int k = 0; k < shown; ++k) {
		const SixDraw* d = &fx->list[order[k]];
		if (leader[k] != k)
			continue;
		/* the smoke reaches half the picture's width each way, along the view too; a group's, the box around
		 * its sprites' smoke */
		float centre[3] = { d->centre[0], d->centre[1], d->centre[2] };
		float radius = d->half_width * 1.7320508f, own = OWN_LIGHT_FRACTION * d->half_width;
		if (d->desc.group != 0) {
			float lo[3], hi[3];
			for (int t = 0; t < 3; ++t)
				lo[t] = d->centre[t] - radius, hi[t] = d->centre[t] + radius;
			for (int g = k + 1; g < shown; ++g) {
				const SixDraw* e = &fx->list[order[g]];
				const float    r = e->half_width * 1.7320508f;
				if (leader[g] != k)
					continue;
				for (int t = 0; t < 3; ++t)
					lo[t] = fminf(lo[t], e->centre[t] - r), hi[t] = fmaxf(hi[t], e->centre[t] + r);
			}
			const float half[3] = { 0.5f * (hi[0] - lo[0]), 0.5f * (hi[1] - lo[1]), 0.5f * (hi[2] - lo[2]) };
			for (int t = 0; t < 3; ++t)
				centre[t] = 0.5f * (lo[t] + hi[t]);
			radius = sqrtf(dot3(half, half));
			own    = OWN_LIGHT_FRACTION * radius / 1.7320508f;
		}
		fx->group_lit[k] = smoke_lights(s, lt, view_rotation, centre, radius, own, &fx->group_list[k]);
	}
	/* the grids in the order the sprites were added, from the farthest */
	fx->job_count = 0;
	for (int k = shown - 1; k >= 0; --k) {
		SixDraw* d = &fx->list[order[k]];
		d->grid    = -1;
		if (!fx->group_lit[leader[k]])
			continue;
		SixwayLightJob* job = &fx->job_list[fx->job_count];
		*job                = fx->group_list[leader[k]];
		/* the grid over the sprite's smoke: half the picture's width each way along its axes */
		for (int t = 0; t < 3; ++t) {
			job->centre[t] = d->centre[t];
			job->right[t] = d->right[t], job->up[t] = d->up[t], job->toward[t] = d->toward[t];
		}
		job->centre[3] = d->half_width;
		d->grid        = fx->job_count * GRID;
		job->slot[0]   = (float)d->grid;
		++fx->job_count;
	}
}

/* Draws sprites order[first] to order[end - 1] in `pass`, with their blocks (sprite_vs[k], sprite_fs[k]),
 * against the scene's depth `depth`. */
static void draw_sprites(AeronScene3D* s, AeronSceneSixwayFx* fx, AeronRenderPass* pass, const int* order, int first, int end,
						 AeronTexture* depth, AeronTexture* environment_cube, AeronSampler* environment_sampler) {
	if (first >= end)
		return;
	Aeron_BindGraphicsPipeline(pass, fx->pipe);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_VERTEX, 0, environment_cube, environment_sampler);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 6, depth, fx->point);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 9, fx->grids, fx->linear);
	AeronSceneFogVolume_Bind(s, pass, AERON_SHADER_STAGE_FRAGMENT);
	const AeronSixwayEffectAsset* bound = NULL;
	for (int k = first; k < end; ++k) {
		const SixDraw*                d  = &fx->list[order[k]];
		const AeronSixwayEffectAsset* a = d->desc.asset;
		const SixFrame*               fa = &a->frame[d->a];
		if (fa->cell_count == 0)
			continue;
		if (a != bound) {
			for (int m = 0; m < MAP_COUNT; ++m)
				Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, (uint32_t)m, a->maps[m], fx->linear);
			Aeron_BindStorageBuffer(pass, AERON_SHADER_STAGE_VERTEX, 0, a->cells);
			const int treat = a->treatment.on && a->treatment_tables.grade;
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 7,
									 treat ? a->treatment_tables.grade : AeronSceneInternal_WhiteTexture(), fx->linear);
			Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 8,
									 treat ? a->treatment_tables.saturation : AeronSceneInternal_WhiteTexture(), fx->linear);
			bound = a;
		}
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_VERTEX, 0, &fx->sprite_vs[k], sizeof fx->sprite_vs[k]);
		Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &fx->sprite_fs[k],
							  sizeof fx->sprite_fs[k]);
		Aeron_Draw(pass, fa->cell_count * 6, 0);
	}
}

int AeronSceneSixwayFx_Draw(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneSixwayFx* fx = s->sixway_fx;
	if (!AeronSceneSixwayFx_Wanted(s))
		return 1;
	const AeronSceneCamera* cam   = &s->camera;
	AeronTexture*           depth = Aeron_DepthTargetGetTexture(s->depth_rt);
	if (!depth || !fx_targets(fx, cam->viewport.width, cam->viewport.height) || !fx_composite_pipeline(s, fx))
		return 1;
	float                          to_sun[3], sun_color[3], brightness;
	AeronSceneVolumeEffectLighting lighting;
	AeronSceneVolumeFx_Settings(s, to_sun, sun_color, &lighting, &brightness);
	/* the camera's forward axis (view depth): the third row of the world -> eye rotation */
	float eye[9];
	AeronSceneInternal_QuatToMat3(cam->ori, eye);
	const float forward[3] = { eye[6], eye[7], eye[8] };
	const int   environment = s->pbr_environment_set && s->pbr_environment.diffuse && s->pbr_environment.sampler;
	const int   points      = lighting.point_lights > 0.0f;

	/* the order they're drawn in: the nearest first (the game adds them from the farthest) */
	int order[MAX_SPRITES], shown = 0;
	for (int i = fx->count - 1; i >= 0 && shown < MAX_SPRITES; --i) {
		fx->list[i].grid = -1;
		if (fx->list[i].shown)
			order[shown++] = i;
	}
	/* The light grids of the sprites that have point lights, from one light list for each group: their jobs,
	 * uploaded, then one compute pass, before the sprites' pass reads them. */
	fx->job_count = 0;
	if (points && s->point_light_buffer)
		light_jobs(s, fx, &lighting, eye, order, shown);
	const int jobs = fx->job_count;
	if (jobs > 0) {
		if (!Aeron_UploadBufferDataCmd(cmd, fx->jobs, 0, fx->job_list, (uint32_t)(sizeof fx->job_list[0] * (size_t)jobs)))
			return 0;
		AeronComputeTextureBinding grid_write = { fx->grids, 0, 0, 0 };
		AeronComputePass*          cp         = Aeron_BeginComputePass(&(AeronComputePassDesc) {
			.command_buffer = cmd, .write_textures = &grid_write, .write_texture_count = 1, .debug_label = "Six-way light grids" });
		if (!cp)
			return 0;
		const float ju[4] = { (float)jobs, 0.0f, 0.0f, 0.0f };
		Aeron_BindComputePipeline(cp, fx->light_pipe);
		Aeron_BindComputeStorageBuffer(cp, 0, s->point_light_buffer);
		Aeron_BindComputeStorageBuffer(cp, 1, fx->jobs);
		Aeron_BindComputeUniformData(cp, 0, ju, sizeof ju);
		Aeron_DispatchCompute(cp, GRID / 4, GRID / 4, (uint32_t)(jobs * GRID / 4));
		Aeron_EndComputePass(cp);
	}

	AeronTexture* const environment_cube = environment ? s->pbr_environment.diffuse : AeronSceneInternal_WhiteCubeTexture();
	AeronSampler* const environment_sampler = environment ? s->pbr_environment.sampler : fx->linear;

	/* Each sprite's blocks, the same in every pass. */
	SixwayVS vu;
	memset(&vu, 0, sizeof vu);
	memcpy(vu.view_proj, s->jittered_view_proj, sizeof vu.view_proj);
	memcpy(vu.environment_basis, s->lighting_uniform.environment_basis, sizeof vu.environment_basis);
	SixwaySpriteFS fu;
	memset(&fu, 0, sizeof fu);
	for (int t = 0; t < 3; ++t) {
		fu.camera[t]  = cam->pos[t];
		fu.forward[t] = forward[t];
	}
	fu.camera[3]   = cam->near_z;
	fu.viewport[0] = (float)cam->viewport.x;
	fu.viewport[1] = (float)cam->viewport.y;
	AeronSceneInternal_FogGPU(s, &fu.fog);
	for (int k = 0; k < shown; ++k) {
		const SixDraw*                d     = &fx->list[order[k]];
		const AeronSixwayEffectAsset* a = d->desc.asset;
		const int treat = a->treatment.on && a->treatment_tables.grade;
		for (int t = 0; t < 3; ++t)
			fu.treatment_weights[t] = a->treatment.weights[t];
		fu.treatment_weights[3] = AeronColourTreatment_Exposure(&a->treatment) * brightness;
		memcpy(fu.treatment_range, a->treatment_tables.range, sizeof fu.treatment_range);
		fu.treatment_on[0] = treat ? 1.0f : 0.0f;
		/* The light, in the asset's units: the responses are the smoke under the light it was fitted under, from
		 * one side. The sun's colour is relative to that light already; a point light's illuminance and the
		 * environment's are over the fitted illuminance. The environment's radiance from each side lights its
		 * response over a third of the sphere, weighted: 2 pi / 3. */
		const float lit  = d->desc.smoke_lighting / lighting.fitted_illuminance;
		const float side = 2.0943951f * lighting.ambient * (environment ? s->pbr_environment.diffuse_strength : 0.0f);
		for (int c = 0; c < 3; ++c)
			vu.ambient[c] = side * lit;
		for (int k = 0; k < 4; ++k)
			for (int t = 0; t < 3; ++t)
				vu.corners[k][t] = d->desc.corners[k][t];
		for (int t = 0; t < 3; ++t) {
			vu.axis_right[t] = fu.axis_right[t] = d->right[t];
			vu.axis_up[t] = fu.axis_up[t] = d->up[t];
			vu.axis_toward[t] = fu.axis_toward[t] = d->toward[t];
		}
		/* the sun on each response: the squares of its direction's components, on its side */
		const float sun_dir[3] = { dot3(to_sun, d->right), dot3(to_sun, d->up), dot3(to_sun, d->toward) };
		for (int ax = 0; ax < 3; ++ax)
			for (int c = 0; c < 3; ++c) {
				const float w             = sun_dir[ax] * sun_dir[ax] * sun_color[c] * d->desc.smoke_lighting;
				fu.sun[ax * 2 + 0][c] = sun_dir[ax] > 0.0f ? w : 0.0f;
				fu.sun[ax * 2 + 1][c] = sun_dir[ax] < 0.0f ? w : 0.0f;
			}
		fu.lights[0] = lighting.point_lights * lit;
		/* its light grid, made before the pass */
		memset(fu.light_grid, 0, sizeof fu.light_grid);
		if (d->grid >= 0) {
			for (int t = 0; t < 3; ++t)
				fu.grid_centre[t] = d->centre[t];
			fu.grid_centre[3] = 1.0f / d->half_width;
			fu.light_grid[0]  = 1.0f;
			fu.light_grid[1]  = (float)d->grid;
			fu.light_grid[2]  = (float)(GRID * MAX_SPRITES);
		}
		const SixFrame* fa = &a->frame[d->a];
		crop_gpu(fa, fu.frame_a, fu.frame_a_box);
		crop_gpu(&a->frame[d->b], fu.frame_b, fu.frame_b_box);
		fire_gpu(fa, fu.fire_a, fu.fire_a_box);
		fire_gpu(&a->frame[d->b], fu.fire_b, fu.fire_b_box);
		memset(fu.flow, 0, sizeof fu.flow);
		memset(fu.flow_box, 0, sizeof fu.flow_box);
		if (fa->flow_page >= 0 && d->s > 0.0f) {
			fu.flow[0] = (float)fa->flow_rect[0], fu.flow[1] = (float)fa->flow_rect[1], fu.flow[2] = (float)fa->flow_page;
			fu.flow[3] = 1.0f;
			fu.flow_box[0] = (float)fa->flow_at[0], fu.flow_box[1] = (float)fa->flow_at[1];
			fu.flow_box[2] = (float)fa->flow_rect[2], fu.flow_box[3] = (float)fa->flow_rect[3];
		}
		fu.timing[0] = d->s;
		fu.timing[1] = (float)a->pixels;
		fu.timing[2] = 1.0f / (float)a->page_size;
		fu.timing[3] = 1.0f / (float)a->flow_size;
		fu.scales[0] = a->flow_range * (float)a->pixels;
		fu.scales[1] = d->half_width;
		/* the cells of frame A's step to frame B, six vertices each */
		vu.cells[0] = (float)fa->cell_first;
		vu.cells[1] = (float)a->cell_size / (float)a->pixels;
		fx->sprite_vs[k] = vu;
		fx->sprite_fs[k] = fu;
	}

	/* every sprite at full resolution, the nearest first */
	AeronRenderTarget* layer = fx->layer_rt;
	AeronRenderPass*   pass  = Aeron_BeginRenderPass(&(AeronRenderPassDesc) {
		   .color_target             = fx->color_rt,
		   .extra_color_target_count = 1,
		   .extra_color_targets      = &layer,
		   .viewport                 = { 0, 0, fx->w, fx->h },
		   .clear_color              = 1,
		   .clear_color_rgba         = { 0.0f, 0.0f, 0.0f, 0.0f },
		   .command_buffer           = cmd,
		   .debug_label              = "Six-way sprites",
	   });
	if (!pass)
		return 0;
	draw_sprites(s, fx, pass, order, 0, shown, depth, environment_cube, environment_sampler);
	Aeron_EndRenderPass(pass);
	fx->drawn = 1;
	return 1;
}

void AeronSceneSixwayFx_Composite(AeronScene3D* s, AeronCommandBuffer* cmd, AeronRenderPass* pass) {
	AeronSceneSixwayFx* fx = s->sixway_fx;
	if (!fx || !fx->drawn || !fx->composite_pipe)
		return;
	/* the image is the viewport's size: uv as it is, and no clamp below the far edges */
	const SixwayCompositeUniforms u = { { 1.0f, 1.0f, 1.0f, 1.0f } };
	Aeron_GpuDebugPush(cmd, "Six-way sprites composite");
	Aeron_BindGraphicsPipeline(pass, fx->composite_pipe);
	Aeron_BindTextureSampler(pass, AERON_SHADER_STAGE_FRAGMENT, 0, Aeron_RenderTargetGetTexture(fx->color_rt), fx->point);
	Aeron_BindUniformData(pass, AERON_SHADER_STAGE_FRAGMENT, 0, &u, sizeof u);
	Aeron_SetScissor(pass, &fx->rect);
	AeronSceneFullscreen_Draw(pass, NULL);
	Aeron_SetScissor(pass, &s->camera.viewport);
	Aeron_GpuDebugPop(cmd);
}

AeronTexture* AeronSceneSixwayFx_Layer(const AeronScene3D* s) {
	const AeronSceneSixwayFx* fx = s->sixway_fx;
	return fx && fx->drawn && fx->layer_rt ? Aeron_RenderTargetGetTexture(fx->layer_rt) : NULL;
}
