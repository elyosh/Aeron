#include "emissive_light_charts.h"

#include "aeron/sync.h"
#include "aeron/time.h"
#include "tool_log.h"
#include "xatlas_c.h"

#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* xatlas works in centimetres. It drops every triangle whose area is under
 * FLT_EPSILON in its units: in metres, that would drop triangles of
 * 0.0012 cm², and of 0.08 cm² at scale 3. */
#define XATLAS_UNITS_PER_METRE 100.0f

struct EmissiveCharts {
	xatlasAtlas* atlas;
	uint32_t triangle_count;
};

/* xatlas's messages, such as a chart it couldn't flatten, go to the detail
 * lines of the tool log. */
static int xatlas_print(const char* format, ...) {
	char line[512];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof line, format, args);
	va_end(args);
	char* end = line + strlen(line);
	while (end > line && (end[-1] == '\n' || end[-1] == '\r'))
		*--end = '\0';
	char* start = line;
	while (*start == '\r')
		++start;
	ToolLog_Write(TOOL_LOG_DETAIL, "[aeron_gltf_cook] emissive light: xatlas: %s", start);
	return 0;
}

static void set_xatlas_print(void) {
	static volatile int set;
	if (Aeron_AtomicAdd(&set, 1) == 0)
		xatlasSetPrint(xatlas_print, false);
}

/* Returns whether the three points of triangle `t` are on one line, as far
 * as their floats can tell: the triangle's height is within the rounding of
 * its coordinates. Its area and its normal are then rounding noise, and it
 * covers no pixel when it is drawn.
 *
 * Such a triangle gets no texels. xatlas only drops a triangle whose area
 * is almost exactly zero, in its own units. It gives any other one a chart
 * with as many texels as its area asks for. When a long degenerate triangle
 * is alone in its chart, the chart has no width, and its area is noise: the
 * chart becomes a strip that can be 100,000 texels long, and the lightmap
 * never fits. */
static bool degenerate_triangle(const AeronGltfModel* model, uint32_t t) {
	const float* p[3];
	double largest = 0.0, longest = 0.0;
	for (int c = 0; c < 3; ++c) {
		p[c] = model->vertices[model->indices[3 * t + (uint32_t)c]].pos;
		for (int i = 0; i < 3; ++i)
			largest = fmax(largest, fabs((double)p[c][i]));
	}
	double edges[3][3];
	for (int c = 0; c < 3; ++c) {
		double length = 0.0;
		for (int i = 0; i < 3; ++i) {
			edges[c][i] = (double)p[(c + 1) % 3][i] - (double)p[c][i];
			length += edges[c][i] * edges[c][i];
		}
		longest = fmax(longest, sqrt(length));
	}
	const double cross[3] = { edges[0][1] * edges[1][2] - edges[0][2] * edges[1][1],
							  edges[0][2] * edges[1][0] - edges[0][0] * edges[1][2],
							  edges[0][0] * edges[1][1] - edges[0][1] * edges[1][0] };
	/* The height on the longest edge is twice the area over that edge. It
	 * is compared to a few times the rounding of the largest coordinate. */
	const double twice_area = sqrt(cross[0] * cross[0] + cross[1] * cross[1] + cross[2] * cross[2]);
	return twice_area <= 4.0 * FLT_EPSILON * largest * longest;
}

EmissiveCharts* emissive_charts_compute(const AeronGltfModel* model, const uint8_t* scales, double* seconds) {
	const uint32_t triangle_count = model->index_count / 3;
	const uint32_t index_count = 3 * triangle_count;
	EmissiveCharts* charts = calloc(1, sizeof *charts);
	uint32_t* copies = malloc((size_t)model->vertex_count * EMISSIVE_CHARTS_SCALES * sizeof *copies);
	/* At most one copy per corner. */
	float* positions = malloc((size_t)index_count * 3 * sizeof *positions);
	float* normals = malloc((size_t)index_count * 3 * sizeof *normals);
	uint32_t* indices = malloc((size_t)index_count * sizeof *indices);
	bool* ignore = malloc((size_t)(triangle_count ? triangle_count : 1) * sizeof *ignore);
	bool ok = charts && copies && positions && normals && indices && ignore;
	bool out_of_memory = !ok;
	*seconds = 0.0;
	if (ok) {
		memset(copies, 0xFF, (size_t)model->vertex_count * EMISSIVE_CHARTS_SCALES * sizeof *copies);
		/* The copies of each scale go side by side along x, so that xatlas
		 * never joins them. They start at x = 0 and are only as far apart as
		 * the model is wide, so the coordinates stay small and keep their
		 * precision. */
		float min_x = 0.0f, max_x = 0.0f;
		for (uint32_t v = 0; v < model->vertex_count; ++v) {
			const float x = model->vertices[v].pos[0];
			min_x = v == 0 || x < min_x ? x : min_x;
			max_x = v == 0 || x > max_x ? x : max_x;
		}
		const float spacing = (max_x - min_x + 1.0f) * XATLAS_UNITS_PER_METRE;
		uint32_t copy_count = 0;
		for (uint32_t t = 0; t < triangle_count; ++t) {
			ignore[t] = scales[t] >= EMISSIVE_CHARTS_SCALES || degenerate_triangle(model, t);
			const uint8_t k = ignore[t] ? 0 : scales[t];
			for (uint32_t c = 0; c < 3; ++c) {
				const uint32_t vertex = model->indices[3 * t + c];
				uint32_t* copy = &copies[(size_t)vertex * EMISSIVE_CHARTS_SCALES + k];
				if (*copy == UINT32_MAX) {
					const AeronGltfVertex* v = &model->vertices[vertex];
					const float factor = XATLAS_UNITS_PER_METRE / (float)(1u << k);
					*copy = copy_count++;
					for (int i = 0; i < 3; ++i) {
						positions[3 * (size_t)*copy + (size_t)i] = v->pos[i] * factor;
						normals[3 * (size_t)*copy + (size_t)i] = v->normal[i];
					}
					positions[3 * (size_t)*copy] = (v->pos[0] - min_x) * factor + spacing * (float)k;
				}
				indices[3 * t + c] = *copy;
			}
		}
		set_xatlas_print();
		const uint64_t start = Aeron_NowUs();
		charts->atlas = xatlasCreate();
		xatlasMeshDecl decl;
		xatlasMeshDeclInit(&decl);
		decl.vertexPositionData = positions;
		decl.vertexPositionStride = 3 * sizeof *positions;
		decl.vertexNormalData = normals;
		decl.vertexNormalStride = 3 * sizeof *normals;
		decl.vertexCount = copy_count;
		decl.indexData = indices;
		decl.indexCount = index_count;
		decl.indexFormat = XATLAS_INDEX_FORMAT_UINT32;
		decl.faceIgnoreData = ignore;
		const xatlasAddMeshError error =
			charts->atlas ? xatlasAddMesh(charts->atlas, &decl, 1) : XATLAS_ADD_MESH_ERROR_ERROR;
		if (error != XATLAS_ADD_MESH_ERROR_SUCCESS) {
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] emissive light: xatlas refuses the mesh: %s",
						  xatlasAddMeshErrorString(error));
			ok = false;
		} else {
			xatlasAddMeshJoin(charts->atlas);
			/* Larger charts than with the defaults, so fewer texels on their
			 * borders. A chart never crosses a hard edge (vertices with split
			 * normals): the light changes at once there, and the edge must
			 * be a chart border to stay sharp. Inside a chart, bilinear
			 * filtering would blur it into steps along the texels. */
			xatlasChartOptions options;
			xatlasChartOptionsInit(&options);
			options.maxCost = 8.0f;
			options.maxIterations = 4;
			options.normalSeamWeight = 2000.0f; /* above 1000: never crossed */
			xatlasComputeCharts(charts->atlas, &options);
			charts->triangle_count = triangle_count;
		}
		*seconds = (double)(Aeron_NowUs() - start) / 1e6;
	}
	free(copies);
	free(positions);
	free(normals);
	free(indices);
	free(ignore);
	if (!ok) {
		if (out_of_memory)
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] emissive light: out of memory");
		emissive_charts_free(charts);
		return NULL;
	}
	return charts;
}

void emissive_charts_free(EmissiveCharts* charts) {
	if (!charts)
		return;
	if (charts->atlas)
		xatlasDestroy(charts->atlas);
	free(charts);
}

bool emissive_charts_pack(EmissiveCharts* charts, float texel, EmissivePacking* out, double* seconds) {
	memset(out, 0, sizeof *out);
	xatlasPackOptions options;
	xatlasPackOptionsInit(&options);
	/* Bilinear filtering reads one texel past a chart's edge. The bilinear
	 * option keeps a gap of one texel between charts, but two charts can
	 * share that gap, and a gap texel holds the light of only one of them.
	 * A padding of one texel gives each chart its own border. The
	 * brute-force packer takes about 30 s per packing on a cockpit, against
	 * under a second, and its lightmaps are no smaller. */
	options.padding = 1;
	options.texelsPerUnit = 1.0f / (texel * XATLAS_UNITS_PER_METRE);
	options.resolution = 0;
	options.bilinear = true;
	options.bruteForce = false;
	const uint64_t start = Aeron_NowUs();
	xatlasPackCharts(charts->atlas, &options);
	*seconds = (double)(Aeron_NowUs() - start) / 1e6;
	const xatlasAtlas* atlas = charts->atlas;
	const uint32_t count = charts->triangle_count;
	const xatlasMesh* mesh = atlas->meshCount == 1 ? &atlas->meshes[0] : NULL;
	if (!mesh || mesh->indexCount != 3 * count || atlas->atlasCount > 1) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] emissive light: xatlas made %u lightmaps, not one",
					  atlas->atlasCount);
		return false;
	}
	out->width = (atlas->width + 7u) & ~7u;
	out->height = (atlas->height + 7u) & ~7u;
	out->chart_count = atlas->chartCount;
	out->triangle_chart = malloc((size_t)(count ? count : 1) * sizeof *out->triangle_chart);
	out->corner_uv = calloc((size_t)(count ? count : 1) * 6, sizeof *out->corner_uv);
	if (!out->triangle_chart || !out->corner_uv) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] emissive light: out of memory");
		emissive_packing_free(out);
		return false;
	}
	for (uint32_t t = 0; t < count; ++t) {
		const int32_t chart = mesh->vertexArray[mesh->indexArray[3 * t]].chartIndex;
		out->triangle_chart[t] = chart < 0 ? -1 : chart;
		for (uint32_t c = 0; chart >= 0 && c < 3; ++c) {
			const xatlasVertex* v = &mesh->vertexArray[mesh->indexArray[3 * t + c]];
			out->corner_uv[6 * (size_t)t + 2 * c] = v->uv[0];
			out->corner_uv[6 * (size_t)t + 2 * c + 1] = v->uv[1];
		}
	}
	return true;
}

void emissive_packing_free(EmissivePacking* packing) {
	free(packing->triangle_chart);
	free(packing->corner_uv);
	memset(packing, 0, sizeof *packing);
}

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

void emissive_packing_corner_uvs(const EmissivePacking* packing, uint32_t triangle_count,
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
