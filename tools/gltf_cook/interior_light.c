#include "interior_light.h"

#include "cooked_glb.h"
#include "emissive_light_bake.h"
#include "emissive_light_charts.h"
#include "emissive_light_emitters.h"
#include "emissive_light_lightmap.h"
#include "emissive_light_model.h"
#include "envmap.h"
#include "png_write.h"

#include "aeron/collision/face_bvh.h"
#include "aeron/time.h"
#include "tool_log.h"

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
/* The light step's samples per texel, and the passes of the bounce. Against
 * 1024 samples, 256 leave an error of 1 to 5% of the light, and 128 an
 * error of 1.5 to 7%. A third pass adds less than 0.1% of the light. */
#define SURFACE_SAMPLES 256u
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
	EmissiveEmitters emitters = { 0 };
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
	ok = emissive_emitters_build(&emitter_input, &emitters);
	report->emitter_seconds = seconds_since(step);
	if (!ok)
		goto done;
	report->emitter_points = emitters.point_count;
	if (!emitters.count)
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
	EmissiveLightmapInput map_input = {
		.render = render,
		.tracer = in->tracer,
		.emitters = &emitters,
		.parts = parts,
		.scales = scales,
		.texels = in->texels,
		.reach_all = true,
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

	/* The light. */
	out->light = malloc(((size_t)light.width * light.height * 3 + 1) * sizeof *out->light);
	ok = out->light != NULL;
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	EmissiveLightmapReport light_report = { 0 };
	step = Aeron_NowUs();
	ok = emissive_lightmap_bake_rgb(map, &light, in->samples ? in->samples : SURFACE_SAMPLES,
									in->bounces ? in->bounces : SURFACE_BOUNCES, out->light, &light_report);
	report->light_seconds = seconds_since(step) - light_report.bounce_seconds - light_report.denoise_seconds;
	report->bounce_seconds = light_report.bounce_seconds;
	report->denoise_seconds = light_report.denoise_seconds;
	report->light_rays = light_report.rays;
	report->bounce_rays = light_report.bounce_rays;
	if (!ok)
		goto done;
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
	emissive_emitters_free(&emitters);
	free(parts);
	free(scales);
	report->seconds = seconds_since(start);
	return ok;
}

void interior_surface_free(InteriorSurface* surface) {
	free(surface->corner_uvs);
	free(surface->light);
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

void interior_surface_radiance(const InteriorSurface* s, const AeronGltfModel* render, ModelTexels* texels,
							   const EmissiveHit* hit, float rgb[3]) {
	rgb[0] = rgb[1] = rgb[2] = 0.0f;
	const uint32_t t = hit->triangle;
	const uint32_t material = emissive_triangle_material(render, t);
	if (material == AERON_GLTF_NO_MATERIAL)
		return;
	const AeronGltfMaterial* m = &render->materials[material];
	const float w[3] = { 1.0f - hit->u - hit->v, hit->u, hit->v };
	float uv[2] = { 0.0f, 0.0f };
	for (uint32_t c = 0; c < 3; ++c)
		for (int a = 0; a < 2; ++a)
			uv[a] += w[c] * emissive_corner(render, t, c)->uv[a];
	float emission[4];
	model_texels_sample(texels, m, AERON_GLTF_CHANNEL_EMISSIVE, uv, emission);
	for (int c = 0; c < 3; ++c)
		rgb[c] = m->emissive_factor[c] * emission[c] * m->emissive_strength;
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
		interior_surface_radiance(job->surface, job->render, job->texels, &hit, rgb);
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

/* ---- A cooked GLB -------------------------------------------------------- */

bool interior_light_surface_glb(const uint8_t* glb, size_t size, const char* name, const Interior* interior,
								const char* effects_dir, int jobs, AeronEmissiveLightGpu* gpu,
								const char* debug_dir) {
	AeronFlightModel model;
	if (!glb_load_uncooked(glb, size, &model)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the model doesn't load", name);
		return false;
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
	InteriorSurfaceReport report;
	if (ok) {
		const InteriorSurfaceInput input = {
			.model = &model,
			.tracer = tracer,
			.interior = interior,
			.texels = &texels,
			.effects_dir = effects_dir,
			.jobs = jobs > 0 ? jobs : 1,
			.gpu = gpu,
		};
		ok = interior_surface_bake(&input, &surface, &report);
	}
	if (ok && !surface.width)
		ToolLog_Write(TOOL_LOG_INFO, LOG_PREFIX "%s: no emissive surface lights the interior", name);
	else if (ok)
		ToolLog_Write(TOOL_LOG_INFO,
					  LOG_PREFIX
					  "%s: %u emitter points; %u triangles in %u charts, %u texels of %.0f cm in "
					  "%u x %u. Emitters %.2f s, xatlas %.2f s, layout %.2f s, light step %.2f s "
					  "(%.0fM rays), %u bounces %.2f s (%.0fM rays), denoising %.2f s, %.1f s in all",
					  name, report.emitter_points, report.triangles, report.charts, report.texels,
					  100.0 * surface.texel, surface.width, surface.height, report.emitter_seconds,
					  report.xatlas_seconds, report.layout_seconds, report.light_seconds,
					  (double)report.light_rays / 1e6, SURFACE_BOUNCES, report.bounce_seconds,
					  (double)report.bounce_rays / 1e6, report.denoise_seconds, report.seconds);
	if (ok && surface.width && debug_dir)
		ok = write_debug(&surface, render, &texels, tracer, interior, debug_dir, name, jobs > 0 ? jobs : 1);
	interior_surface_free(&surface);
	emissive_trace_free(tracer);
	AeronFaceBvh_Free(bvh);
	model_texels_close(&texels);
	Aeron_FlightModelFree(&model);
	return ok;
}
