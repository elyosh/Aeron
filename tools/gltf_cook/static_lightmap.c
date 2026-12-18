#include "static_lightmap.h"

#include "emissive_light_blob.h"
#include "emissive_light_charts.h"
#include "emissive_light_compress.h"
#include "emissive_light_lightmap.h"
#include "emissive_light_model.h"
#include "light_image.h"
#include "light_levels.h"
#include "png_write.h"

#include "aeron/asset/flight_emissive_light.h"
#include "aeron/time.h"
#include "tool_log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The bake runs for the interior light bake and for the ship light bake, so
 * its messages start with the name of the bake that runs it. */
#define SURFACE_LOG "[aeron_gltf_cook] %s: "

/* The triangles whose bounds touch the interior's box, grown by this many
 * metres, get texels. The margin covers the walls just outside the box,
 * which the grid and the probes see. */
#define SURFACE_MARGIN 4.0f
/* The texels start at SURFACE_TEXEL metres, or at the caller's floor
 * (StaticLightmapInput.texel_floor). They grow by TEXEL_GROWTH until there
 * are at most SURFACE_TEXELS of them, or the caller's number
 * (StaticLightmapInput.max_texels), in a lightmap of at most
 * SURFACE_MAX_SIZE x SURFACE_MAX_SIZE, which is the largest lightmap that
 * the game loads. */
#define SURFACE_TEXEL 0.5f
#define SURFACE_TEXELS 1500000u
#define SURFACE_MAX_SIZE AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE
#define TEXEL_GROWTH 1.1f
#define MAX_PACKINGS 40
/* The emitters' points are half of this apart. */
#define POINT_TEXEL 0.5f
/* The passes of the bounce. A third pass adds less than 0.1% of the
 * light. */
#define SURFACE_BOUNCES 2u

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

/* Makes the emissive light block that the game reads, from the surface
 * light `rgb` and the sky visibility `sky`. It is a static lightmap
 * (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC), at strength 1. `with_probes` sets
 * the WITH_PROBES flag. Each tile has two entries: its light in BC6H, then
 * its sky visibility in BC4. Without `sky`, the block has no STATIC_SKY
 * flag, and each tile has its light only. `used` marks the texels
 * that a triangle reads, as emissive_lightmap_used gives them. The block
 * gets a copy of `levels` when they aren't empty. */
static bool make_block(const AeronFlightEmissiveLight* light, const float* rgb, const float* sky,
					   bool with_probes, const uint64_t* used, const LightLevels* levels,
					   const AeronGltfModel* render, float texel, int jobs, const char* bake,
					   AeronFlightEmissiveLight** out) {
	const uint32_t tiles = light->tile_count;
	const uint32_t side = AERON_FLIGHT_EMISSIVE_LIGHT_TILE, count = AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS;
	/* A tile has one entry for its light, and a second one for its sky
	 * visibility when the bake has it. */
	const uint32_t per_tile = sky ? 2u : 1u;
	/* The floats of a tile: 3 per texel for the light, 1 for the sky. */
	const uint32_t tile_values = (sky ? 4u : 3u) * count;
	AeronFlightEmissiveLight* b = calloc(1, sizeof *b);
	float* values = malloc(((size_t)tiles * tile_values + 1) * sizeof *values);
	const float** kept = malloc(((size_t)tiles * per_tile + 1) * sizeof *kept);
	bool ok = b && values && kept;
	if (ok) {
		b->width = light->width;
		b->height = light->height;
		b->texel_size = texel;
		b->tile_count = tiles;
		b->tiles = malloc(((size_t)tiles + 1) * sizeof *b->tiles);
		b->corner_count = light->corner_count;
		b->corner_uvs = malloc(((size_t)light->corner_count + 1) * sizeof *b->corner_uvs);
		b->emitter_count = per_tile;
		b->emitters = calloc(per_tile, sizeof *b->emitters);
		b->entries = malloc(((size_t)tiles * per_tile + 1) * sizeof *b->entries);
		b->frame_count = render->flipbook_frame_count;
		b->frame_rows = malloc(((size_t)b->frame_count + 1) * sizeof *b->frame_rows);
		b->level_corners = malloc(((size_t)levels->corner_count + 1) * sizeof *b->level_corners);
		ok = b->tiles && b->corner_uvs && b->emitters && b->entries && b->frame_rows && b->level_corners;
	}
	if (ok) {
		memcpy(b->tiles, light->tiles, (size_t)tiles * sizeof *b->tiles);
		memcpy(b->corner_uvs, light->corner_uvs, (size_t)light->corner_count * sizeof *b->corner_uvs);
		/* Emitter 0 is the light, and emitter 1 is the sky visibility. */
		b->emitters[0] = (AeronFlightEmissiveEmitter) {
			.kind = AERON_FLIGHT_EMISSIVE_STATIC,
			.channels = 3,
			.part = AERON_FLIGHT_EMISSIVE_LIGHT_NO_PART,
			.material = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
			.group = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
			.anim_material = AERON_FLIGHT_EMISSIVE_LIGHT_NONE,
		};
		if (sky) {
			b->emitters[1] = b->emitters[0];
			b->emitters[1].channels = 1;
		}
		for (uint32_t f = 0; f < b->frame_count; ++f)
			b->frame_rows[f] = AERON_FLIGHT_EMISSIVE_LIGHT_NONE;
		b->frame_keys_hash = Aeron_FlightEmissiveLightFrameKeysHash(render);
		b->decode_width = DECODED_PAGES_WIDTH;
		b->flags = AERON_FLIGHT_EMISSIVE_LIGHT_STATIC |
				   (with_probes ? AERON_FLIGHT_EMISSIVE_LIGHT_WITH_PROBES : 0u) |
				   (sky ? AERON_FLIGHT_EMISSIVE_LIGHT_STATIC_SKY : 0u) |
				   (levels->count ? AERON_FLIGHT_EMISSIVE_LIGHT_LEVELS : 0u);
		b->level_count = levels->count;
		memcpy(b->levels, levels->levels, sizeof b->levels);
		b->level_corner_count = levels->corner_count;
		memcpy(b->level_corners, levels->corners, (size_t)levels->corner_count * sizeof *b->level_corners);
		/* Tile i's light is BC6H tile i, and its sky visibility BC4 tile i
		 * (Aeron_FlightEmissiveLightSlot). */
		b->entry_count = per_tile * tiles;
		b->bc6h_tile_count = tiles;
		b->bc4_tile_count = sky ? tiles : 0u;
		for (uint32_t i = 0; i < tiles; ++i) {
			AeronFlightEmissiveTile* tile = &b->tiles[i];
			tile->entry_first = per_tile * i;
			tile->entry_count = (uint16_t)per_tile;
			tile->rgb_count = 1;
			tile->bc6h_first = i;
			float* v = values + (size_t)i * tile_values;
			float* s = v + 3 * count;
			for (uint32_t e = 0; e < per_tile; ++e) {
				b->entries[per_tile * i + e] = (AeronFlightEmissiveEntry) { (uint16_t)e, 0 };
				kept[per_tile * i + e] = e ? s : v;
			}
			for (uint32_t c = 0; c < 3; ++c)
				for (uint32_t k = 0; k < count; ++k) {
					const size_t at =
						(size_t)(tile->y * side + k / side) * light->width + tile->x * side + k % side;
					v[c * count + k] = fmaxf(rgb[3 * at + c], 0.0f);
					if (sky && c == 0)
						s[k] = fminf(fmaxf(sky[at], 0.0f), 1.0f);
				}
		}
		ok = emissive_compress(b, kept, used, jobs);
	}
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

bool static_lightmap_bake(const StaticLightmapInput* in, StaticLightmap* out, StaticLightmapReport* report) {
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
	LightLevels levels = { 0 };
	AeronFlightEmissiveLight light;
	memset(&light, 0, sizeof light);
	bool ok = parts && scales;
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, SURFACE_LOG "out of memory", in->bake);
		goto done;
	}
	if (in->left_out)
		memcpy(parts, in->left_out, per_triangle);
	else
		memset(parts, EMISSIVE_TRACE_NO_PART, per_triangle);

	/* All the emitters of the model, as one, at their average light. */
	uint64_t step = Aeron_NowUs();
	const EmissiveEmitterInput emitter_input = {
		.model = in->model,
		.parts = parts,
		.material_scales = in->material_scales,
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
	/* A model without emitters has no light. Its lightmap then only holds
	 * the sky visibility, which a lightmap that replaces probes can't do:
	 * the game would draw its black light in place of theirs. */
	if (!emitters->count && (!in->sky_visibility || in->with_probes))
		goto done;

	/* The triangles that get texels. Rays go through blended ones. */
	const Interior* interior = in->interior;
	float min[3] = { 0 }, max[3] = { 0 };
	for (int a = 0; interior && a < 3; ++a) {
		min[a] = interior->min[a] - SURFACE_MARGIN;
		max[a] = interior->max[a] + SURFACE_MARGIN;
	}
	double area = 0.0;
	for (uint32_t t = 0; t < triangle_count; ++t) {
		const uint32_t material = emissive_triangle_material(render, t);
		const bool blended = material != AERON_GLTF_NO_MATERIAL &&
							 render->materials[material].alpha_mode == AERON_GLTF_ALPHA_BLEND;
		const bool wanted =
			!blended && parts[t] == EMISSIVE_TRACE_NO_PART && (!interior || touches_box(render, t, min, max));
		scales[t] = wanted ? 0 : EMISSIVE_CHARTS_NO_TEXELS;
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
		ToolLog_Write(TOOL_LOG_ERROR, SURFACE_LOG "out of memory", in->bake);
		goto done;
	}
	const float floor = in->texel_floor > 0.0f ? in->texel_floor : SURFACE_TEXEL;
	const uint32_t max_texels = in->max_texels ? in->max_texels : SURFACE_TEXELS;
	float texel = fmaxf(floor, (float)sqrt(area / max_texels));
	/* The voxels of the interior search, when it ran. */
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
			ToolLog_Write(in->optional ? TOOL_LOG_WARNING : TOOL_LOG_ERROR,
						  SURFACE_LOG "the surface light doesn't fit in %u texels and a lightmap of %u x %u",
						  in->bake, max_texels, SURFACE_MAX_SIZE, SURFACE_MAX_SIZE);
			report->too_large = true;
			ok = false;
			break;
		}
		ok = emissive_charts_pack(charts, texel, &packing, &seconds);
		report->xatlas_seconds += seconds;
		if (!ok)
			break;
		bool fits = packing.width <= SURFACE_MAX_SIZE && packing.height <= SURFACE_MAX_SIZE;
		if (fits) {
			emissive_packing_corner_uvs(&packing, triangle_count, &light);
			map_input.charts = packing.triangle_chart;
			map_input.texel = texel;
			free(light.tiles);
			light.tiles = NULL;
			step = Aeron_NowUs();
			map = emissive_lightmap_layout(&map_input, &light);
			report->layout_seconds += seconds_since(step);
			ok = map != NULL;
			if (!ok) {
				ToolLog_Write(TOOL_LOG_ERROR, SURFACE_LOG "out of memory", in->bake);
				break;
			}
			fits = emissive_lightmap_texel_count(map) <= max_texels;
		}
		ToolLog_Write(TOOL_LOG_DETAIL, SURFACE_LOG "texels of %.1f cm: lightmap %u x %u, %u texels%s",
					  in->bake, 100.0 * texel, packing.width, packing.height,
					  map ? emissive_lightmap_texel_count(map) : 0u,
					  fits  ? ""
					  : map ? ", too many"
							: ", too large");
		if (fits)
			break;
		emissive_lightmap_free(map);
		map = NULL;
		emissive_packing_free(&packing);
		texel *= TEXEL_GROWTH;
	}
	if (!ok)
		goto done;
	/* The levels of detail need the charts as they are packed. */
	if (in->levels) {
		step = Aeron_NowUs();
		ok = light_levels_generate(render, light.corner_uvs, packing.triangle_chart, in->bake, &levels);
		report->level_seconds = seconds_since(step);
		if (!ok) {
			ToolLog_Write(TOOL_LOG_ERROR, SURFACE_LOG "out of memory", in->bake);
			goto done;
		}
	}
	/* Bake the light, and the sky visibility when the caller wants it. */
	out->light = malloc(((size_t)light.width * light.height * 3 + 1) * sizeof *out->light);
	if (in->sky_visibility)
		out->sky = malloc(((size_t)light.width * light.height + 1) * sizeof *out->sky);
	ok = out->light && (out->sky || !in->sky_visibility);
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, SURFACE_LOG "out of memory", in->bake);
		goto done;
	}
	EmissiveLightmapReport light_report = { 0 };
	step = Aeron_NowUs();
	ok = emissive_lightmap_bake_rgb(map, &light, in->samples ? in->samples : EMISSIVE_LIGHT_SAMPLES,
									in->hot_samples, in->bounces ? in->bounces : SURFACE_BOUNCES, out->light,
									out->sky, &light_report);
	report->light_seconds = seconds_since(step) - light_report.bounce_seconds - light_report.sky_seconds -
							light_report.denoise_seconds;
	report->bounce_seconds = light_report.bounce_seconds;
	report->sky_seconds = light_report.sky_seconds;
	report->denoise_seconds = light_report.denoise_seconds;
	report->light_rays = light_report.rays;
	report->bounce_rays = light_report.bounce_rays;
	report->sky_rays = light_report.sky_rays;
	if (!ok)
		goto done;
	uint64_t* used = malloc(((size_t)light.tile_count + 1) * sizeof *used);
	ok = used != NULL;
	LightLevelsFill filled = { 0 };
	if (ok) {
		emissive_lightmap_used(map, &light, used);
		ok = !levels.count ||
			 light_levels_fill(&levels, packing.triangle_chart, &light, out->light, out->sky, &used, &filled);
	}
	if (ok)
		ok = make_block(&light, out->light, out->sky, in->with_probes, used, &levels, render, texel, in->jobs,
						in->bake, &out->block);
	free(used);
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, SURFACE_LOG "out of memory", in->bake);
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
	report->level_count = levels.count;
	for (uint32_t l = 0; l < levels.count; ++l)
		report->level_triangles[l] = levels.levels[l].corner_count / 3;
	report->level_texels = filled.texels;
	report->level_tiles = filled.tiles;
	report->level_shared_texels = filled.shared;

done:
	if (!ok)
		static_lightmap_free(out);
	emissive_lightmap_free(map);
	emissive_packing_free(&packing);
	emissive_charts_free(charts);
	light_levels_free(&levels);
	Aeron_FlightEmissiveLightFree(&light);
	free(parts);
	free(scales);
	report->seconds = seconds_since(start);
	return ok;
}

void static_lightmap_free(StaticLightmap* surface) {
	if (surface->block) {
		Aeron_FlightEmissiveLightFree(surface->block);
		free(surface->block);
	}
	free(surface->corner_uvs);
	free(surface->light);
	free(surface->sky);
	emissive_emitters_free(&surface->emitters);
	memset(surface, 0, sizeof *surface);
}

/* ---- Reading the light --------------------------------------------------- */

/* Reads the surface light at lightmap position (x, y), in texels, with
 * bilinear filtering. */
static void filtered_light(const StaticLightmap* s, float x, float y, float rgb[3]) {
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

bool static_lightmap_light(const StaticLightmap* s, const EmissiveHit* hit, float rgb[3]) {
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

/* ---- The log and the pictures -------------------------------------------- */

void static_lightmap_log(const char* bake, const char* name, const StaticLightmap* surface,
						 const StaticLightmapReport* report) {
	ToolLog_Write(TOOL_LOG_DETAIL,
				  SURFACE_LOG "%s: surface light: %u emitter points; %u triangles in %u charts, %u texels "
							  "of %.0f cm in %u x %u. Emitters %.2f s, xatlas %.2f s, layout %.2f s, light "
							  "step %.2f s (%.0fM rays), bounces %.2f s (%.0fM rays), sky visibility "
							  "%.2f s (%.0fM rays), denoising %.2f s, %.1f s in all",
				  bake, name, report->emitter_points, report->triangles, report->charts, report->texels,
				  100.0 * surface->texel, surface->width, surface->height, report->emitter_seconds,
				  report->xatlas_seconds, report->layout_seconds, report->light_seconds,
				  (double)report->light_rays / 1e6, report->bounce_seconds, (double)report->bounce_rays / 1e6,
				  report->sky_seconds, (double)report->sky_rays / 1e6, report->denoise_seconds,
				  report->seconds);
	if (!report->level_count)
		return;
	char triangles[64] = "";
	for (uint32_t l = 0; l < report->level_count; ++l)
		snprintf(triangles + strlen(triangles), sizeof triangles - strlen(triangles), "%s%u",
				 l == 0                         ? ""
				 : l + 1 == report->level_count ? " and "
												: ", ",
				 report->level_triangles[l]);
	ToolLog_Write(TOOL_LOG_DETAIL,
				  SURFACE_LOG "%s: %u lower level%s of detail of %s triangles. %u texels that only these "
							  "levels read got the nearest value of their chart (%u new tiles). %u texels "
							  "that they read belong to another chart and keep its value. Levels %.2f s",
				  bake, name, report->level_count, report->level_count == 1 ? "" : "s", triangles,
				  report->level_texels, report->level_tiles, report->level_shared_texels,
				  report->level_seconds);
}

bool static_lightmap_write_images(const StaticLightmap* surface, const char* bake, const char* dir,
								  const char* name) {
	char path[4096];
	const size_t texel_count = (size_t)surface->width * surface->height;
	uint8_t* lit = malloc(texel_count + 1);
	bool ok = lit != NULL;
	if (ok) {
		/* The lightmap: texels without light are black. */
		for (size_t i = 0; i < texel_count; ++i)
			lit[i] = surface->light[3 * i] > 0.0f || surface->light[3 * i + 1] > 0.0f ||
					 surface->light[3 * i + 2] > 0.0f;
		static const uint8_t black[1][3] = { { 0, 0, 0 } };
		snprintf(path, sizeof path, "%s/%s_surface.png", dir, name);
		ok = light_image_write(path, (int)surface->width, (int)surface->height, surface->light, lit, NULL,
							   black, light_image_exposure(surface->light, lit, texel_count));
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, SURFACE_LOG "can't write %s", bake, path);
	}
	if (ok && surface->sky) {
		/* The sky visibility's picture is grey: a pixel's value is the sky
		 * visibility times 255, with no tone curve. Texels that no triangle
		 * reads are dark blue. */
		uint8_t* rgba = malloc(texel_count * 4 + 1);
		snprintf(path, sizeof path, "%s/%s_sky.png", dir, name);
		for (size_t i = 0; rgba && i < texel_count; ++i) {
			const float visibility = surface->sky[i];
			const uint8_t grey = (uint8_t)lrintf(255.0f * fminf(fmaxf(visibility, 0.0f), 1.0f));
			rgba[4 * i] = rgba[4 * i + 1] = visibility < 0.0f ? 0 : grey;
			rgba[4 * i + 2] = visibility < 0.0f ? 90 : grey;
			rgba[4 * i + 3] = 255;
		}
		ok = rgba && write_png_rgba(path, (int)surface->width, (int)surface->height, rgba);
		free(rgba);
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, SURFACE_LOG "can't write %s", bake, path);
	}
	free(lit);
	return ok;
}
