#include "emissive_light_bake.h"

#include "effect_library_texels.h"
#include "emissive_light_charts.h"
#include "emissive_light_emitters.h"
#include "emissive_light_lightmap.h"
#include "emissive_light_model.h"
#include "emissive_light_sight.h"
#include "emissive_light_trace.h"

#include "aeron/time.h"
#include "tool_log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] emissive light: "

/* Without an eye, the surfaces whose centre is within this distance of the
 * emitters' bounds get texels. */
#define EMITTER_REACH 1.0f
/* When the eye sees cockpit surfaces in less of its directions, it is
 * probably wrong. */
#define MIN_SURFACE_SHARE 0.25
/* While the lightmap or its data is too large, the base texel size grows by
 * this factor and the charts are packed again. */
#define TEXEL_GROWTH 1.1f
#define MAX_PACKINGS 100
/* The bake's texels of scale 0 are the base size / 2^FINE_LEVELS. Only the
 * triangles near a lamp get them. */
#define FINE_LEVELS 2u
/* The light of a lamp changes over about the distance to the lamp. So a
 * triangle at distance d from the nearest lamp point gets texels of at most
 * d / LIGHT_DETAIL. */
#define LIGHT_DETAIL 4.0f
/* A triangle at distance d from the eye gets texels of at most
 * EYE_DETAIL * d, so that its texels look about as large on screen at any
 * distance: about 9 pixels across in a view 1600 pixels wide. */
#define EYE_DETAIL 0.005f
/* The compressed light can't be larger than this. It only stops a bake that
 * went wrong, such as one with a much too large box: the light of the
 * X-wing's cockpit is about 30 MiB at its finest texels. */
#define MAX_DATA_BYTES (64u << 20)
/* The data estimate counts every emitter whose bound reaches a tile, so it
 * can be several times the baked size. When the estimate is more than this
 * many times the limit, the texels grow without a bake. */
#define MAX_ESTIMATE_RATIO 4u

/* ---- Triangles ----------------------------------------------------------- */

/* The component of the triangle: the component of its mesh-table row, or of
 * the control that the row belongs to. UINT32_MAX when it has none. */
static uint32_t triangle_component(const AeronFlightModel* model, uint32_t triangle) {
	const uint32_t row = (uint32_t)emissive_corner(&model->render, triangle, 0)->component;
	if (row < model->component_count)
		return row;
	if (row - model->component_count < model->control_count)
		return model->controls[row - model->component_count].component;
	return UINT32_MAX;
}

static void triangle_centre(const AeronGltfModel* render, uint32_t triangle, float out[3]) {
	for (int i = 0; i < 3; ++i)
		out[i] =
			(emissive_corner(render, triangle, 0)->pos[i] + emissive_corner(render, triangle, 1)->pos[i] +
			 emissive_corner(render, triangle, 2)->pos[i]) /
			3.0f;
}

static bool inside_box(const float p[3], const float min[3], const float max[3]) {
	return p[0] >= min[0] && p[0] <= max[0] && p[1] >= min[1] && p[1] <= max[1] && p[2] >= min[2] &&
		   p[2] <= max[2];
}

static double dot3d(const double a[3], const double b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* The distance from p to the closest point of triangle abc (Ericson,
 * Real-Time Collision Detection, 5.1.5). */
static double triangle_distance(const float point[3], const float a[3], const float b[3], const float c[3]) {
	double ab[3], ac[3], ap[3], bp[3], cp[3], q[3];
	for (int i = 0; i < 3; ++i) {
		ab[i] = (double)b[i] - a[i];
		ac[i] = (double)c[i] - a[i];
		ap[i] = (double)point[i] - a[i];
		bp[i] = (double)point[i] - b[i];
		cp[i] = (double)point[i] - c[i];
	}
	const double d1 = dot3d(ab, ap), d2 = dot3d(ac, ap);
	const double d3 = dot3d(ab, bp), d4 = dot3d(ac, bp);
	const double d5 = dot3d(ab, cp), d6 = dot3d(ac, cp);
	const double vc = d1 * d4 - d3 * d2, vb = d5 * d2 - d1 * d6, va = d3 * d6 - d5 * d4;
	double s = 0.0, t = 0.0; /* q = a + s ab + t ac */
	if (d1 <= 0.0 && d2 <= 0.0) {
	} else if (d3 >= 0.0 && d4 <= d3) {
		s = 1.0;
	} else if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
		s = d1 / (d1 - d3);
	} else if (d6 >= 0.0 && d5 <= d6) {
		t = 1.0;
	} else if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
		t = d2 / (d2 - d6);
	} else if (va <= 0.0 && d4 - d3 >= 0.0 && d5 - d6 >= 0.0) {
		t = (d4 - d3) / ((d4 - d3) + (d5 - d6));
		s = 1.0 - t;
	} else {
		const double scale = 1.0 / (va + vb + vc);
		s = vb * scale;
		t = vc * scale;
	}
	for (int i = 0; i < 3; ++i)
		q[i] = ap[i] - s * ab[i] - t * ac[i];
	return sqrt(dot3d(q, q));
}

/* The texel scale k of a triangle at `distance` from the eye: the largest
 * whose texels, fine * 2^k, are at most EYE_DETAIL * distance. */
static uint8_t eye_scale(double distance, float fine) {
	uint32_t k = 0;
	while (k + 1 < EMISSIVE_CHARTS_SCALES && fine * (float)(2u << k) <= EYE_DETAIL * distance)
		++k;
	return (uint8_t)k;
}

static float box_gap(const float a_min[3], const float a_max[3], const float b_min[3], const float b_max[3]) {
	float sum = 0.0f;
	for (int i = 0; i < 3; ++i) {
		const float gap = a_min[i] > b_max[i]   ? a_min[i] - b_max[i]
						  : b_min[i] > a_max[i] ? b_min[i] - a_max[i]
												: 0.0f;
		sum += gap * gap;
	}
	return sqrtf(sum);
}

/* Returns the distance from triangle t to the nearest emitter point in
 * front of its plane, or `limit` when none is nearer. */
static float nearest_lamp(const AeronGltfModel* render, const EmissiveEmitters* emitters, uint32_t t,
						  float limit) {
	const float* c[3] = { emissive_corner(render, t, 0)->pos, emissive_corner(render, t, 1)->pos,
						  emissive_corner(render, t, 2)->pos };
	float front[3], lo[3], hi[3];
	emissive_triangle_front(render, t, front);
	for (int i = 0; i < 3; ++i) {
		lo[i] = fminf(c[0][i], fminf(c[1][i], c[2][i]));
		hi[i] = fmaxf(c[0][i], fmaxf(c[1][i], c[2][i]));
	}
	const EmissiveTreeNode* nodes = emitters->tree_nodes;
	double best = limit;
	uint32_t stack[128];
	for (uint32_t e = 0; e < emitters->count; ++e) {
		if (!(emitters->emitters[e].weight > 0.0f))
			continue;
		int depth = 0;
		stack[depth++] = emitters->emitters[e].tree_root;
		while (depth) {
			const EmissiveTreeNode* node = &nodes[stack[--depth]];
			if (!(box_gap(node->min, node->max, lo, hi) < best))
				continue;
			if (node->count == 0) {
				if (depth + 2 <= (int)(sizeof stack / sizeof *stack)) {
					stack[depth++] = node->first;
					stack[depth++] = node->first + 1;
				}
				continue;
			}
			for (uint32_t i = 0; i < node->count; ++i) {
				const float* p = emitters->points[emitters->tree_points[node->first + i]].pos;
				const float above =
					(p[0] - c[0][0]) * front[0] + (p[1] - c[0][1]) * front[1] + (p[2] - c[0][2]) * front[2];
				/* Points in the triangle's plane, such as its own, give it no
				 * light. */
				if (!(above > 1e-4f))
					continue;
				const double d = triangle_distance(p, c[0], c[1], c[2]);
				best = d < best ? d : best;
			}
		}
	}
	return (float)best;
}

/* The texel scale of triangle t: its texels are `fine` times 2^k. Far from
 * the lamps it is FINE_LEVELS plus its scale by the eye, and it is lower near
 * a lamp, down to 0. */
static uint8_t texel_scale(const AeronGltfModel* render, const EmissiveEmitters* emitters,
						   const AeronEmissiveLightHints* hints, uint32_t t, float fine) {
	uint32_t k = FINE_LEVELS;
	if (hints->has_eye)
		k = eye_scale(triangle_distance(hints->eye, emissive_corner(render, t, 0)->pos,
										emissive_corner(render, t, 1)->pos,
										emissive_corner(render, t, 2)->pos),
					  fine);
	/* No lamp further than this can lower the scale. */
	const float limit = LIGHT_DETAIL * fine * (float)(1u << k);
	const float d = nearest_lamp(render, emitters, t, limit);
	uint32_t near = 0;
	while (near < k && LIGHT_DETAIL * fine * (float)(2u << near) <= d)
		++near;
	return (uint8_t)near;
}

/* ---- Optional parts ------------------------------------------------------ */

/* Gives each triangle its optional part's slot, and lists the optional
 * parts that have triangles, in component order. */
static void assign_parts(const AeronFlightModel* model, const AeronEmissiveLightHints* hints, uint8_t* slots,
						 AeronFlightEmissiveLight* out) {
	const uint32_t triangle_count = model->render.index_count / 3;
	uint8_t has_triangles[256];
	memset(has_triangles, 0, sizeof has_triangles);
	for (uint32_t t = 0; t < triangle_count; ++t) {
		const uint32_t component = triangle_component(model, t);
		if (component < 256 && (hints->optional_parts[component / 32] >> (component % 32) & 1u))
			has_triangles[component] = 1;
	}
	uint8_t slot_of[256];
	uint32_t dropped = 0;
	memset(slot_of, EMISSIVE_TRACE_NO_PART, sizeof slot_of);
	for (uint32_t component = 0; component < 256 && component < model->component_count; ++component) {
		if (!has_triangles[component])
			continue;
		if (out->part_count == AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS) {
			++dropped;
			continue;
		}
		slot_of[component] = (uint8_t)out->part_count;
		out->parts[out->part_count++] = component;
	}
	if (dropped)
		ToolLog_Write(TOOL_LOG_WARNING,
					  LOG_PREFIX "%u parts that a profile can hide count as always shown: a model can have "
								 "at most %u",
					  dropped, AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS);
	for (uint32_t t = 0; t < triangle_count; ++t) {
		const uint32_t component = triangle_component(model, t);
		slots[t] = component < 256 ? slot_of[component] : (uint8_t)EMISSIVE_TRACE_NO_PART;
	}
}

/* ---- The block ----------------------------------------------------------- */

static long clamp_uv(long code) {
	if (code < 0)
		return 0;
	return code > (long)AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV ? (long)AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV : code;
}

static uint32_t encode_uv(float u, float v, uint32_t width, uint32_t height) {
	const long code_u = clamp_uv(lroundf(u / (float)width * 65535.0f));
	const long code_v = clamp_uv(lroundf(v / (float)height * 65535.0f));
	return (uint32_t)code_u | (uint32_t)code_v << 16;
}

void emissive_bake_corner_uvs(const EmissivePacking* packing, uint32_t triangle_count,
							  AeronFlightEmissiveLight* out) {
	out->width = packing->width;
	out->height = packing->height;
	for (uint32_t t = 0; t < triangle_count; ++t)
		for (uint32_t c = 0; c < 3; ++c)
			out->corner_uvs[3 * t + c] =
				packing->triangle_chart[t] < 0
					? AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV
					: encode_uv(packing->corner_uv[6 * (size_t)t + 2 * c],
								packing->corner_uv[6 * (size_t)t + 2 * c + 1], out->width, out->height);
}

/* Moves the emitters, colour points, animated materials, frame table and
 * frame rows from `emitters` into the block. */
static void take_emitters(EmissiveEmitters* emitters, AeronFlightEmissiveLight* out) {
	out->emitter_count = emitters->count;
	out->emitters = emitters->block;
	out->point_count = emitters->colour_point_count;
	out->points = emitters->colour_points;
	out->anim_material_count = emitters->anim_material_count;
	out->anim_materials = emitters->anim_materials;
	out->table_row_count = emitters->table_row_count;
	out->table_word_count = emitters->table_word_count;
	out->table = emitters->table;
	free(out->frame_rows);
	out->frame_rows = emitters->frame_rows;
	emitters->block = NULL;
	emitters->colour_points = NULL;
	emitters->anim_materials = NULL;
	emitters->table = NULL;
	emitters->frame_rows = NULL;
}

/* ---- The bake ------------------------------------------------------------ */

bool emissive_light_bake(const AeronFlightModel* model, const AeronFaceBvh* bvh,
						 const EmissiveBakeSettings* settings, AeronFlightEmissiveLight* out,
						 AeronEmissiveLightReport* report) {
	const AeronGltfModel* render = &model->render;
	const uint32_t triangle_count = render->index_count / 3;
	memset(out, 0, sizeof *out);
	report->surface_share = -1.0;

	const size_t per_triangle = triangle_count ? triangle_count : 1;
	uint8_t* slots = malloc(per_triangle);
	uint8_t* wanted = calloc(per_triangle, 1);
	uint8_t* scales = malloc(per_triangle);
	const float fine = settings->texel / (float)(1u << FINE_LEVELS);
	EmissiveEmitters emitters = { 0 };
	ModelTexels texels;
	model_texels_open(&texels, render);
	EmissiveTracer* tracer = NULL;
	EmissiveSight sight = { 0 };
	EmissiveCharts* charts = NULL;
	EmissivePacking packing = { 0 };
	EmissiveLightmap* lightmap = NULL;
	bool ok = slots && wanted && scales;
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	assign_parts(model, &settings->hints, slots, out);

	/* The emitters. Without any, the model has no block. */
	uint64_t start = Aeron_NowUs();
	/* TEST ONLY: AERON_INTERIOR_POINTS_X puts that many times more points on
	 * the emitters. */
	const char* test_points_x = getenv("AERON_INTERIOR_POINTS_X");
	const float test_spread =
		test_points_x && atof(test_points_x) > 0.0 ? sqrtf((float)atof(test_points_x)) : 1.0f;
	const EmissiveEmitterInput emitter_input = {
		.model = model,
		.parts = slots,
		.material_scales = settings->material_scales,
		.texels = &texels,
		.effects_dir = settings->effects_dir,
		.texel = fine / test_spread,
		.even = true,
		.jobs = settings->jobs,
	};
	ok = emissive_emitters_build(&emitter_input, &emitters);
	/* TEST ONLY: AERON_INTERIOR_EMITTERS_ONLY stops the bake here. */
	if (getenv("AERON_INTERIOR_EMITTERS_ONLY"))
		ok = false;
	if (!ok)
		goto done;
	report->emitters = emitters.count;
	report->static_emitters = emitters.static_count;
	report->lamp_groups = emitters.lamp_group_count;
	report->screens = emitters.screen_count;
	report->animated_materials = emitters.anim_material_count;
	report->missing_frames = emitters.missing_frames;
	report->emitter_seconds = (double)(Aeron_NowUs() - start) / 1e6;
	if (!emitters.count)
		goto done;
	tracer = emissive_trace_create(render, bvh, slots);
	ok = tracer != NULL;
	if (!ok)
		goto done;

	/* The surfaces that the pilot can see, or without an eye, the surfaces
	 * near the emitters. */
	const AeronEmissiveLightHints* hints = &settings->hints;
	float reach_min[3], reach_max[3];
	for (int i = 0; i < 3; ++i) {
		reach_min[i] = emitters.min[i] - EMITTER_REACH;
		reach_max[i] = emitters.max[i] + EMITTER_REACH;
	}
	if (hints->has_eye) {
		start = Aeron_NowUs();
		ok = emissive_sight_test(render, tracer, hints->eye, settings->jobs, &sight);
		if (!ok)
			goto done;
		report->sight_seconds = (double)(Aeron_NowUs() - start) / 1e6;
		report->surface_share = sight.surface_share;
		report->head_positions = sight.head_positions;
		/* Some mods' cockpit models don't fit the eye that the game uses.
		 * XWAU shows them from the same place, so this is only a detail. */
		if (sight.surface_share < MIN_SURFACE_SHARE)
			ToolLog_Write(TOOL_LOG_DETAIL,
						  LOG_PREFIX "from the eye at (%.3f, %.3f, %.3f), the model fills only %.0f%% of the "
									 "view. The eye is probably in the wrong place.",
						  hints->eye[0], hints->eye[1], hints->eye[2], 100.0 * sight.surface_share);
	}

	/* The triangles that get texels: seen, inside the box, not blended,
	 * and within an emitter's reach. Then their texel scales. */
	for (uint32_t t = 0; t < triangle_count; ++t) {
		float centre[3];
		const uint32_t material = emissive_triangle_material(render, t);
		triangle_centre(render, t, centre);
		wanted[t] = (hints->has_eye ? sight.seen[t] != 0 : inside_box(centre, reach_min, reach_max)) &&
					(!settings->has_box || inside_box(centre, settings->box_min, settings->box_max)) &&
					(material == AERON_GLTF_NO_MATERIAL ||
					 render->materials[material].alpha_mode != AERON_GLTF_ALPHA_BLEND);
	}
	EmissiveLightmapInput lightmap_input = {
		.render = render,
		.tracer = tracer,
		.emitters = &emitters,
		.parts = slots,
		.scales = scales,
		.texels = &texels,
		.texel = fine,
		.jobs = settings->jobs,
		.gpu = settings->gpu,
	};
	emissive_reach_test(&lightmap_input, wanted);
	uint32_t wanted_count = 0;
	for (uint32_t t = 0; t < triangle_count; ++t) {
		scales[t] = EMISSIVE_CHARTS_NO_TEXELS;
		if (!wanted[t])
			continue;
		scales[t] = texel_scale(render, &emitters, hints, t, fine);
		++wanted_count;
	}
	if (!wanted_count)
		goto done;

	/* The block's arrays that don't depend on the packing. */
	out->decode_width = DECODED_PAGES_WIDTH;
	out->frame_count = render->flipbook_frame_count;
	out->frame_keys_hash = Aeron_FlightEmissiveLightFrameKeysHash(render);
	out->corner_count = render->index_count;
	out->corner_uvs = malloc((size_t)out->corner_count * sizeof *out->corner_uvs);
	ok = out->corner_uvs != NULL;
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}

	/* Charts, then packings and their light until the lightmap and its
	 * data fit. */
	double seconds = 0.0;
	charts = emissive_charts_compute(render, scales, &seconds);
	report->xatlas_seconds += seconds;
	ok = charts != NULL;
	float texel = fine;
	EmissiveLightmapReport light_report = { 0 };
	for (int packings = 0; ok; ++packings) {
		ok = emissive_charts_pack(charts, texel, &packing, &seconds);
		report->xatlas_seconds += seconds;
		if (!ok || !packing.chart_count)
			break;
		bool fits = packing.width <= AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE &&
					packing.height <= AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE;
		if (fits) {
			emissive_bake_corner_uvs(&packing, triangle_count, out);
			lightmap_input.charts = packing.triangle_chart;
			lightmap_input.texel = texel;
			free(out->tiles);
			out->tiles = NULL;
			lightmap = emissive_lightmap_layout(&lightmap_input, out);
			ok = lightmap != NULL;
			if (!ok) {
				ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
				break;
			}
			const uint64_t estimate = emissive_lightmap_data_estimate(lightmap);
			fits = estimate <= (uint64_t)MAX_ESTIMATE_RATIO * MAX_DATA_BYTES;
			ToolLog_Write(TOOL_LOG_DETAIL,
						  LOG_PREFIX "base texels of %.2f cm: lightmap %u x %u, at most %.1f MiB of light%s",
						  100.0 * texel * (float)(1u << FINE_LEVELS), out->width, out->height,
						  (double)estimate / 1048576.0, fits ? "" : ", too much to bake");
		}
		if (fits) {
			free(out->entries);
			free(out->bc4_tiles);
			free(out->bc6h_tiles);
			out->entries = NULL;
			out->bc4_tiles = NULL;
			out->bc6h_tiles = NULL;
			start = Aeron_NowUs();
			ok = emissive_lightmap_bake(lightmap, out, settings->samples.samples,
										settings->samples.hot_samples, &light_report);
			report->light_seconds += (double)(Aeron_NowUs() - start) / 1e6;
			if (!ok)
				break;
			const uint64_t bytes = Aeron_FlightEmissiveLightDataBytes(out);
			fits = bytes <= MAX_DATA_BYTES;
			ToolLog_Write(TOOL_LOG_DETAIL, LOG_PREFIX "base texels of %.2f cm: %.1f MiB of light",
						  100.0 * texel * (float)(1u << FINE_LEVELS), (double)bytes / 1048576.0);
		}
		if (fits)
			break;
		emissive_lightmap_free(lightmap);
		lightmap = NULL;
		emissive_packing_free(&packing);
		if (packings + 1 == MAX_PACKINGS) {
			ToolLog_Write(TOOL_LOG_ERROR,
						  LOG_PREFIX "the lightmap doesn't fit in %u x %u texels and %u MiB of data",
						  AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE, AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE,
						  MAX_DATA_BYTES >> 20);
			ok = false;
		}
		texel *= TEXEL_GROWTH;
	}
	if (!ok || !packing.chart_count)
		goto done;
	const float base = texel * (float)(1u << FINE_LEVELS);
	/* The model's line in the log gives the texel size. */
	if (texel != fine)
		ToolLog_Write(TOOL_LOG_DETAIL,
					  LOG_PREFIX "the texels grow from %.2f to %.2f cm, so that the lightmap fits in %u x %u "
								 "and its data in %u MiB",
					  100.0 * settings->texel, 100.0 * base, AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE,
					  AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE, MAX_DATA_BYTES >> 20);
	out->texel_size = base;
	take_emitters(&emitters, out);
	for (uint32_t t = 0; t < triangle_count; ++t)
		report->triangles += packing.triangle_chart[t] >= 0;
	report->charts = packing.chart_count;
	report->width = out->width;
	report->height = out->height;
	report->texel = base;
	report->texels = emissive_lightmap_texel_count(lightmap);
	report->tiles = out->tile_count;
	report->entries = out->entry_count;
	report->data_bytes = Aeron_FlightEmissiveLightDataBytes(out);
	report->light_rays = light_report.rays;
	report->bounce_rays = light_report.bounce_rays;
	report->bounce_seconds = light_report.bounce_seconds;
	report->denoise_seconds = light_report.denoise_seconds;
	/* TEST ONLY (AERON_INTERIOR_TRIANGLE_DUMP=path): as in interior_light.c,
	 * u32 width, height, triangle count, then per triangle f32
	 * positions[3][3] and u32 corner UVs[3]. Then per triangle: u32
	 * material, u32 part, u32 1 when it has texels, f32 TEXCOORD_0[3][2] and
	 * f32 corner normals[3][3], for a Cycles scene of the same triangles. */
	const char* triangle_dump = getenv("AERON_INTERIOR_TRIANGLE_DUMP");
	FILE* tf = triangle_dump ? fopen(triangle_dump, "wb") : NULL;
	if (tf) {
		const uint32_t head[3] = { out->width, out->height, triangle_count };
		fwrite(head, 4, 3, tf);
		for (uint32_t t = 0; t < triangle_count; ++t) {
			for (uint32_t c = 0; c < 3; ++c)
				fwrite(emissive_corner(render, t, c)->pos, 4, 3, tf);
			fwrite(&out->corner_uvs[3 * (size_t)t], 4, 3, tf);
		}
		for (uint32_t t = 0; t < triangle_count; ++t) {
			const uint32_t extra[3] = { emissive_triangle_material(render, t), slots[t],
										packing.triangle_chart[t] >= 0 };
			fwrite(extra, 4, 3, tf);
			for (uint32_t c = 0; c < 3; ++c)
				fwrite(emissive_corner(render, t, c)->uv, 4, 2, tf);
			for (uint32_t c = 0; c < 3; ++c)
				fwrite(emissive_corner(render, t, c)->normal, 4, 3, tf);
		}
		fclose(tf);
	}

done:
	if (!ok || !packing.chart_count)
		Aeron_FlightEmissiveLightFree(out);
	emissive_lightmap_free(lightmap);
	emissive_packing_free(&packing);
	emissive_charts_free(charts);
	emissive_sight_free(&sight);
	emissive_trace_free(tracer);
	emissive_emitters_free(&emitters);
	model_texels_close(&texels);
	free(slots);
	free(wanted);
	free(scales);
	return ok;
}
