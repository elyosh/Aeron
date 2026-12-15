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
#include "light_block.h"
#include "light_levels.h"
#include "light_pack.h"
#include "png_write.h"

#include "aeron/asset/flight_emissive_light.h"
#include "aeron/asset/flight_names.h"
#include "aeron/collision/face_bvh.h"
#include "aeron/time.h"
#include "tool_log.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] interior light: "
/* The surface light step also runs for the ship light bake, so its messages
 * start with the name of the bake that runs it. */
#define SURFACE_LOG "[aeron_gltf_cook] %s: "
#define PI 3.14159265358979323846

/* The triangles whose bounds touch the interior's box, grown by this many
 * metres, get texels. The margin covers the walls just outside the box,
 * which the grid and the probes see. */
#define SURFACE_MARGIN 4.0f
/* The texels start at SURFACE_TEXEL metres, or at the caller's floor
 * (InteriorSurfaceInput.texel_floor). They grow by TEXEL_GROWTH until there
 * are at most SURFACE_TEXELS of them, or the caller's number
 * (InteriorSurfaceInput.max_texels), in a lightmap of at most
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

/* Makes the emissive light block that the game reads, from the surface
 * light `rgb` and the sky visibility `sky`. It is a static lightmap
 * (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC), at strength 1, in BC6H.
 * `with_probes` sets the WITH_PROBES flag. Each tile has two entries: its
 * light, then its sky visibility as grey. Without `sky`, the block has no
 * STATIC_SKY flag, and each tile has its light only. `used` marks the texels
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
	AeronFlightEmissiveLight* b = calloc(1, sizeof *b);
	float* values = malloc(((size_t)tiles * per_tile * 3 * count + 1) * sizeof *values);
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
		if (sky)
			b->emitters[1] = b->emitters[0];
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
		b->entry_count = per_tile * tiles;
		b->bc6h_tile_count = per_tile * tiles;
		for (uint32_t i = 0; i < tiles; ++i) {
			AeronFlightEmissiveTile* tile = &b->tiles[i];
			tile->entry_first = per_tile * i;
			tile->entry_count = (uint16_t)per_tile;
			tile->rgb_count = (uint16_t)per_tile;
			tile->bc6h_first = per_tile * i;
			float* v = values + (size_t)i * per_tile * 3 * count;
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
					if (sky)
						s[c * count + k] = fminf(fmaxf(sky[at], 0.0f), 1.0f);
				}
		}
		/* The game puts the light and the sky visibility in the two halves
		 * of one texture, with empty rows between them. A triangle with a
		 * corner less than half a texel from the first or the last row of
		 * the lightmap would also read those empty rows, and be too dark
		 * there. The packer keeps the corners half a texel inside the
		 * lightmap, and their 16-bit UVs move them by at most 0.02 texels,
		 * so this check allows 0.45. */
		const float inside = 0.45f;
		float lowest = INFINITY, highest = -INFINITY;
		for (uint32_t c = 0; c < light->corner_count; ++c) {
			if (light->corner_uvs[c] == AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV)
				continue;
			const float y = (float)(light->corner_uvs[c] >> 16) / 65535.0f * (float)light->height;
			lowest = fminf(lowest, y);
			highest = fmaxf(highest, y);
		}
		if (sky && (lowest < inside || highest > (float)light->height - inside))
			ToolLog_Write(TOOL_LOG_WARNING,
						  SURFACE_LOG "the triangles' corners go from row %.2f to row %.2f of the "
									  "lightmap's %u, too close to its first or last row: the game reads "
									  "the light and the sky visibility too dark along that row",
						  bake, lowest, highest, light->height);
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

/* The interior light bake marks its block, because the block holds the light
 * of the probes that the bake also writes. The block goes in the bake's
 * light packs beside the probes. */
static const LightBlockKind kBlock = { .marker = LIGHT_BLOCK_INTERIOR_MARKER,
									   .marker_version = INTERIOR_LIGHT_BAKE_VERSION,
									   .pack_part = LIGHT_PACK_LIGHT_BLOCK,
									   .name = "interior light",
									   .needs_probes = true };

/* Tells whether the cooked GLB has an emissive light block from another
 * bake, such as the cockpit bake. The game reads one block per model, so
 * such a model keeps its block and gets no lightmap. */
static bool has_other_block(const uint8_t* glb, size_t size) {
	Glb g = { 0 };
	int root = 0, count = 0;
	int* components = NULL;
	const bool other = glb_parse(glb, size, &g) && glb_flight_hierarchy(g.json, &root, &components, &count) &&
					   light_block_from_other_bake(glb_cooked_extension(g.json, root), kBlock.marker);
	free(components);
	glb_free(&g);
	return other;
}

/* Adds the lightmap's block `block` to the model in *glb, which must have
 * this bake's probes already. Returns NULL, or what went wrong. */
static const char* add_block(const uint8_t* block, size_t block_size, uint64_t mesh_hash, uint8_t** glb,
							 size_t* size) {
	Glb g = { 0 };
	int root = 0, count = 0;
	int* components = NULL;
	uint8_t* out = NULL;
	size_t out_size = 0;
	const char* problem =
		glb_parse(*glb, *size, &g) && glb_flight_hierarchy(g.json, &root, &components, &count)
			? light_block_add(&g, root, &kBlock, block, block_size, mesh_hash, &out, &out_size)
			: "the model with its new probes can't be read";
	if (!problem) {
		free(*glb);
		*glb = out;
		*size = out_size;
	}
	free(components);
	glb_free(&g);
	return problem;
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
		ok = !levels.count || light_levels_fill(&levels, packing.triangle_chart, &light, out->light, out->sky,
												&used, &filled);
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
		interior_surface_free(out);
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

void interior_surface_free(InteriorSurface* surface) {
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

void interior_surface_log(const char* bake, const char* name, const InteriorSurface* surface,
						  const InteriorSurfaceReport* report) {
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
				 l == 0 ? "" : l + 1 == report->level_count ? " and " : ", ", report->level_triangles[l]);
	ToolLog_Write(TOOL_LOG_DETAIL,
				  SURFACE_LOG "%s: %u lower level%s of detail of %s triangles. %u texels that only these "
							  "levels read got the nearest value of their chart (%u new tiles). %u texels "
							  "that they read belong to another chart and keep its value. Levels %.2f s",
				  bake, name, report->level_count, report->level_count == 1 ? "" : "s", triangles,
				  report->level_texels, report->level_tiles, report->level_shared_texels,
				  report->level_seconds);
}

bool interior_surface_write_images(const InteriorSurface* surface, const char* bake, const char* dir,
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
		ok = write_image(path, (int)surface->width, (int)surface->height, surface->light, lit, NULL, black,
						 exposure(surface->light, lit, texel_count));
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

static bool write_debug(const InteriorSurface* surface, const AeronGltfModel* render, ModelTexels* texels,
						const EmissiveTracer* tracer, const Interior* interior, const char* dir,
						const char* name, int jobs) {
	char path[4096];
	const size_t pixel_count = (size_t)VIEW_WIDTH * VIEW_HEIGHT;
	float* radiance = malloc(pixel_count * 3 * sizeof *radiance);
	float* light = malloc(pixel_count * 3 * sizeof *light);
	uint8_t* kind = malloc(pixel_count);
	uint8_t* front = malloc(pixel_count);
	bool ok = radiance && light && kind && front && interior_decode_pages(texels, render) &&
			  interior_surface_write_images(surface, "interior light", dir, name);
	if (ok) {
		/* The panoramas: the backs of faces are purple, rays that leave the
		 * model are dark blue, and in the light's panorama, triangles
		 * without texels are dark green. */
		ViewJob job = { surface, render, texels, tracer, { 0.0f, 0.0f, 0.0f }, radiance, light, kind };
		if (interior->has_floor) {
			memcpy(job.eye, interior->floor, sizeof job.eye);
			job.eye[2] += VIEW_ABOVE_FLOOR;
		} else {
			for (int a = 0; a < 3; ++a)
				job.eye[a] = 0.5f * (interior->min[a] + interior->max[a]);
		}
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

/* The game accepts no intensity above this. */
#define PROBE_MAX_INTENSITY AERON_FLIGHT_PROBE_MAX_INTENSITY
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

/* axis_mean_radiance takes this many samples along the axis. */
#define AXIS_SAMPLES 256

/* Returns the mean radiance along a tunnel's axis, in the game's units
 * (W/m²/sr), at light strength 1. The axis is the line between the model's
 * first two acceleration_end hardpoints, where the game joins the tunnel's
 * segments. Ships fly along it, so this is the light that they get. Each
 * sample reads the grid point nearest to it, and the points inside geometry
 * don't count. The mean of the whole grid would be too high: it has many
 * points behind the pipes, next to the lit panels. Returns -1 when the
 * model has fewer than two such hardpoints, or when no sample counts. */
static double axis_mean_radiance(const AeronFlightModel* model, const InteriorProbes* probes) {
	const int type = Aeron_FlightNameFind(AERON_FLIGHT_HARDPOINT_TYPES, "acceleration_end");
	float ends[2][3];
	uint32_t found = 0;
	for (uint32_t c = 0; c < model->component_count && found < 2; ++c) {
		const AeronFlightComponent* component = &model->components[c];
		for (uint32_t h = 0; h < component->hardpoint_count && found < 2; ++h) {
			const AeronFlightHardpoint* hardpoint = &component->hardpoints[h];
			if (hardpoint->type != type)
				continue;
			ends[found][0] = hardpoint->position.x;
			ends[found][1] = hardpoint->position.y;
			ends[found][2] = hardpoint->position.z;
			++found;
		}
	}
	if (found < 2)
		return -1.0;
	const AeronFlightProbeLayout* layout = &probes->layout;
	const uint32_t* r = layout->grid_resolution;
	double sum = 0.0;
	uint32_t count = 0;
	for (int k = 0; k < AXIS_SAMPLES; ++k) {
		const float t = ((float)k + 0.5f) / AXIS_SAMPLES;
		uint32_t at[3];
		for (int a = 0; a < 3; ++a) {
			/* Point i of the grid is at (i + 1) / (resolution + 1) of the box. */
			const float p = ends[0][a] + t * (ends[1][a] - ends[0][a]);
			const float low = layout->grid_center[a] - 0.5f * layout->grid_size[a];
			const long i = lrintf((p - low) / layout->grid_size[a] * (float)(r[a] + 1)) - 1;
			at[a] = i < 0 ? 0u : i >= (long)r[a] ? r[a] - 1 : (uint32_t)i;
		}
		const size_t j = ((size_t)at[2] * r[1] + at[1]) * r[0] + at[0];
		if (probes->grid_invalid[j])
			continue;
		sum += emissive_luminance(probes->grid_light[j][6]);
		++count;
	}
	return count ? sum / count : -1.0;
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

/* What a bake writes into a model. A light pack holds the same parts
 * (light_pack.h). */
typedef struct InteriorParts {
	/* The text of bake.json, then probes.ktx2 and grid.ktx2. */
	const uint8_t* probes[3];
	size_t probe_sizes[3];
	/* The reflection plane, or NULL for a model that gets none. */
	const AeronFlightReflectionPlane* plane;
	/* The lightmap's block, or NULL for a model that keeps the block of
	 * another bake. */
	const uint8_t* block;
	size_t block_size;
} InteriorParts;

/* Writes a bake's parts into the cooked GLB `glb`, in place of an earlier
 * bake's. `mesh_hash` is the hash of the model's render triangles, which
 * the block's reference records. The bake and interior_light_attach both
 * end with this call, so a model that gets its light from a pack is
 * identical to a model that was baked. On success, the caller frees *out.
 * On failure, `error` says why. */
static bool write_parts(const uint8_t* glb, size_t size, const InteriorParts* parts, uint64_t mesh_hash,
						uint8_t** out, size_t* out_size, char* error, size_t error_size) {
	uint8_t* bare = NULL;
	size_t bare_size = 0;
	bool removed = false;
	*out = NULL;
	*out_size = 0;
	/* An earlier bake goes first. Otherwise the views of its probes, which
	   its lightmap follows, would stay in the file. */
	bool ok =
		aeron_gltf_cook_remove_interior_light(glb, size, &bare, &bare_size, &removed, error, error_size) &&
		aeron_gltf_cook_replace_probes(bare, bare_size, parts->probes, parts->probe_sizes,
									   INTERIOR_LIGHT_BAKE_VERSION, parts->plane, out, out_size, error,
									   error_size);
	free(bare);
	const char* problem =
		ok && parts->block ? add_block(parts->block, parts->block_size, mesh_hash, out, out_size) : NULL;
	if (problem) {
		snprintf(error, error_size, "%s", problem);
		free(*out);
		*out = NULL;
		*out_size = 0;
		ok = false;
	}
	return ok;
}

/* Blurs and compresses the probes into `baked`, which the caller frees
 * with EnvBake_ProbesFree. */
static bool blur_probes(const InteriorProbes* probes, int jobs, EnvBakeProbesOutput* baked) {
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
	const bool ok = EnvBake_ProbesFromMemory(&input, baked) == ENV_BAKE_OK;
	free(faces);
	if (!ok)
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the probes' blur failed");
	return ok;
}

bool interior_light_input_hash(const uint64_t denoiser_hash[2], const uint8_t* glb, size_t size,
							   const char* effects_dir, const InteriorEntry* entry,
							   const AeronEmissiveLightSamples* samples, uint64_t hash[2]) {
	uint8_t* bare = NULL;
	size_t bare_size = 0;
	bool removed = false;
	uint64_t libraries[2] = { 0, 0 };
	char error[256];
	XXH3_state_t* state = XXH3_createState();
	uint64_t source[2];
	const bool has_source = glb_bytes_source_hash(glb, size, source);
	bool ok = state && XXH3_128bits_reset(state) == XXH_OK &&
			  (has_source || (aeron_gltf_cook_remove_interior_light(glb, size, &bare, &bare_size, &removed,
																	error, sizeof error) &&
							  (!effects_dir || emissive_hash_libraries(glb, size, effects_dir, libraries))));
	if (ok) {
		/* The settings that change the bake. The light strength only sets
		 * the probes' intensity. */
		/* The samples that the bake takes, with the defaults filled in, so
		 * that a new default changes the hash. */
		const uint32_t light_samples =
			samples && samples->samples ? samples->samples : EMISSIVE_LIGHT_SAMPLES;
		const uint32_t hot_samples =
			samples && samples->hot_samples ? samples->hot_samples : EMISSIVE_LIGHT_HOT_SAMPLES;
		/* A tunnel has no floor reflection, so the setting doesn't change
		 * its key. */
		const uint32_t floor_reflection =
			entry->tunnel ? (uint32_t)INTERIOR_FLOOR_REFLECTION_AUTO : (uint32_t)entry->floor_reflection;
		const uint32_t numbers[] = { INTERIOR_LIGHT_BAKE_VERSION,
									 entry->bake,
									 entry->has_box,
									 floor_reflection,
									 light_samples,
									 hot_samples,
									 has_source };
		/* Only a tunnel's key includes these, so the other models keep the
		 * keys they had before tunnels were baked. */
		const uint32_t tunnel[] = { 1u, INTERIOR_LIGHT_TUNNEL_VERSION };
		float box[6] = { 0 };
		if (entry->has_box) {
			memcpy(box, entry->box_min, sizeof entry->box_min);
			memcpy(box + 3, entry->box_max, sizeof entry->box_max);
		}
		const uint64_t glb_size = bare_size;
		XXH3_128bits_update(state, numbers, sizeof numbers);
		if (entry->tunnel)
			XXH3_128bits_update(state, tunnel, sizeof tunnel);
		XXH3_128bits_update(state, box, sizeof box);
		XXH3_128bits_update(state, denoiser_hash, 2 * sizeof *denoiser_hash);
		if (has_source) {
			XXH3_128bits_update(state, source, sizeof source);
		} else {
			XXH3_128bits_update(state, libraries, sizeof libraries);
			XXH3_128bits_update(state, &glb_size, sizeof glb_size);
			XXH3_128bits_update(state, bare, bare_size);
		}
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
	const AeronFaceBvhGeometry geometry = light_block_render_geometry(&model);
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
			.sky_visibility = !entry->tunnel,
			.with_probes = true,
			.bake = "interior light",
			.jobs = jobs,
			.gpu = gpu,
		};
		ok = interior_surface_bake(&input, &surface, &surface_report);
	}
	if (ok && !surface.width) {
		result = INTERIOR_LIGHT_DARK;
		ok = false;
	} else if (ok) {
		interior_surface_log("interior light", name, &surface, &surface_report);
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
	/* The plane lies on the floor below the floor point, which a tunnel
	 * doesn't have. */
	if (ok && interior->has_floor) {
		scan_floor(render, tracer, &texels, interior, &scan);
		has_plane = choose_plane(&scan, entry->floor_reflection, &plane);
	}
	const double plane_seconds = seconds_since(step);
	step = Aeron_NowUs();
	EnvBakeProbesOutput baked = { 0 };
	uint8_t* block = NULL;
	size_t block_size = 0;
	const bool kept_block = ok && has_other_block(glb, size);
	if (kept_block)
		ToolLog_Write(TOOL_LOG_WARNING,
					  LOG_PREFIX "%s: the model already has an emissive light block from another bake, so it "
								 "keeps it and gets no lightmap",
					  name);
	ok = ok && blur_probes(&probes, jobs, &baked);
	if (ok && !kept_block && !aeron_emissive_light_write(surface.block, &block, &block_size)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		ok = false;
	}
	if (ok) {
		const InteriorParts parts = {
			.probes = { (const uint8_t*)baked.layout, baked.cubes, baked.grid },
			.probe_sizes = { strlen(baked.layout), baked.cubes_size, baked.grid_size },
			.plane = has_plane ? &plane : NULL,
			.block = block,
			.block_size = block_size,
		};
		char error[512];
		ok = write_parts(glb, size, &parts, AeronFaceBvh_MeshHash(&geometry), out, out_size, error,
						 sizeof error);
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: %s", name, error);
	}
	EnvBake_ProbesFree(&baked);
	free(block);
	const double write_seconds = seconds_since(step);
	if (ok) {
		result = INTERIOR_LIGHT_BAKED;
		const double floor = interior->has_floor ? floor_light(&surface, render, tracer, interior) : -1.0;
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
		/* A tunnel has no floor to measure. Its log line gives the light on
		 * its axis instead, which is the value to tune its light strength
		 * with. */
		char floor_text[64] = "no floor found";
		const double axis = interior->has_floor ? -1.0 : axis_mean_radiance(&model, &probes);
		if (floor >= 0.0)
			snprintf(floor_text, sizeof floor_text, "floor light %.0f W/m²", floor * strength);
		else if (axis >= 0.0)
			snprintf(floor_text, sizeof floor_text, "light on the axis %.2f W/m²/sr", axis * strength);
		else if (!interior->has_floor)
			snprintf(floor_text, sizeof floor_text, "no axis to measure the light on");
		char plane_text[96];
		if (!interior->has_floor)
			snprintf(plane_text, sizeof plane_text, "no reflection plane (a tunnel has none)");
		else if (has_plane)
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

/* ---- Light packs --------------------------------------------------------- */

/* The reflection plane's part holds its six values as 32-bit floats: the
 * centre, the size and the distance. */
#define PLANE_PART_SIZE (6 * sizeof(float))

bool interior_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2], uint8_t** pack,
							size_t* pack_size, char* error, size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int count = 0, root = 0;
	cJSON* layout = NULL;
	char* layout_text = NULL;
	AeronFlightReflectionPlane plane;
	bool has_plane = false;
	bool ok = false;
	*pack = NULL;
	*pack_size = 0;
	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &count)) {
		snprintf(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
		goto done;
	}
	const cJSON* cooked = glb_cooked_extension(g.json, root);
	const cJSON* probe_data = cJSON_GetObjectItemCaseSensitive(cooked, "probeData");
	const cJSON* block = cJSON_GetObjectItemCaseSensitive(cooked, "emissiveLightData");
	if (!cJSON_GetObjectItemCaseSensitive(probe_data, "interiorLight") ||
		!cJSON_GetObjectItemCaseSensitive(block, "interiorLight")) {
		snprintf(error, error_size,
				 "the model doesn't have the probes and the lightmap of an interior light bake");
		goto done;
	}
	LightPackPart parts[5];
	uint32_t part_count = 4;
	parts[0].id = LIGHT_PACK_PROBES_JSON;
	parts[1].id = LIGHT_PACK_PROBES_KTX2;
	parts[2].id = LIGHT_PACK_GRID_KTX2;
	parts[3].id = LIGHT_PACK_LIGHT_BLOCK;
	/* The layout is probeData without the keys that the cooker adds to
	 * bake.json. Those name buffer views, which differ between models. */
	layout = cJSON_Duplicate(probe_data, true);
	if (layout) {
		static const char* const added[] = { "version", "cubes", "grid", "interiorLight" };
		for (size_t i = 0; i < sizeof added / sizeof *added; ++i)
			cJSON_DeleteItemFromObjectCaseSensitive(layout, added[i]);
		layout_text = cJSON_PrintUnformatted(layout);
	}
	if (!layout_text) {
		snprintf(error, error_size, "out of memory");
		goto done;
	}
	parts[0].bytes = (const uint8_t*)layout_text;
	parts[0].size = strlen(layout_text);
	if (!glb_view_bytes(&g, cJSON_GetObjectItemCaseSensitive(probe_data, "cubes"), &parts[1].bytes,
						&parts[1].size) ||
		!glb_view_bytes(&g, cJSON_GetObjectItemCaseSensitive(probe_data, "grid"), &parts[2].bytes,
						&parts[2].size)) {
		snprintf(error, error_size, "the model's probes aren't inside the file");
		goto done;
	}
	if (!glb_view_bytes(&g, cJSON_GetObjectItemCaseSensitive(block, "bufferView"), &parts[3].bytes,
						&parts[3].size)) {
		snprintf(error, error_size, "the model's lightmap isn't inside the file");
		goto done;
	}
	if (!aeron_gltf_cook_reflection_plane(glb, size, &plane, &has_plane, error, error_size))
		goto done;
	const float plane_values[6] = { plane.center[0], plane.center[1], plane.center[2],
									plane.size[0],   plane.size[1],   plane.distance };
	if (has_plane) {
		LightPackPart* part = &parts[part_count++];
		part->id = LIGHT_PACK_REFLECTION_PLANE;
		part->bytes = (const uint8_t*)plane_values;
		part->size = PLANE_PART_SIZE;
	}
	ok = light_pack_write(key, 0, parts, part_count, pack, pack_size);
	if (!ok)
		snprintf(error, error_size, "out of memory");

done:
	cJSON_free(layout_text);
	cJSON_Delete(layout);
	free(components);
	glb_free(&g);
	return ok;
}

bool interior_light_attach(const uint8_t* glb, size_t size, const uint8_t* pack_bytes, size_t pack_size,
						   const uint64_t* key, uint8_t** out, size_t* out_size, char* error,
						   size_t error_size) {
	LightPack pack;
	*out = NULL;
	*out_size = 0;
	if (!light_pack_read(pack_bytes, pack_size, key, &pack, error, error_size))
		return false;
	const LightPackPart* layout = light_pack_find(&pack, LIGHT_PACK_PROBES_JSON);
	const LightPackPart* cubes = light_pack_find(&pack, LIGHT_PACK_PROBES_KTX2);
	const LightPackPart* grid = light_pack_find(&pack, LIGHT_PACK_GRID_KTX2);
	const LightPackPart* block = light_pack_find(&pack, LIGHT_PACK_LIGHT_BLOCK);
	const LightPackPart* plane_part = light_pack_find(&pack, LIGHT_PACK_REFLECTION_PLANE);
	/* This bake writes the three parts of the probes and the block, and may
	 * write the plane. A pack with another part isn't this bake's. */
	if (!layout || !cubes || !grid || !block || pack.part_count != 4u + (plane_part != NULL) ||
		(plane_part && plane_part->size != PLANE_PART_SIZE)) {
		snprintf(error, error_size, "the pack doesn't come from an interior light bake");
		return false;
	}
	/* The game reads one block per model, and the pack brings one. */
	if (has_other_block(glb, size)) {
		snprintf(error, error_size, "the model already has the light block of another bake");
		return false;
	}
	AeronFlightReflectionPlane plane;
	if (plane_part) {
		float values[6];
		memcpy(values, plane_part->bytes, sizeof values);
		memcpy(plane.center, values, sizeof plane.center);
		memcpy(plane.size, values + 3, sizeof plane.size);
		plane.distance = values[5];
	}
	AeronFlightModel model;
	if (!glb_load_uncooked(glb, size, &model)) {
		snprintf(error, error_size, "the model doesn't load");
		return false;
	}
	const AeronFaceBvhGeometry geometry = light_block_render_geometry(&model);
	const uint64_t mesh_hash = AeronFaceBvh_MeshHash(&geometry);
	Aeron_FlightModelFree(&model);
	const InteriorParts parts = {
		.probes = { layout->bytes, cubes->bytes, grid->bytes },
		.probe_sizes = { layout->size, cubes->size, grid->size },
		.plane = plane_part ? &plane : NULL,
		.block = block->bytes,
		.block_size = block->size,
	};
	char problem[512];
	if (!write_parts(glb, size, &parts, mesh_hash, out, out_size, problem, sizeof problem)) {
		snprintf(error, error_size, "the pack's light doesn't fit the model: %s", problem);
		return false;
	}
	return true;
}
