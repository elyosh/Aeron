#include "emissive_light_bake.h"

#include "emissive_light_charts.h"
#include "emissive_light_sight.h"
#include "emissive_light_trace.h"

#include "aeron/scene/mesh_common.h"
#include "aeron/time.h"
#include "tool_log.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LOG_PREFIX "[aeron_gltf_cook] emissive light: "

/* Without an eye, the surfaces whose centre is within this distance of the
 * lit surfaces' bounds get texels. */
#define EMITTER_REACH 1.0f
/* When the eye sees cockpit surfaces in less of its directions, it is
 * probably wrong. */
#define MIN_SURFACE_SHARE 0.25
/* While the lightmap is too large, the base texel size grows by this factor
 * and the charts are packed again. */
#define TEXEL_GROWTH 1.1f
#define MAX_PACKINGS 100
/* The level of the effect library frames that the bake decodes. */
#define DECODE_WIDTH 1024u

/* ---- Triangles ----------------------------------------------------------- */

static const AeronGltfVertex* corner(const AeronGltfModel* render, uint32_t triangle, uint32_t c) {
	return &render->vertices[render->indices[3 * (size_t)triangle + c]];
}

static uint32_t triangle_material(const AeronGltfModel* render, uint32_t triangle) {
	const uint32_t prim = corner(render, triangle, 0)->prim_id;
	if (prim >= render->total_prim_count || !render->prim_variant_material)
		return AERON_GLTF_NO_MATERIAL;
	const uint32_t material = render->prim_variant_material[(size_t)prim * render->variant_columns];
	return material < render->material_count ? material : AERON_GLTF_NO_MATERIAL;
}

/* The component of the triangle: the component of its mesh-table row, or of
 * the control that the row belongs to. UINT32_MAX when it has none. */
static uint32_t triangle_component(const AeronFlightModel* model, uint32_t triangle) {
	const uint32_t row = (uint32_t)corner(&model->render, triangle, 0)->component;
	if (row < model->component_count)
		return row;
	if (row - model->component_count < model->control_count)
		return model->controls[row - model->component_count].component;
	return UINT32_MAX;
}

/* True when the material lights other surfaces: a static emission, an
 * emissive flipbook, a colour flipbook drawn partly unlit, or a screen.
 * Holograms don't light yet. */
static bool material_emits(const AeronGltfModel* render, uint32_t material) {
	if (material == AERON_GLTF_NO_MATERIAL)
		return false;
	const AeronGltfMaterial* m = &render->materials[material];
	if (m->screen_count && !(m->screen_flags & AERON_GLTF_SCREEN_HOLOGRAM))
		return true;
	if (m->emissive_strength > 0.0f &&
		(m->emissive_factor[0] > 0.0f || m->emissive_factor[1] > 0.0f || m->emissive_factor[2] > 0.0f))
		return true;
	for (uint32_t f = m->flipbook_first; f < m->flipbook_first + m->flipbook_count; ++f) {
		const AeronGltfFlipbook* book = &render->flipbooks[f];
		if (book->layer == AERON_ANIM_LAYER_ILLUMINATION || book->unlit > 0.0f)
			return true;
	}
	return false;
}

static void triangle_centre(const AeronGltfModel* render, uint32_t triangle, float out[3]) {
	for (int i = 0; i < 3; ++i)
		out[i] = (corner(render, triangle, 0)->pos[i] + corner(render, triangle, 1)->pos[i] +
				  corner(render, triangle, 2)->pos[i]) /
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
	double       s = 0.0, t = 0.0; /* q = a + s ab + t ac */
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
		s                  = vb * scale;
		t                  = vc * scale;
	}
	for (int i = 0; i < 3; ++i)
		q[i] = ap[i] - s * ab[i] - t * ac[i];
	return sqrt(dot3d(q, q));
}

/* The texel scale k of a triangle at `distance` from the eye: its texels
 * are 2^k times the base size, so they look about as large on screen at 2,
 * 4 and 8 m as they do within 2 m. */
static uint8_t texel_scale(double distance) {
	return distance < 2.0 ? 0 : distance < 4.0 ? 1 : distance < 8.0 ? 2 : 3;
}

/* ---- Optional parts ------------------------------------------------------ */

/* Gives each triangle its optional part's slot, and lists the optional
 * parts that have triangles, in component order. */
static void assign_parts(const AeronFlightModel* model, const AeronEmissiveLightHints* hints, uint8_t* slots,
						 AeronFlightEmissiveLight* out) {
	const uint32_t triangle_count = model->render.index_count / 3;
	uint8_t        has_triangles[256];
	memset(has_triangles, 0, sizeof has_triangles);
	for (uint32_t t = 0; t < triangle_count; ++t) {
		const uint32_t component = triangle_component(model, t);
		if (component < 256 && (hints->optional_parts[component / 32] >> (component % 32) & 1u))
			has_triangles[component] = 1;
	}
	uint8_t  slot_of[256];
	uint32_t dropped = 0;
	memset(slot_of, EMISSIVE_TRACE_NO_PART, sizeof slot_of);
	for (uint32_t component = 0; component < 256 && component < model->component_count; ++component) {
		if (!has_triangles[component])
			continue;
		if (out->part_count == AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS) {
			++dropped;
			continue;
		}
		slot_of[component]            = (uint8_t)out->part_count;
		out->parts[out->part_count++] = component;
	}
	if (dropped)
		ToolLog_Write(TOOL_LOG_WARNING,
					  LOG_PREFIX "%u parts that a profile can hide count as always shown: a model can have "
								 "at most %u",
					  dropped, AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS);
	for (uint32_t t = 0; t < triangle_count; ++t) {
		const uint32_t component = triangle_component(model, t);
		slots[t]                 = component < 256 ? slot_of[component] : (uint8_t)EMISSIVE_TRACE_NO_PART;
	}
}

/* ---- Texels and tiles ---------------------------------------------------- */

/* Lightmap positions in fixed point, with 2 * 65535 units per texel. A
 * corner UV code c (65535ths of the lightmap's size) is at c * size * 2, and
 * the centre of texel x is at (2x + 1) * 65535, so the tests below are
 * exact. */
#define FIXED_TEXEL (2 * 65535)

typedef struct FixedPoint {
	int64_t x, y;
} FixedPoint;

static int64_t edge_function(FixedPoint a, FixedPoint b, int64_t x, int64_t y) {
	return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
}

/* The top-left rule: a texel centre on an edge belongs to the triangle on
 * one side only. Two triangles that share an edge run along it in opposite
 * directions, and exactly one of the two directions passes this test. */
static bool edge_takes_ties(FixedPoint a, FixedPoint b) { return b.y > a.y || (b.y == a.y && b.x < a.x); }

static uint32_t encode_uv(float u, float v, uint32_t width, uint32_t height) {
	long code_u = lroundf(u / (float)width * 65535.0f);
	long code_v = lroundf(v / (float)height * 65535.0f);
	code_u      = code_u<0 ? 0 : code_u>(long) AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV
					  ? (long)AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV
					  : code_u;
	code_v      = code_v<0 ? 0 : code_v>(long) AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV
					  ? (long)AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV
					  : code_v;
	return (uint32_t)code_u | (uint32_t)code_v << 16;
}

/* Finds the texels of each triangle and the tiles to list. A texel belongs
 * to the triangle that holds its centre, the first one when duplicates
 * overlap. A tile is listed when bilinear filtering on some triangle reads
 * one of its texels: a texel whose centre is less than a texel away from the
 * triangle along both axes. */
static bool layout_texels(AeronFlightEmissiveLight* light, uint32_t* texel_count) {
	const uint32_t w = light->width, h = light->height;
	uint32_t*      owner = malloc((size_t)w * h * sizeof *owner);
	uint8_t*       used  = calloc((size_t)w * h, 1);
	if (!owner || !used) {
		free(owner);
		free(used);
		return false;
	}
	memset(owner, 0xFF, (size_t)w * h * sizeof *owner);
	*texel_count = 0;
	for (uint32_t t = 0; t < light->corner_count / 3; ++t) {
		const uint32_t* uv = &light->corner_uvs[3 * (size_t)t];
		if (uv[0] == AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV)
			continue;
		FixedPoint p[3];
		for (int c = 0; c < 3; ++c)
			p[c] = (FixedPoint) { (int64_t)(uv[c] & 0xFFFFu) * w * 2, (int64_t)(uv[c] >> 16) * h * 2 };
		const int64_t area = edge_function(p[0], p[1], p[2].x, p[2].y);
		if (area == 0)
			continue;
		if (area < 0) {
			const FixedPoint swap = p[1];
			p[1]                  = p[2];
			p[2]                  = swap;
		}
		int64_t min_x = p[0].x, max_x = p[0].x, min_y = p[0].y, max_y = p[0].y;
		for (int c = 1; c < 3; ++c) {
			min_x = p[c].x < min_x ? p[c].x : min_x;
			max_x = p[c].x > max_x ? p[c].x : max_x;
			min_y = p[c].y < min_y ? p[c].y : min_y;
			max_y = p[c].y > max_y ? p[c].y : max_y;
		}
		/* Candidate texels, one more on each side; the tests decide. */
		int64_t x0 = (min_x - FIXED_TEXEL) / FIXED_TEXEL - 1, x1 = (max_x + FIXED_TEXEL) / FIXED_TEXEL + 1;
		int64_t y0 = (min_y - FIXED_TEXEL) / FIXED_TEXEL - 1, y1 = (max_y + FIXED_TEXEL) / FIXED_TEXEL + 1;
		x0 = x0 < 0 ? 0 : x0;
		y0 = y0 < 0 ? 0 : y0;
		x1 = x1 > (int64_t)w - 1 ? (int64_t)w - 1 : x1;
		y1 = y1 > (int64_t)h - 1 ? (int64_t)h - 1 : y1;
		for (int64_t y = y0; y <= y1; ++y)
			for (int64_t x = x0; x <= x1; ++x) {
				const int64_t cx = x * FIXED_TEXEL + 65535, cy = y * FIXED_TEXEL + 65535;
				/* Bilinear filtering at a point reads the texels whose centre
				 * is less than a texel away along both axes: the open square
				 * around the centre must meet the triangle. */
				if (max_x <= cx - FIXED_TEXEL || min_x >= cx + FIXED_TEXEL || max_y <= cy - FIXED_TEXEL ||
					min_y >= cy + FIXED_TEXEL)
					continue;
				bool read = true, inside = true;
				for (int e = 0; e < 3 && read; ++e) {
					const FixedPoint a = p[e], b = p[(e + 1) % 3];
					const int64_t    value = edge_function(a, b, cx, cy);
					const int64_t    dx = b.x - a.x, dy = b.y - a.y;
					const int64_t    reach = FIXED_TEXEL * ((dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy));
					read                   = value + reach > 0;
					inside                 = inside && (value > 0 || (value == 0 && edge_takes_ties(a, b)));
				}
				if (!read)
					continue;
				const size_t k = (size_t)y * w + (size_t)x;
				used[k]        = 1;
				if (inside && owner[k] == UINT32_MAX) {
					owner[k] = t;
					++*texel_count;
				}
			}
	}
	free(owner);

	const uint32_t tiles_x = w / AERON_FLIGHT_EMISSIVE_LIGHT_TILE,
				   tiles_y = h / AERON_FLIGHT_EMISSIVE_LIGHT_TILE;
	light->tiles           = malloc((size_t)tiles_x * tiles_y * sizeof *light->tiles);
	if (!light->tiles) {
		free(used);
		return false;
	}
	for (uint32_t ty = 0; ty < tiles_y; ++ty)
		for (uint32_t tx = 0; tx < tiles_x; ++tx) {
			bool any = false;
			for (uint32_t y = 0; y < AERON_FLIGHT_EMISSIVE_LIGHT_TILE && !any; ++y)
				for (uint32_t x = 0; x < AERON_FLIGHT_EMISSIVE_LIGHT_TILE && !any; ++x)
					any = used[(size_t)(ty * AERON_FLIGHT_EMISSIVE_LIGHT_TILE + y) * w +
							   tx * AERON_FLIGHT_EMISSIVE_LIGHT_TILE + x] != 0;
			if (any)
				light->tiles[light->tile_count++] =
					(AeronFlightEmissiveTile) { (uint16_t)tx, (uint16_t)ty, 0, 0 };
		}
	free(used);
	return true;
}

/* ---- The bake ------------------------------------------------------------ */

bool emissive_light_bake(const AeronFlightModel* model, const AeronFaceBvh* bvh,
						 const EmissiveBakeSettings* settings, AeronFlightEmissiveLight* out,
						 AeronEmissiveLightReport* report) {
	const AeronGltfModel* render         = &model->render;
	const uint32_t        triangle_count = render->index_count / 3;
	memset(out, 0, sizeof *out);
	report->surface_share = -1.0;

	uint8_t*        slots   = malloc((size_t)(triangle_count ? triangle_count : 1));
	uint8_t*        scales  = malloc((size_t)(triangle_count ? triangle_count : 1));
	EmissiveTracer* tracer  = NULL;
	EmissiveSight   sight   = { 0 };
	EmissiveCharts* charts  = NULL;
	EmissivePacking packing = { 0 };
	bool            ok      = slots && scales;
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	assign_parts(model, &settings->hints, slots, out);

	/* The surfaces that the pilot can see, or without an eye, the surfaces
	 * near the lit ones. */
	const AeronEmissiveLightHints* hints        = &settings->hints;
	float                          reach_min[3] = { INFINITY, INFINITY, INFINITY };
	float                          reach_max[3] = { -INFINITY, -INFINITY, -INFINITY };
	if (hints->has_eye) {
		const uint64_t start = Aeron_NowUs();
		tracer               = emissive_trace_create(render, bvh, slots);
		ok = tracer && emissive_sight_test(render, tracer, hints->eye, settings->jobs, &sight);
		if (!ok)
			goto done;
		report->sight_seconds  = (double)(Aeron_NowUs() - start) / 1e6;
		report->surface_share  = sight.surface_share;
		report->head_positions = sight.head_positions;
		if (sight.surface_share < MIN_SURFACE_SHARE)
			ToolLog_Write(TOOL_LOG_WARNING,
						  LOG_PREFIX "from the eye at (%.3f, %.3f, %.3f), the model fills only %.0f%% of the "
									 "view. The eye is probably in the wrong place.",
						  hints->eye[0], hints->eye[1], hints->eye[2], 100.0 * sight.surface_share);
	} else {
		for (uint32_t t = 0; t < triangle_count; ++t) {
			if (!material_emits(render, triangle_material(render, t)))
				continue;
			for (uint32_t c = 0; c < 3; ++c)
				for (int i = 0; i < 3; ++i) {
					const float v = corner(render, t, c)->pos[i];
					reach_min[i]  = v < reach_min[i] ? v : reach_min[i];
					reach_max[i]  = v > reach_max[i] ? v : reach_max[i];
				}
		}
		for (int i = 0; i < 3; ++i) {
			reach_min[i] -= EMITTER_REACH;
			reach_max[i] += EMITTER_REACH;
		}
	}

	/* The triangles that get texels, and their texel scales. */
	uint32_t wanted_count = 0;
	for (uint32_t t = 0; t < triangle_count; ++t) {
		float          centre[3];
		const uint32_t material = triangle_material(render, t);
		triangle_centre(render, t, centre);
		scales[t] = EMISSIVE_CHARTS_NO_TEXELS;
		const bool wanted =
			(hints->has_eye ? sight.seen[t] != 0 : inside_box(centre, reach_min, reach_max)) &&
			(!settings->has_box || inside_box(centre, settings->box_min, settings->box_max)) &&
			(material == AERON_GLTF_NO_MATERIAL ||
			 render->materials[material].alpha_mode != AERON_GLTF_ALPHA_BLEND);
		if (!wanted)
			continue;
		scales[t] = hints->has_eye
						? texel_scale(triangle_distance(hints->eye, corner(render, t, 0)->pos,
														corner(render, t, 1)->pos, corner(render, t, 2)->pos))
						: 0;
		++wanted_count;
	}
	if (!wanted_count)
		goto done;

	/* Charts, then packings until the lightmap fits. */
	double seconds = 0.0;
	charts         = emissive_charts_compute(render, scales, &seconds);
	report->xatlas_seconds += seconds;
	ok          = charts != NULL;
	float texel = settings->texel;
	for (int packings = 0; ok; ++packings) {
		ok = emissive_charts_pack(charts, texel, &packing, &seconds);
		report->xatlas_seconds += seconds;
		if (!ok || (packing.width <= AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE &&
					packing.height <= AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE))
			break;
		emissive_packing_free(&packing);
		if (packings + 1 == MAX_PACKINGS) {
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the lightmap doesn't fit in %u x %u texels",
						  AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE, AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE);
			ok = false;
		}
		texel *= TEXEL_GROWTH;
	}
	if (!ok || !packing.chart_count)
		goto done;
	if (texel != settings->texel)
		ToolLog_Write(TOOL_LOG_INFO,
					  LOG_PREFIX "the texels grow from %.2f to %.2f cm, so that the lightmap fits in %u x %u",
					  100.0 * settings->texel, 100.0 * texel, AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE,
					  AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE);

	/* The block: the layout, with no emitters yet. */
	out->width           = packing.width;
	out->height          = packing.height;
	out->texel_size      = texel;
	out->decode_width    = DECODE_WIDTH;
	out->frame_count     = render->flipbook_frame_count;
	out->frame_keys_hash = Aeron_FlightEmissiveLightFrameKeysHash(render);
	out->corner_count    = render->index_count;
	out->corner_uvs      = malloc((size_t)out->corner_count * sizeof *out->corner_uvs);
	out->frame_rows = malloc((size_t)(out->frame_count ? out->frame_count : 1) * sizeof *out->frame_rows);
	ok              = out->corner_uvs && out->frame_rows;
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	for (uint32_t f = 0; f < out->frame_count; ++f)
		out->frame_rows[f] = AERON_FLIGHT_EMISSIVE_LIGHT_NONE;
	/* xatlas leaves out triangles of zero area. */
	for (uint32_t t = 0; t < triangle_count; ++t) {
		for (uint32_t c = 0; c < 3; ++c)
			out->corner_uvs[3 * t + c] =
				packing.triangle_chart[t] < 0
					? AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV
					: encode_uv(packing.corner_uv[6 * (size_t)t + 2 * c],
								packing.corner_uv[6 * (size_t)t + 2 * c + 1], out->width, out->height);
		if (packing.triangle_chart[t] >= 0)
			++report->triangles;
	}
	ok = layout_texels(out, &report->texels);
	if (!ok) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	report->charts = packing.chart_count;
	report->width  = out->width;
	report->height = out->height;
	report->texel  = texel;
	report->tiles  = out->tile_count;

done:
	if (!ok || !packing.chart_count)
		Aeron_FlightEmissiveLightFree(out);
	emissive_packing_free(&packing);
	emissive_charts_free(charts);
	emissive_sight_free(&sight);
	emissive_trace_free(tracer);
	free(slots);
	free(scales);
	return ok;
}
