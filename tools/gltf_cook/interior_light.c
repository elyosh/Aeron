#include "interior_light.h"

#include "cooked_glb.h"
#include "emissive_light_bake.h"
#include "emissive_light_blob.h"
#include "emissive_light_charts.h"
#include "emissive_light_compress.h"
#include "emissive_light_emitters.h"
#include "emissive_light_gpu.h"
#include "emissive_light_lightmap.h"
#include "emissive_light_model.h"
#include "env_bake.h"
#include "envmap.h"
#include "flight_data.h"
#include "interior_probes.h"
#include "png_write.h"

#include "aeron/collision/face_bvh.h"
#include "aeron/time.h"
#include "tool_log.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#define BCDEC_IMPLEMENTATION /* TEST ONLY */
#include "bcdec.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] interior light: "
#define PI 3.14159265358979323846

/* The triangles whose bounds touch the interior's box, grown by this many
 * metres, get texels. The margin covers the walls just outside the box,
 * which the grid and the probes see. */
#define SURFACE_MARGIN 4.0f
/* The texels start at SURFACE_TEXEL metres, and grow by TEXEL_GROWTH until
 * there are at most SURFACE_TEXELS of them in a lightmap of at most
 * SURFACE_MAX_SIZE x SURFACE_MAX_SIZE. */
#define SURFACE_TEXEL 0.5f
#define SURFACE_TEXELS 1500000u
#define SURFACE_MAX_SIZE 4096u
#define TEXEL_GROWTH 1.1f
#define MAX_PACKINGS 40
/* The emitters' points are half of this apart. */
#define POINT_TEXEL 0.5f
/* The passes of the bounce. A third pass adds less than 0.1% of the
 * light. */
#define SURFACE_BOUNCES 2u
/* The debug panorama: its size, and its height above the floor point. */
#define VIEW_WIDTH 2048
#define VIEW_HEIGHT 1024
#define VIEW_ABOVE_FLOOR 3.0f

/* ---- The surface light --------------------------------------------------- */

static bool touches_box(const AeronGltfModel* render, uint32_t t, const float min[3], const float max[3]) {
	for (int a = 0; a < 3; ++a) {
		float lo = INFINITY, hi = -INFINITY;
		for (uint32_t c = 0; c < 3; ++c) {
			const float v = emissive_corner(render, t, c)->pos[a];
			lo = v < lo ? v : lo;
			hi = v > hi ? v : hi;
		}
		if (hi < min[a] || lo > max[a])
			return false;
	}
	return true;
}

static double seconds_since(uint64_t start) { return (double)(Aeron_NowUs() - start) / 1e6; }

/* TEST ONLY: an fp16's value. */
static float test_half(uint16_t h) {
	const uint32_t e = (h >> 10) & 31, m = h & 1023;
	const float v = e ? ldexpf((float)(m | 1024), (int)e - 25) : ldexpf((float)m, -24);
	return (h & 0x8000) ? -v : v;
}

/* Makes the emissive light block of the surface light `rgb`, the lightmap
 * that the game reads: a static lightmap baked with the probes
 * (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC and WITH_PROBES), at strength 1, in
 * BC6H. `used` marks the texels that a triangle reads, as
 * emissive_lightmap_used gives them. */
static bool make_block(const AeronFlightEmissiveLight* light, const float* rgb, const uint64_t* used,
					   const AeronGltfModel* render, float texel, int jobs, AeronFlightEmissiveLight** out) {
	const uint32_t tiles = light->tile_count;
	const uint32_t side = AERON_FLIGHT_EMISSIVE_LIGHT_TILE, count = AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS;
	AeronFlightEmissiveLight* b = calloc(1, sizeof *b);
	/* TEST ONLY (AERON_INTERIOR_DILATE): fills the empty texels (all 0) with
	 * the mean of their filled neighbours, 8 passes, before BC6H. */
	float* filled = NULL;
	if (getenv("AERON_INTERIOR_DILATE")) {
		const size_t n = (size_t)light->width * light->height;
		filled = malloc(n * 3 * sizeof *filled);
		float* next = malloc(n * 3 * sizeof *next);
		if (filled && next) {
			memcpy(filled, rgb, n * 3 * sizeof *filled);
			for (int pass = 0; pass < 8; ++pass) {
				memcpy(next, filled, n * 3 * sizeof *next);
				for (uint32_t y = 0; y < light->height; ++y)
					for (uint32_t x = 0; x < light->width; ++x) {
						const size_t at = (size_t)y * light->width + x;
						if (filled[3 * at] + filled[3 * at + 1] + filled[3 * at + 2] > 0.0f)
							continue;
						float sum[3] = { 0 };
						int k = 0;
						for (int dy = -1; dy <= 1; ++dy)
							for (int dx = -1; dx <= 1; ++dx) {
								const int nx = (int)x + dx, ny = (int)y + dy;
								if ((dx | dy) == 0 || nx < 0 || ny < 0 || nx >= (int)light->width ||
									ny >= (int)light->height)
									continue;
								const float* o = &filled[3 * ((size_t)ny * light->width + nx)];
								if (o[0] + o[1] + o[2] > 0.0f) {
									sum[0] += o[0], sum[1] += o[1], sum[2] += o[2];
									++k;
								}
							}
						if (k)
							for (int c = 0; c < 3; ++c)
								next[3 * at + c] = sum[c] / (float)k;
					}
				float* swap = filled;
				filled = next;
				next = swap;
			}
			rgb = filled;
		}
		free(next);
	}
	float* values = malloc(((size_t)tiles * 3 * count + 1) * sizeof *values);
	const float** kept = malloc(((size_t)tiles + 1) * sizeof *kept);
	bool ok = b && values && kept;
	if (ok) {
		b->width = light->width;
		b->height = light->height;
		b->texel_size = texel;
		b->tile_count = tiles;
		b->tiles = malloc(((size_t)tiles + 1) * sizeof *b->tiles);
		b->corner_count = light->corner_count;
		b->corner_uvs = malloc(((size_t)light->corner_count + 1) * sizeof *b->corner_uvs);
		b->emitter_count = 1;
		b->emitters = calloc(1, sizeof *b->emitters);
		b->entries = malloc(((size_t)tiles + 1) * sizeof *b->entries);
		b->frame_count = render->flipbook_frame_count;
		b->frame_rows = malloc(((size_t)b->frame_count + 1) * sizeof *b->frame_rows);
		ok = b->tiles && b->corner_uvs && b->emitters && b->entries && b->frame_rows;
	}
	if (ok) {
		memcpy(b->tiles, light->tiles, (size_t)tiles * sizeof *b->tiles);
		memcpy(b->corner_uvs, light->corner_uvs, (size_t)light->corner_count * sizeof *b->corner_uvs);
		b->emitters[0] = (AeronFlightEmissiveEmitter) {
			.kind = AERON_FLIGHT_EMISSIVE_STATIC,
			.channels = 3,
			.part = AERON_FLIGHT_EMISSIVE_LIGHT_NO_PART,
			.material = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
			.group = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
			.anim_material = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
		};
		for (uint32_t f = 0; f < b->frame_count; ++f)
			b->frame_rows[f] = AERON_FLIGHT_EMISSIVE_LIGHT_NONE;
		b->frame_keys_hash = Aeron_FlightEmissiveLightFrameKeysHash(render);
		b->decode_width = DECODED_PAGES_WIDTH;
		b->flags = AERON_FLIGHT_EMISSIVE_LIGHT_STATIC | AERON_FLIGHT_EMISSIVE_LIGHT_WITH_PROBES;
		b->entry_count = tiles;
		b->bc6h_tile_count = tiles;
		for (uint32_t i = 0; i < tiles; ++i) {
			AeronFlightEmissiveTile* tile = &b->tiles[i];
			tile->entry_first = i;
			tile->entry_count = 1;
			tile->rgb_count = 1;
			tile->bc6h_first = i;
			b->entries[i] = (AeronFlightEmissiveEntry) { 0, 0 };
			float* v = values + (size_t)i * 3 * count;
			for (uint32_t c = 0; c < 3; ++c)
				for (uint32_t k = 0; k < count; ++k) {
					const size_t at =
						(size_t)(tile->y * side + k / side) * light->width + tile->x * side + k % side;
					v[c * count + k] = fmaxf(rgb[3 * at + c], 0.0f);
				}
			kept[i] = v;
		}
		ok = emissive_compress(b, kept, used, jobs);
	}
	/* TEST ONLY (AERON_INTERIOR_DUMP=path): writes width, height (u32), the
	 * lightmap that goes into BC6H, then the same lightmap decoded from the
	 * BC6H blocks, both as floats in rows, RGB. */
	const char* dump = getenv("AERON_INTERIOR_DUMP");
	if (ok && dump) {
		const size_t n = (size_t)light->width * light->height * 3;
		float* decoded = calloc(n + 1, sizeof *decoded);
		FILE* f = fopen(dump, "wb");
		if (decoded && f) {
			for (uint32_t i = 0; i < tiles; ++i) {
				const AeronFlightEmissiveTile* tile = &b->tiles[i];
				const float scale = test_half(b->entries[i].scale);
				for (uint32_t q = 0; q < 4; ++q) {
					float block[16 * 3];
					bcdec_bc6h_float(b->bc6h_tiles + (size_t)i * AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES +
										 16 * q,
									 block, 4 * 3, 0);
					for (uint32_t y = 0; y < 4; ++y)
						for (uint32_t x = 0; x < 4; ++x) {
							const size_t at = (size_t)(tile->y * side + (q >> 1) * 4 + y) * light->width +
											  tile->x * side + (q & 1) * 4 + x;
							for (uint32_t c = 0; c < 3; ++c)
								decoded[3 * at + c] = block[3 * (y * 4 + x) + c] * scale;
						}
				}
			}
			fwrite(&light->width, 4, 1, f);
			fwrite(&light->height, 4, 1, f);
			fwrite(rgb, sizeof *rgb, n, f);
			fwrite(decoded, sizeof *decoded, n, f);
			/* Then the tile count (u32), and for each tile its x and y in
			 * tiles (u32) and its texels that a triangle reads (u64). */
			fwrite(&tiles, 4, 1, f);
			for (uint32_t i = 0; i < tiles; ++i) {
				const uint32_t at[2] = { b->tiles[i].x, b->tiles[i].y };
				fwrite(at, 4, 2, f);
				fwrite(&used[i], 8, 1, f);
			}
		}
		if (f)
			fclose(f);
		free(decoded);
	}
	free(filled);
	free(values);
	free(kept);
	if (!ok && b) {
		Aeron_FlightEmissiveLightFree(b);
		free(b);
		b = NULL;
	}
	*out = b;
	return ok;
}

/* Adds the lightmap `block` to the model in *glb as its emissive light
 * block, with an `interiorLight` key that marks it as this bake's, and
 * checks that the model loads with it. The game reads one block per model,
 * so a model that already has one, from the cockpit bake, keeps it: then
 * *kept is set and *glb doesn't change. *block_size gets the size of the
 * block in the file. Returns false on failure, with a message in the tool
 * log. */
static bool add_block(const AeronFlightEmissiveLight* block, uint64_t mesh_hash, const char* name,
					  uint8_t** glb, size_t* size, bool* kept, size_t* block_size) {
	Glb g = { 0 };
	int root = 0, count = 0;
	int* components = NULL;
	uint8_t *bytes = NULL, *out = NULL;
	size_t bytes_size = 0, out_size = 0;
	uint32_t view = 0;
	*kept = false;
	*block_size = 0;
	cJSON* cooked = glb_parse(*glb, *size, &g) && glb_flight_hierarchy(g.json, &root, &components, &count)
						? glb_cooked_extension(g.json, root)
						: NULL;
	bool ok = cooked != NULL;
	if (ok && cJSON_GetObjectItemCaseSensitive(cooked, "emissiveLightData")) {
		*kept = true;
		ToolLog_Write(TOOL_LOG_WARNING,
					  LOG_PREFIX "%s: the model already has an emissive light block from another bake, so it "
								 "keeps it and gets no lightmap",
					  name);
		goto done;
	}
	ok = ok && aeron_emissive_light_write(block, &bytes, &bytes_size) &&
		 glb_append_view(&g, bytes, bytes_size, &view) &&
		 glb_add_reference(cooked, "emissiveLightData", "meshHash", view, mesh_hash) &&
		 cJSON_AddNumberToObject(cJSON_GetObjectItemCaseSensitive(cooked, "emissiveLightData"),
								 "interiorLight", INTERIOR_LIGHT_BAKE_VERSION) &&
		 glb_serialize(&g, &out, &out_size);
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the lightmap can't be added to the model", name);
		goto done;
	}
	AeronFlightModel model;
	ok = Aeron_FlightModelBuildMemory(out, out_size, "interior light", &model);
	if (ok) {
		ok = model.emissive_light != NULL && model.probes != NULL;
		Aeron_FlightModelFree(&model);
	}
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the model doesn't load with its lightmap", name);
		goto done;
	}
	free(*glb);
	*glb = out;
	*size = out_size;
	*block_size = bytes_size;
	out = NULL;
done:
	free(out);
	free(components);
	free(bytes);
	glb_free(&g);
	return ok;
}

bool interior_surface_bake(const InteriorSurfaceInput* in, InteriorSurface* out,
						   InteriorSurfaceReport* report) {
	const uint64_t start = Aeron_NowUs();
	memset(out, 0, sizeof *out);
	memset(report, 0, sizeof *report);
	const AeronGltfModel* render = &in->model->render;
	const uint32_t triangle_count = render->index_count / 3;
	const size_t per_triangle = triangle_count ? triangle_count : 1;
	uint8_t* parts = malloc(per_triangle);
	uint8_t* scales = malloc(per_triangle);
	EmissiveEmitters* emitters = &out->emitters;
	EmissiveCharts* charts = NULL;
	EmissivePacking packing = { 0 };
	EmissiveLightmap* map = NULL;
	AeronFlightEmissiveLight light;
	memset(&light, 0, sizeof light);
	bool ok = parts && scales;
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	memset(parts, EMISSIVE_TRACE_NO_PART, per_triangle);

	/* All the emitters of the model, as one, at their average light. */
	uint64_t step = Aeron_NowUs();
	const EmissiveEmitterInput emitter_input = {
		.model = in->model,
		.parts = parts,
		.texels = in->texels,
		.effects_dir = in->effects_dir,
		.texel = POINT_TEXEL,
		.average = true,
		.even = true,
		.jobs = in->jobs,
	};
	ok = emissive_emitters_build(&emitter_input, emitters);
	report->emitter_seconds = seconds_since(step);
	if (!ok)
		goto done;
	report->emitter_points = emitters->point_count;
	if (!emitters->count)
		goto done;

	/* The triangles that get texels. Rays go through blended ones. */
	float min[3], max[3];
	for (int a = 0; a < 3; ++a) {
		min[a] = in->interior->min[a] - SURFACE_MARGIN;
		max[a] = in->interior->max[a] + SURFACE_MARGIN;
	}
	double area = 0.0;
	for (uint32_t t = 0; t < triangle_count; ++t) {
		const uint32_t material = emissive_triangle_material(render, t);
		const bool blended = material != AERON_GLTF_NO_MATERIAL &&
							 render->materials[material].alpha_mode == AERON_GLTF_ALPHA_BLEND;
		scales[t] = !blended && touches_box(render, t, min, max) ? 0 : EMISSIVE_CHARTS_NO_TEXELS;
		float front[3];
		if (scales[t] == 0)
			area += emissive_triangle_front(render, t, front);
	}
	if (!(area > 0.0))
		goto done;

	/* Charts, then packings until the texels fit. */
	double seconds = 0.0;
	charts = emissive_charts_compute(render, scales, &seconds);
	report->xatlas_seconds += seconds;
	ok = charts != NULL;
	if (!ok)
		goto done;
	light.corner_count = render->index_count;
	light.corner_uvs = malloc(((size_t)light.corner_count + 1) * sizeof *light.corner_uvs);
	ok = light.corner_uvs != NULL;
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	float texel = fmaxf(SURFACE_TEXEL, (float)sqrt(area / SURFACE_TEXELS));
	/* The voxels of the interior search, when it ran. */
	const Interior* interior = in->interior;
	EmissiveOpenSpace space = { .voxel = INTERIOR_VOXEL };
	if (interior && interior->open) {
		memcpy(space.min, interior->min, sizeof space.min);
		memcpy(space.size, interior->open_size, sizeof space.size);
		space.open = interior->open;
	}
	EmissiveLightmapInput map_input = {
		.render = render,
		.tracer = in->tracer,
		.emitters = emitters,
		.parts = parts,
		.scales = scales,
		.texels = in->texels,
		.reach_all = true,
		.open = space.open ? &space : NULL,
		.jobs = in->jobs,
		.gpu = in->gpu,
	};
	for (int packings = 0;; ++packings) {
		if (packings == MAX_PACKINGS) {
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the surface light doesn't fit in %u texels",
						  SURFACE_TEXELS);
			ok = false;
			break;
		}
		ok = emissive_charts_pack(charts, texel, &packing, &seconds);
		report->xatlas_seconds += seconds;
		if (!ok)
			break;
		bool fits = packing.width <= SURFACE_MAX_SIZE && packing.height <= SURFACE_MAX_SIZE;
		if (fits) {
			emissive_bake_corner_uvs(&packing, triangle_count, &light);
			map_input.charts = packing.triangle_chart;
			map_input.texel = texel;
			free(light.tiles);
			light.tiles = NULL;
			step = Aeron_NowUs();
			map = emissive_lightmap_layout(&map_input, &light);
			report->layout_seconds += seconds_since(step);
			ok = map != NULL;
			if (!ok) {
				ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
				break;
			}
			fits = emissive_lightmap_texel_count(map) <= SURFACE_TEXELS;
		}
		ToolLog_Write(TOOL_LOG_DETAIL, LOG_PREFIX "texels of %.1f cm: lightmap %u x %u, %u texels%s",
					  100.0 * texel, packing.width, packing.height,
					  map ? emissive_lightmap_texel_count(map) : 0u, fits ? "" : ", too many");
		if (fits)
			break;
		emissive_lightmap_free(map);
		map = NULL;
		emissive_packing_free(&packing);
		texel *= TEXEL_GROWTH;
	}
	if (!ok)
		goto done;
	/* TEST ONLY (AERON_INTERIOR_TRIANGLE_DUMP=path): u32 width, height,
	 * triangle count, then per triangle f32 positions[3][3] (model space)
	 * and u32 corner UVs[3], for a bake of the same lightmap in Cycles. */
	const char* triangle_dump = getenv("AERON_INTERIOR_TRIANGLE_DUMP");
	FILE* tf = triangle_dump ? fopen(triangle_dump, "wb") : NULL;
	if (tf) {
		const uint32_t head[3] = { light.width, light.height, triangle_count };
		fwrite(head, 4, 3, tf);
		for (uint32_t t = 0; t < triangle_count; ++t) {
			for (uint32_t c = 0; c < 3; ++c)
				fwrite(emissive_corner(render, t, c)->pos, 4, 3, tf);
			fwrite(&light.corner_uvs[3 * (size_t)t], 4, 3, tf);
		}
		fclose(tf);
	}

	/* The light. */
	out->light = malloc(((size_t)light.width * light.height * 3 + 1) * sizeof *out->light);
	ok = out->light != NULL;
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	EmissiveLightmapReport light_report = { 0 };
	step = Aeron_NowUs();
	ok = emissive_lightmap_bake_rgb(map, &light, in->samples ? in->samples : EMISSIVE_LIGHT_SAMPLES,
									in->hot_samples, in->bounces ? in->bounces : SURFACE_BOUNCES, out->light,
									&light_report);
	report->light_seconds = seconds_since(step) - light_report.bounce_seconds - light_report.denoise_seconds;
	report->bounce_seconds = light_report.bounce_seconds;
	report->denoise_seconds = light_report.denoise_seconds;
	report->light_rays = light_report.rays;
	report->bounce_rays = light_report.bounce_rays;
	if (!ok)
		goto done;
	uint64_t* used = malloc(((size_t)light.tile_count + 1) * sizeof *used);
	ok = used != NULL;
	if (ok) {
		emissive_lightmap_used(map, &light, used);
		ok = make_block(&light, out->light, used, render, texel, in->jobs, &out->block);
	}
	free(used);
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	out->width = light.width;
	out->height = light.height;
	out->texel = texel;
	out->corner_uvs = light.corner_uvs;
	out->corner_count = light.corner_count;
	light.corner_uvs = NULL;
	for (uint32_t t = 0; t < triangle_count; ++t)
		report->triangles += packing.triangle_chart[t] >= 0;
	report->charts = packing.chart_count;
	report->texels = emissive_lightmap_texel_count(map);
	report->tiles = light.tile_count;

done:
	if (!ok)
		interior_surface_free(out);
	emissive_lightmap_free(map);
	emissive_packing_free(&packing);
	emissive_charts_free(charts);
	Aeron_FlightEmissiveLightFree(&light);
	free(parts);
	free(scales);
	report->seconds = seconds_since(start);
	return ok;
}

void interior_surface_free(InteriorSurface* surface) {
	if (surface->block) {
		Aeron_FlightEmissiveLightFree(surface->block);
		free(surface->block);
	}
	free(surface->corner_uvs);
	free(surface->light);
	emissive_emitters_free(&surface->emitters);
	memset(surface, 0, sizeof *surface);
}

/* ---- The light that leaves a surface -------------------------------------- */

bool interior_decode_pages(ModelTexels* texels, const AeronGltfModel* render) {
	static const uint32_t channels[] = { AERON_GLTF_CHANNEL_BASE_COLOR, AERON_GLTF_CHANNEL_METALLIC_ROUGHNESS,
										 AERON_GLTF_CHANNEL_EMISSIVE };
	const float uv[2] = { 0.0f, 0.0f };
	for (uint32_t m = 0; m < render->material_count; ++m)
		for (size_t c = 0; c < sizeof channels / sizeof *channels; ++c) {
			float rgba[4];
			if (!model_texels_sample(texels, &render->materials[m], channels[c], uv, rgba))
				return false;
		}
	return true;
}

/* Reads the surface light at lightmap position (x, y), in texels, with
 * bilinear filtering. */
static void filtered_light(const InteriorSurface* s, float x, float y, float rgb[3]) {
	const float fx = x - 0.5f, fy = y - 0.5f;
	const float x0f = floorf(fx), y0f = floorf(fy);
	const float sx = fx - x0f, sy = fy - y0f;
	rgb[0] = rgb[1] = rgb[2] = 0.0f;
	for (int j = 0; j < 2; ++j)
		for (int i = 0; i < 2; ++i) {
			long xi = (long)x0f + i, yi = (long)y0f + j;
			xi = xi < 0 ? 0 : xi >= (long)s->width ? (long)s->width - 1 : xi;
			yi = yi < 0 ? 0 : yi >= (long)s->height ? (long)s->height - 1 : yi;
			const float w = (i ? sx : 1.0f - sx) * (j ? sy : 1.0f - sy);
			const float* v = &s->light[3 * ((size_t)yi * s->width + (size_t)xi)];
			for (int c = 0; c < 3; ++c)
				rgb[c] += w * v[c];
		}
}

bool interior_surface_light(const InteriorSurface* s, const EmissiveHit* hit, float rgb[3]) {
	const uint32_t t = hit->triangle;
	rgb[0] = rgb[1] = rgb[2] = 0.0f;
	if (!s->light || s->corner_uvs[3 * (size_t)t] == AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV)
		return false;
	const float w[3] = { 1.0f - hit->u - hit->v, hit->u, hit->v };
	float x = 0.0f, y = 0.0f;
	for (uint32_t c = 0; c < 3; ++c) {
		const uint32_t code = s->corner_uvs[3 * (size_t)t + c];
		x += w[c] * (float)(code & 0xFFFFu) / 65535.0f * (float)s->width;
		y += w[c] * (float)(code >> 16) / 65535.0f * (float)s->height;
	}
	filtered_light(s, x, y, rgb);
	return true;
}

/* The texture coordinates at a hit. */
static void hit_uv(const AeronGltfModel* render, const EmissiveHit* hit, float uv[2]) {
	const float w[3] = { 1.0f - hit->u - hit->v, hit->u, hit->v };
	uv[0] = uv[1] = 0.0f;
	for (uint32_t c = 0; c < 3; ++c)
		for (int a = 0; a < 2; ++a)
			uv[a] += w[c] * emissive_corner(render, hit->triangle, c)->uv[a];
}

void interior_surface_radiance(const InteriorSurface* s, const AeronGltfModel* render, ModelTexels* texels,
							   const EmissiveHit* hit, bool emission, float rgb[3]) {
	rgb[0] = rgb[1] = rgb[2] = 0.0f;
	const uint32_t t = hit->triangle;
	const uint32_t material = emissive_triangle_material(render, t);
	if (material == AERON_GLTF_NO_MATERIAL)
		return;
	const AeronGltfMaterial* m = &render->materials[material];
	float uv[2];
	hit_uv(render, hit, uv);
	if (emission) {
		float emitted[4];
		model_texels_sample(texels, m, AERON_GLTF_CHANNEL_EMISSIVE, uv, emitted);
		for (int c = 0; c < 3; ++c)
			rgb[c] = m->emissive_factor[c] * emitted[c] * m->emissive_strength;
	}
	float in[3];
	if (!interior_surface_light(s, hit, in))
		return;
	float base[4], metal_rough[4];
	model_texels_sample(texels, m, AERON_GLTF_CHANNEL_BASE_COLOR, uv, base);
	model_texels_sample(texels, m, AERON_GLTF_CHANNEL_METALLIC_ROUGHNESS, uv, metal_rough);
	const float diffuse = 1.0f - fminf(fmaxf(metal_rough[2] * m->metallic_factor, 0.0f), 1.0f);
	for (int c = 0; c < 3; ++c)
		rgb[c] += fminf(fmaxf(base[c] * m->base_color_factor[c], 0.0f), 1.0f) * diffuse * in[c];
}

/* ---- Debug images -------------------------------------------------------- */

/* What a pixel of the panoramas shows: the front of a triangle with or
 * without texels, the back of a triangle, or nothing. */
enum { VIEW_FRONT, VIEW_NO_TEXELS, VIEW_BACK, VIEW_MISS };

typedef struct ViewJob {
	const InteriorSurface* surface;
	const AeronGltfModel* render;
	ModelTexels* texels;
	const EmissiveTracer* tracer;
	float eye[3];
	float* radiance; /* RGB per pixel: what leaves the surface */
	float* light;    /* RGB per pixel: what reaches the surface */
	uint8_t* kind;   /* per pixel */
} ViewJob;

static void view_row(void* context, int y) {
	ViewJob* job = context;
	const double theta = PI * (y + 0.5) / VIEW_HEIGHT;
	for (int x = 0; x < VIEW_WIDTH; ++x) {
		const double phi = 2.0 * PI * (x + 0.5) / VIEW_WIDTH;
		const float direction[3] = { (float)(sin(theta) * cos(phi)), (float)(sin(theta) * sin(phi)),
									 (float)cos(theta) };
		const size_t at = (size_t)y * VIEW_WIDTH + x;
		float* rgb = &job->radiance[3 * at];
		rgb[0] = rgb[1] = rgb[2] = 0.0f;
		float* light = &job->light[3 * at];
		light[0] = light[1] = light[2] = 0.0f;
		EmissiveHit hit;
		if (!emissive_trace_closest(job->tracer, job->eye, direction, 1e6f, ~0u, &hit)) {
			job->kind[at] = VIEW_MISS;
			continue;
		}
		float front[3];
		emissive_triangle_front(job->render, hit.triangle, front);
		if (direction[0] * front[0] + direction[1] * front[1] + direction[2] * front[2] > 0.0f) {
			job->kind[at] = VIEW_BACK;
			continue;
		}
		job->kind[at] =
			interior_surface_light(job->surface, &hit, light) ? (uint8_t)VIEW_FRONT : (uint8_t)VIEW_NO_TEXELS;
		interior_surface_radiance(job->surface, job->render, job->texels, &hit, true, rgb);
	}
}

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
static float exposure(const float* rgb, const uint8_t* use, size_t count) {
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
static bool write_image(const char* path, int width, int height, const float* rgb, const uint8_t* use,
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

static bool write_debug(const InteriorSurface* surface, const AeronGltfModel* render, ModelTexels* texels,
						const EmissiveTracer* tracer, const Interior* interior, const char* dir,
						const char* name, int jobs) {
	char path[4096];
	const size_t texel_count = (size_t)surface->width * surface->height;
	const size_t pixel_count = (size_t)VIEW_WIDTH * VIEW_HEIGHT;
	uint8_t* lit = malloc(texel_count + 1);
	float* radiance = malloc(pixel_count * 3 * sizeof *radiance);
	float* light = malloc(pixel_count * 3 * sizeof *light);
	uint8_t* kind = malloc(pixel_count);
	uint8_t* front = malloc(pixel_count);
	bool ok = lit && radiance && light && kind && front && interior_decode_pages(texels, render);
	if (ok) {
		/* The lightmap: texels without light are black. */
		for (size_t i = 0; i < texel_count; ++i)
			lit[i] = surface->light[3 * i] > 0.0f || surface->light[3 * i + 1] > 0.0f ||
					 surface->light[3 * i + 2] > 0.0f;
		static const uint8_t black[1][3] = { { 0, 0, 0 } };
		snprintf(path, sizeof path, "%s/%s_surface.png", dir, name);
		ok = write_image(path, (int)surface->width, (int)surface->height, surface->light, lit, NULL, black,
						 exposure(surface->light, lit, texel_count));
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "can't write %s", path);
	}
	if (ok) {
		/* The panoramas: the backs of faces are purple, rays that leave the
		 * model are dark blue, and in the light's panorama, triangles
		 * without texels are dark green. */
		ViewJob job = { surface, render, texels, tracer, { 0.0f, 0.0f, 0.0f }, radiance, light, kind };
		memcpy(job.eye, interior->floor, sizeof job.eye);
		job.eye[2] += VIEW_ABOVE_FLOOR;
		envmap_parallel_for(VIEW_HEIGHT, jobs, view_row, &job);
		static const uint8_t colours[4][3] = { { 0, 0, 0 }, { 0, 70, 0 }, { 110, 0, 110 }, { 0, 0, 90 } };
		for (size_t i = 0; i < pixel_count; ++i)
			front[i] = kind[i] == VIEW_FRONT || kind[i] == VIEW_NO_TEXELS;
		snprintf(path, sizeof path, "%s/%s_view.png", dir, name);
		ok = write_image(path, VIEW_WIDTH, VIEW_HEIGHT, radiance, front, kind, colours,
						 exposure(radiance, front, pixel_count));
		for (size_t i = 0; ok && i < pixel_count; ++i)
			front[i] = kind[i] == VIEW_FRONT;
		if (ok) {
			snprintf(path, sizeof path, "%s/%s_light.png", dir, name);
			ok = write_image(path, VIEW_WIDTH, VIEW_HEIGHT, light, front, kind, colours,
							 exposure(light, front, pixel_count));
		}
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "can't write %s", path);
	}
	free(lit);
	free(light);
	free(radiance);
	free(kind);
	free(front);
	return ok;
}

/* Writes <name>_probes.png, with the six faces of each probe in a row, and
 * <name>_grid.png, with the mean light of the grid: one block per layer,
 * from the bottom up. Each grid point is a square of GRID_PIXEL pixels,
 * purple when it is inside geometry. */
static bool write_probe_debug(const InteriorProbes* probes, const char* dir, const char* name) {
	char path[4096];
	const int size = probes->size, count = (int)probes->layout.probe_count;
	const size_t face = (size_t)size * size;
	const int width = 6 * size, height = count * size;
	float* rgb = malloc((size_t)width * height * 3 * sizeof *rgb);
	uint8_t* use = malloc((size_t)width * height);
	bool ok = rgb && use;
	if (ok) {
		for (int k = 0; k < count; ++k)
			for (int f = 0; f < 6; ++f)
				for (int y = 0; y < size; ++y)
					memcpy(&rgb[3 * ((size_t)(k * size + y) * width + (size_t)f * size)],
						   &probes->faces[3 * ((6 * (size_t)k + f) * face + (size_t)y * size)],
						   (size_t)size * 3 * sizeof *rgb);
		memset(use, 1, (size_t)width * height);
		static const uint8_t black[1][3] = { { 0, 0, 0 } };
		snprintf(path, sizeof path, "%s/%s_probes.png", dir, name);
		ok = write_image(path, width, height, rgb, use, NULL, black,
						 exposure(rgb, use, (size_t)width * height));
	}
	free(rgb);
	free(use);
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "can't write %s", path);
		return false;
	}

	enum { GRID_PIXEL = 4 };

	const uint32_t* r = probes->layout.grid_resolution;
	const uint32_t columns = (uint32_t)ceil(sqrt((double)r[2]));
	const uint32_t rows = (r[2] + columns - 1) / columns;
	const int grid_width = (int)(columns * (r[0] + 1) * GRID_PIXEL);
	const int grid_height = (int)(rows * (r[1] + 1) * GRID_PIXEL);
	const size_t pixels = (size_t)grid_width * grid_height;
	rgb = calloc(pixels * 3, sizeof *rgb);
	use = calloc(pixels, 1);
	uint8_t* kind = calloc(pixels, 1);
	ok = rgb && use && kind;
	for (uint32_t j = 0; ok && j < probes->grid_count; ++j) {
		const uint32_t x = j % r[0], y = j / r[0] % r[1], z = j / (r[0] * r[1]);
		/* Image rows go down, and the grid's y goes up. */
		const uint32_t left = (z % columns) * (r[0] + 1) + x,
					   top = (z / columns) * (r[1] + 1) + (r[1] - 1 - y);
		for (int dy = 0; dy < GRID_PIXEL; ++dy)
			for (int dx = 0; dx < GRID_PIXEL; ++dx) {
				const size_t at = (size_t)(top * GRID_PIXEL + dy) * grid_width + left * GRID_PIXEL + dx;
				memcpy(&rgb[3 * at], probes->grid_light[j][6], 3 * sizeof *rgb);
				use[at] = !probes->grid_invalid[j];
				kind[at] = probes->grid_invalid[j] ? 1 : 2;
			}
	}
	if (ok) {
		static const uint8_t colours[3][3] = { { 0, 0, 0 }, { 110, 0, 110 }, { 0, 0, 0 } };
		snprintf(path, sizeof path, "%s/%s_grid.png", dir, name);
		ok = write_image(path, grid_width, grid_height, rgb, use, kind, colours, exposure(rgb, use, pixels));
	}
	free(rgb);
	free(use);
	free(kind);
	if (!ok)
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "can't write %s", path);
	return ok;
}

/* ---- A cooked GLB -------------------------------------------------------- */

/* The highest intensity that the game accepts (src/asset/flight_probes.c). */
#define PROBE_MAX_INTENSITY 16.0f
/* GGX samples per texel of the probes' blur. */
#define PROBE_SPECULAR_SAMPLES 1024
/* The floor light: rays straight down from FLOOR_ABOVE metres above the
 * floor point's height, FLOOR_STEP metres apart over the interior's floor
 * plan. A hit counts when it is the front of a face that looks up, within
 * FLOOR_RANGE metres of the floor point's height. */
#define FLOOR_ABOVE 2.0f
#define FLOOR_STEP 2.0f
#define FLOOR_RANGE 1.0f

/* Returns the mean irradiance on the floor, in the game's units (W/m²), at
 * light strength 1, or -1 when no ray finds the floor. */
static double floor_light(const InteriorSurface* surface, const AeronGltfModel* render,
						  const EmissiveTracer* tracer, const Interior* interior) {
	const float down[3] = { 0.0f, 0.0f, -1.0f };
	double sum = 0.0;
	uint32_t hits = 0;
	for (float y = interior->min[1] + 0.5f * FLOOR_STEP; y < interior->max[1]; y += FLOOR_STEP)
		for (float x = interior->min[0] + 0.5f * FLOOR_STEP; x < interior->max[0]; x += FLOOR_STEP) {
			const float origin[3] = { x, y, interior->floor[2] + FLOOR_ABOVE };
			EmissiveHit hit;
			float front[3], rgb[3];
			if (!emissive_trace_closest(tracer, origin, down, FLOOR_ABOVE + FLOOR_RANGE, ~0u, &hit) ||
				hit.distance < FLOOR_ABOVE - FLOOR_RANGE)
				continue;
			emissive_triangle_front(render, hit.triangle, front);
			if (!(front[2] > 0.7f) || !interior_surface_light(surface, &hit, rgb))
				continue;
			sum += PI * emissive_luminance(rgb);
			++hits;
		}
	return hits ? sum / hits : -1.0;
}

/* ---- The reflection plane ------------------------------------------------ */

/* The plane's height is that of the first face straight below a point
 * PLANE_SEARCH metres above the floor point, down to PLANE_SEARCH below it,
 * as in the Blender add-on (floor_below). */
#define PLANE_SEARCH 2.0f
/* Faces within this distance of the plane show the reflection: the floor's
 * own unevenness, as in the add-on (PLANE_DISTANCE). */
#define PLANE_DISTANCE 0.1f
/* A face shows the reflection when the z of its normal is at least this,
 * as in the shader (planar_reflection). */
#define PLANE_FACING 0.9f
/* The floor is sampled with rays straight down, PLANE_STEP metres apart
 * over the interior's floor plan. */
#define PLANE_STEP 0.5f
/* Without a setting, the bake writes a plane when at least
 * PLANE_SMOOTH_SHARE of the floor has a roughness under
 * PLANE_SMOOTH_ROUGHNESS. On a rougher floor, the shader blurs the
 * reflection until it barely shows, but the game still pays for it. */
#define PLANE_SMOOTH_ROUGHNESS 0.4f
#define PLANE_SMOOTH_SHARE 0.1f

/* The floor around the floor point, as the plane would cover it. */
typedef struct FloorScan {
	/* False when no face that looks up lies below the floor point. */
	bool found;
	float height;
	/* The samples on faces that would show the reflection, and those among
	 * them with a roughness under PLANE_SMOOTH_ROUGHNESS. */
	uint32_t samples, smooth;
	double roughness_sum;
	/* The bounds of the samples' centres, in x and y. */
	float min[2], max[2];
	float smooth_min[2], smooth_max[2];
} FloorScan;

/* The roughness that the shader gives the surface at a hit. */
static float hit_roughness(const AeronGltfModel* render, ModelTexels* texels, const EmissiveHit* hit) {
	const uint32_t material = emissive_triangle_material(render, hit->triangle);
	if (material == AERON_GLTF_NO_MATERIAL)
		return 1.0f;
	const AeronGltfMaterial* m = &render->materials[material];
	float uv[2], metal_rough[4];
	hit_uv(render, hit, uv);
	model_texels_sample(texels, m, AERON_GLTF_CHANNEL_METALLIC_ROUGHNESS, uv, metal_rough);
	return fminf(fmaxf(metal_rough[1] * m->roughness_factor, 0.045f), 1.0f);
}

static void grow_bounds(float min[2], float max[2], float x, float y, bool first) {
	min[0] = first ? x : fminf(min[0], x);
	min[1] = first ? y : fminf(min[1], y);
	max[0] = first ? x : fmaxf(max[0], x);
	max[1] = first ? y : fmaxf(max[1], y);
}

static void scan_floor(const AeronGltfModel* render, const EmissiveTracer* tracer, ModelTexels* texels,
					   const Interior* interior, FloorScan* scan) {
	memset(scan, 0, sizeof *scan);
	const float down[3] = { 0.0f, 0.0f, -1.0f };
	const float start[3] = { interior->floor[0], interior->floor[1], interior->floor[2] + PLANE_SEARCH };
	EmissiveHit hit;
	float front[3];
	if (!emissive_trace_closest(tracer, start, down, 2.0f * PLANE_SEARCH, ~0u, &hit))
		return;
	emissive_triangle_front(render, hit.triangle, front);
	if (front[2] < PLANE_FACING)
		return;
	scan->found = true;
	scan->height = start[2] - hit.distance;
	for (float y = interior->min[1] + 0.5f * PLANE_STEP; y < interior->max[1]; y += PLANE_STEP)
		for (float x = interior->min[0] + 0.5f * PLANE_STEP; x < interior->max[0]; x += PLANE_STEP) {
			const float origin[3] = { x, y, scan->height + PLANE_SEARCH };
			if (!emissive_trace_closest(tracer, origin, down, PLANE_SEARCH + PLANE_DISTANCE, ~0u, &hit) ||
				hit.distance < PLANE_SEARCH - PLANE_DISTANCE)
				continue;
			emissive_triangle_front(render, hit.triangle, front);
			if (front[2] < PLANE_FACING)
				continue;
			const float roughness = hit_roughness(render, texels, &hit);
			grow_bounds(scan->min, scan->max, x, y, scan->samples == 0);
			++scan->samples;
			scan->roughness_sum += roughness;
			if (roughness < PLANE_SMOOTH_ROUGHNESS) {
				grow_bounds(scan->smooth_min, scan->smooth_max, x, y, scan->smooth == 0);
				++scan->smooth;
			}
		}
}

/* Chooses the reflection plane. Without a setting, a smooth enough floor
 * gets one. The plane covers the smooth part of the floor, or the whole
 * floor when a setting turns it on over a rough floor. Returns false when
 * there is no plane. */
static bool choose_plane(const FloorScan* scan, InteriorFloorReflection setting,
						 AeronFlightReflectionPlane* plane) {
	if (!scan->found || !scan->samples || setting == INTERIOR_FLOOR_REFLECTION_OFF)
		return false;
	if (setting == INTERIOR_FLOOR_REFLECTION_AUTO && scan->smooth < PLANE_SMOOTH_SHARE * scan->samples)
		return false;
	const float* min = scan->smooth ? scan->smooth_min : scan->min;
	const float* max = scan->smooth ? scan->smooth_max : scan->max;
	for (int a = 0; a < 2; ++a) {
		plane->center[a] = 0.5f * (min[a] + max[a]);
		plane->size[a] = max[a] - min[a] + PLANE_STEP;
	}
	plane->center[2] = scan->height;
	plane->distance = PLANE_DISTANCE;
	return true;
}

/* ---- Writing ------------------------------------------------------------- */

/* Blurs and compresses the probes, and puts them and the reflection plane
 * (or no plane, when `plane` is NULL) in the GLB. */
static bool write_probes(const InteriorProbes* probes, const AeronFlightReflectionPlane* plane,
						 const uint8_t* glb, size_t size, int jobs, uint8_t** out, size_t* out_size) {
	const uint32_t face_count = 6 * probes->layout.probe_count;
	const float** faces = malloc((face_count + 1) * sizeof *faces);
	if (!faces) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		return false;
	}
	for (uint32_t f = 0; f < face_count; ++f)
		faces[f] = probes->faces + (size_t)f * probes->size * probes->size * 3;
	const EnvBakeProbesInput input = {
		.layout = &probes->layout,
		.probe_faces = faces,
		.grid_light = (const float (*)[7][3])probes->grid_light,
		.grid_invalid = probes->grid_invalid,
		.size = probes->size,
		.specular_samples = PROBE_SPECULAR_SAMPLES,
		.jobs = jobs,
	};
	EnvBakeProbesOutput baked = { 0 };
	bool ok = EnvBake_ProbesFromMemory(&input, &baked) == ENV_BAKE_OK;
	free(faces);
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the probes' blur failed");
		return false;
	}
	const uint8_t* const bytes[3] = { (const uint8_t*)baked.layout, baked.cubes, baked.grid };
	const size_t sizes[3] = { strlen(baked.layout), baked.cubes_size, baked.grid_size };
	char error[512];
	ok = aeron_gltf_cook_replace_probes(glb, size, bytes, sizes, INTERIOR_LIGHT_BAKE_VERSION, plane, out,
										out_size, error, sizeof error);
	if (!ok)
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s", error);
	EnvBake_ProbesFree(&baked);
	return ok;
}

bool interior_light_input_hash(const AeronEmissiveLightGpu* gpu, const uint8_t* glb, size_t size,
							   const char* effects_dir, const InteriorEntry* entry,
							   const AeronEmissiveLightSamples* samples, uint64_t hash[2]) {
	uint8_t* bare = NULL;
	size_t bare_size = 0;
	bool removed = false;
	uint64_t libraries[2] = { 0, 0 };
	char error[256];
	XXH3_state_t* state = XXH3_createState();
	bool ok =
		state && XXH3_128bits_reset(state) == XXH_OK &&
		aeron_gltf_cook_remove_interior_light(glb, size, &bare, &bare_size, &removed, error, sizeof error) &&
		(!effects_dir || emissive_hash_libraries(glb, size, effects_dir, libraries));
	if (ok) {
		/* The settings that change the bake. The light strength only sets
		 * the probes' intensity. */
		/* The samples that the bake takes, with the defaults filled in, so
		 * that a new default changes the hash. */
		const uint32_t light_samples =
			samples && samples->samples ? samples->samples : EMISSIVE_LIGHT_SAMPLES;
		const uint32_t hot_samples =
			samples && samples->hot_samples ? samples->hot_samples : EMISSIVE_LIGHT_HOT_SAMPLES;
		const uint32_t numbers[] = { INTERIOR_LIGHT_BAKE_VERSION,       entry->bake,   entry->has_box,
									 (uint32_t)entry->floor_reflection, light_samples, hot_samples };
		float box[6] = { 0 };
		if (entry->has_box) {
			memcpy(box, entry->box_min, sizeof entry->box_min);
			memcpy(box + 3, entry->box_max, sizeof entry->box_max);
		}
		const uint64_t glb_size = bare_size;
		XXH3_128bits_update(state, numbers, sizeof numbers);
		XXH3_128bits_update(state, box, sizeof box);
		XXH3_128bits_update(state, gpu->denoiser_hash, sizeof gpu->denoiser_hash);
		XXH3_128bits_update(state, libraries, sizeof libraries);
		XXH3_128bits_update(state, &glb_size, sizeof glb_size);
		XXH3_128bits_update(state, bare, bare_size);
		const XXH128_hash_t digest = XXH3_128bits_digest(state);
		hash[0] = digest.low64;
		hash[1] = digest.high64;
	}
	free(bare);
	XXH3_freeState(state);
	return ok;
}

InteriorLightResult interior_light_bake_glb(const uint8_t* glb, size_t size, const char* name,
											const Interior* interior, const InteriorEntry* entry,
											const AeronEmissiveLightSamples* samples, const char* effects_dir,
											int jobs, AeronEmissiveLightGpu* gpu, const char* debug_dir,
											bool force, uint8_t** out, size_t* out_size,
											InteriorLightReport* report) {
	const uint64_t start = Aeron_NowUs();
	*out = NULL;
	*out_size = 0;
	memset(report, 0, sizeof *report);
	jobs = jobs > 0 ? jobs : 1;
	if (!force && aeron_gltf_cook_probe_source(glb, size) == AERON_COOKED_PROBES_OTHER)
		return INTERIOR_LIGHT_KEPT;
	AeronFlightModel model;
	if (!glb_load_uncooked(glb, size, &model)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the model doesn't load", name);
		return INTERIOR_LIGHT_FAILED;
	}
	const AeronGltfModel* render = &model.render;
	const AeronFaceBvhGeometry geometry = {
		.positions = render->vertex_count ? render->vertices[0].pos : NULL,
		.position_stride = sizeof *render->vertices,
		.position_count = render->vertex_count,
		.triangles = render->indices,
		.triangle_stride = 3 * sizeof *render->indices,
		.triangle_count = render->index_count / 3,
	};
	AeronFaceBvh* bvh = NULL;
	EmissiveTracer* tracer = NULL;
	ModelTexels texels;
	model_texels_open(&texels, render);
	InteriorSurface surface = { 0 };
	InteriorProbes probes = { 0 };
	InteriorLightResult result = INTERIOR_LIGHT_FAILED;
	bool ok = render->index_count >= 3;
	if (ok) {
		char error[256];
		if (!model.has_render_data ||
			!AeronFaceBvh_LoadCookedBoxes(model.render_data, model.render_data_size, model.render_mesh_hash,
										  &geometry, &bvh, error, sizeof error))
			bvh = AeronFaceBvh_BuildBoxes(&geometry);
		ok = bvh != NULL;
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: can't build the render BVH", name);
	}
	if (ok) {
		tracer = emissive_trace_create(render, bvh, NULL);
		ok = tracer != NULL;
	}

	InteriorSurfaceReport surface_report;
	if (ok) {
		const InteriorSurfaceInput input = {
			.model = &model,
			.tracer = tracer,
			.interior = interior,
			.texels = &texels,
			.effects_dir = effects_dir,
			.samples = samples ? samples->samples : 0u,
			.hot_samples = samples ? samples->hot_samples : 0u,
			.jobs = jobs,
			.gpu = gpu,
		};
		ok = interior_surface_bake(&input, &surface, &surface_report);
	}
	if (ok && !surface.width) {
		result = INTERIOR_LIGHT_DARK;
		ok = false;
	} else if (ok) {
		ToolLog_Write(
			TOOL_LOG_DETAIL,
			LOG_PREFIX "%s: surface light: %u emitter points; %u triangles in %u charts, %u texels "
					   "of %.0f cm in %u x %u. Emitters %.2f s, xatlas %.2f s, layout %.2f s, light "
					   "step %.2f s (%.0fM rays), bounces %.2f s (%.0fM rays), denoising %.2f s, "
					   "%.1f s in all",
			name, surface_report.emitter_points, surface_report.triangles, surface_report.charts,
			surface_report.texels, 100.0 * surface.texel, surface.width, surface.height,
			surface_report.emitter_seconds, surface_report.xatlas_seconds, surface_report.layout_seconds,
			surface_report.light_seconds, (double)surface_report.light_rays / 1e6,
			surface_report.bounce_seconds, (double)surface_report.bounce_rays / 1e6,
			surface_report.denoise_seconds, surface_report.seconds);
		ok = interior_decode_pages(&texels, render);
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
	}

	float strength = entry->light_strength;
	if (strength > PROBE_MAX_INTENSITY) {
		ToolLog_Write(TOOL_LOG_WARNING,
					  LOG_PREFIX
					  "%s: the light strength %g is above the game's limit, so the probes use %g", name,
					  strength, PROBE_MAX_INTENSITY);
		strength = PROBE_MAX_INTENSITY;
	}
	InteriorProbesReport probes_report;
	if (ok) {
		const InteriorProbesInput input = {
			.model = &model,
			.tracer = tracer,
			.interior = interior,
			.surface = &surface,
			.texels = &texels,
			.intensity = strength,
			.jobs = jobs,
			.gpu = gpu,
		};
		ok = interior_probes_bake(&input, &probes, &probes_report);
	}
	uint64_t step = Aeron_NowUs();
	FloorScan scan = { 0 };
	AeronFlightReflectionPlane plane = { 0 };
	bool has_plane = false;
	if (ok) {
		scan_floor(render, tracer, &texels, interior, &scan);
		has_plane = choose_plane(&scan, entry->floor_reflection, &plane);
	}
	const double plane_seconds = seconds_since(step);
	step = Aeron_NowUs();
	/* An earlier bake goes first. Otherwise the views of its probes, which
	   its lightmap follows, would stay in the file. */
	uint8_t* bare = NULL;
	size_t bare_size = 0;
	if (ok) {
		bool removed = false;
		char error[256];
		ok = aeron_gltf_cook_remove_interior_light(glb, size, &bare, &bare_size, &removed, error,
												   sizeof error);
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the earlier bake can't be removed: %s", name,
						  error);
	}
	if (ok)
		ok = write_probes(&probes, has_plane ? &plane : NULL, bare, bare_size, jobs, out, out_size);
	free(bare);
	bool kept_block = false;
	size_t block_size = 0;
	if (ok && !add_block(surface.block, AeronFaceBvh_MeshHash(&geometry), name, out, out_size, &kept_block,
						 &block_size)) {
		ok = false;
		free(*out);
		*out = NULL;
		*out_size = 0;
	}
	const double write_seconds = seconds_since(step);
	if (ok) {
		result = INTERIOR_LIGHT_BAKED;
		const double floor = floor_light(&surface, render, tracer, interior);
		ToolLog_Write(
			TOOL_LOG_DETAIL,
			LOG_PREFIX "%s: grid light step %.2f s (%.0fM rays), grid rays %.2f s (%.0fM), probe rays "
					   "%.2f s (%.0fM), floor scan %.2f s, blur and writing %.2f s",
			name, probes_report.direct_seconds, (double)probes_report.direct_rays / 1e6,
			probes_report.grid_seconds, (double)probes_report.grid_rays / 1e6, probes_report.probe_seconds,
			(double)probes_report.probe_rays / 1e6, plane_seconds, write_seconds);
		if (scan.samples)
			ToolLog_Write(TOOL_LOG_DETAIL,
						  LOG_PREFIX "%s: floor at %.2f m: %.0f m² that can show a reflection, %.0f%% of it "
									 "with a roughness under %.2g, mean roughness %.2f",
						  name, scan.height, scan.samples * PLANE_STEP * PLANE_STEP,
						  100.0 * scan.smooth / scan.samples, PLANE_SMOOTH_ROUGHNESS,
						  scan.roughness_sum / scan.samples);
		const float* box_min = interior->min;
		const float* box_max = interior->max;
		char floor_text[64] = "no floor found";
		if (floor >= 0.0)
			snprintf(floor_text, sizeof floor_text, "floor light %.0f W/m²", floor * strength);
		char plane_text[96];
		if (has_plane)
			snprintf(plane_text, sizeof plane_text, "reflection plane %.0f x %.0f m", plane.size[0],
					 plane.size[1]);
		else if (entry->floor_reflection == INTERIOR_FLOOR_REFLECTION_OFF)
			snprintf(plane_text, sizeof plane_text, "no reflection plane (off in the settings)");
		else if (!scan.samples)
			snprintf(plane_text, sizeof plane_text, "no reflection plane (no floor below the floor point)");
		else
			snprintf(plane_text, sizeof plane_text, "no reflection plane (%.0f%% of the floor is smooth)",
					 100.0 * scan.smooth / scan.samples);
		char lightmap_text[96] = "no lightmap (the model keeps its emissive light block)";
		if (!kept_block)
			snprintf(lightmap_text, sizeof lightmap_text, "lightmap of %.2fM texels of %.0f cm (%.1f MiB)",
					 (double)surface_report.texels / 1e6, 100.0 * surface.texel, block_size / 1048576.0);
		report->seconds = seconds_since(start);
		snprintf(report->summary, sizeof report->summary,
				 "interior %.0f x %.0f x %.0f m, %u grid points (%u inside walls), %u probes, %s, %s at "
				 "strength %g, %s",
				 box_max[0] - box_min[0], box_max[1] - box_min[1], box_max[2] - box_min[2],
				 probes_report.grid_points, probes_report.grid_invalid, probes_report.probes, lightmap_text,
				 floor_text, strength, plane_text);
	}
	if (ok && debug_dir)
		ok = write_debug(&surface, render, &texels, tracer, interior, debug_dir, name, jobs) &&
			 write_probe_debug(&probes, debug_dir, name);
	if (!ok && result == INTERIOR_LIGHT_BAKED) {
		result = INTERIOR_LIGHT_FAILED;
		free(*out);
		*out = NULL;
		*out_size = 0;
	}
	interior_probes_free(&probes);
	interior_surface_free(&surface);
	emissive_trace_free(tracer);
	AeronFaceBvh_Free(bvh);
	model_texels_close(&texels);
	Aeron_FlightModelFree(&model);
	return result;
}
