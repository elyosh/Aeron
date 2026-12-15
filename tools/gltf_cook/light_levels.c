#include "light_levels.h"

#include "emissive_light_lightmap.h"
#include "lod_generate.h"
#include "tool_log.h"

#include <stdlib.h>
#include <string.h>

#define NONE 0xFFFFFFFFu
#define NO_UV AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV
#define TILE AERON_FLIGHT_EMISSIVE_LIGHT_TILE

void light_levels_free(LightLevels* levels) {
	free(levels->corners);
	memset(levels, 0, sizeof *levels);
}

/* A SplitModel is the model with its vertices split at the charts' borders. */
typedef struct SplitModel {
	AeronGltfVertex* vertices;
	uint32_t vertex_count;
	uint32_t* indices;
	/* Each vertex has its lightmap UV in `uvs`, and in `corners` one corner
	 * of level 0 that has this vertex and this UV. The corner is NONE for a
	 * vertex that no triangle uses. */
	uint32_t* uvs;
	uint32_t* corners;
} SplitModel;

static void split_free(SplitModel* split) {
	free(split->vertices);
	free(split->indices);
	free(split->uvs);
	free(split->corners);
}

/* Gives each (vertex, lightmap UV) pair of level 0 a vertex of its own. The
 * first corner that uses a vertex keeps the vertex, and a corner with
 * another UV gets a copy. The simplifier then sees two vertices at the
 * same position where two charts meet. */
static bool split_at_charts(const AeronGltfModel* render, const uint32_t* corner_uvs, SplitModel* out) {
	const uint32_t base = render->vertex_count, corners = render->index_count;
	/* Each corner adds at most one copy. */
	const size_t capacity = (size_t)base + corners;
	memset(out, 0, sizeof *out);
	out->vertices = malloc(capacity * sizeof *out->vertices);
	out->indices = malloc((size_t)corners * sizeof *out->indices);
	out->uvs = malloc(capacity * sizeof *out->uvs);
	out->corners = malloc(capacity * sizeof *out->corners);
	/* The copies of a vertex form a chain from the vertex. */
	uint32_t* next = malloc(capacity * sizeof *next);
	if (!out->vertices || !out->indices || !out->uvs || !out->corners || !next) {
		free(next);
		split_free(out);
		return false;
	}
	memcpy(out->vertices, render->vertices, (size_t)base * sizeof *out->vertices);
	for (uint32_t v = 0; v < base; ++v) {
		out->uvs[v] = NO_UV;
		out->corners[v] = NONE;
		next[v] = NONE;
	}
	uint32_t count = base;
	for (uint32_t i = 0; i < corners; ++i) {
		const uint32_t vertex = render->indices[i], uv = corner_uvs[i];
		uint32_t at = vertex;
		if (out->corners[vertex] == NONE) {
			out->uvs[vertex] = uv;
			out->corners[vertex] = i;
		} else {
			while (at != NONE && out->uvs[at] != uv)
				at = next[at];
			if (at == NONE) {
				at = count++;
				out->vertices[at] = render->vertices[vertex];
				out->uvs[at] = uv;
				out->corners[at] = i;
				next[at] = next[vertex];
				next[vertex] = at;
			}
		}
		out->indices[i] = at;
	}
	out->vertex_count = count;
	free(next);
	return true;
}

bool light_levels_generate(const AeronGltfModel* render, const uint32_t* corner_uvs,
						   const int32_t* triangle_chart, const char* bake, LightLevels* out) {
	memset(out, 0, sizeof *out);
	SplitModel split;
	if (!split_at_charts(render, corner_uvs, &split))
		return false;
	/* The simplifier only reads the vertices, the indices and the classes'
	 * ranges of a model whose levels all keep level 0's vertices. */
	AeronGltfModel model = *render;
	model.vertices = split.vertices;
	model.vertex_count = split.vertex_count;
	model.indices = split.indices;
	AeronLodGenerateOptions options = aeron_lod_default_options();
	/* The bake only makes the levels that keep level 0's vertices. A coarse
	 * level makes triangles across everything, charts included. */
	options.level_count = options.coarse_from_level < options.level_count ? options.coarse_from_level
																		 : options.level_count;
	options.seam_keys = split.uvs;
	AeronLodLevel generated[AERON_LOD_MAX_GENERATED];
	const int count = aeron_lod_generate(&model, &options, generated);
	bool ok = count >= 0;
	uint64_t corners = 0;
	for (int l = 0; l < count; ++l)
		corners += generated[l].index_count;
	if (ok && count > 0) {
		out->corners = malloc((size_t)corners * sizeof *out->corners);
		ok = out->corners != NULL && corners <= UINT32_MAX && count <= AERON_GLTF_MAX_LODS;
	}
	uint32_t across = 0;
	for (int l = 0; ok && l < count; ++l) {
		const AeronLodLevel* level = &generated[l];
		AeronFlightEmissiveLightLevel* to = &out->levels[l];
		to->error = level->error;
		to->corner_first = out->corner_count;
		to->corner_count = level->index_count;
		memcpy(to->ranges, level->ranges, sizeof to->ranges);
		uint32_t* corner = &out->corners[out->corner_count];
		for (uint32_t i = 0; i < level->index_count; ++i)
			corner[i] = split.corners[level->indices[i]];
		for (uint32_t i = 0; i + 2 < level->index_count; i += 3) {
			const int32_t chart = triangle_chart[corner[i] / 3];
			across += triangle_chart[corner[i + 1] / 3] != chart || triangle_chart[corner[i + 2] / 3] != chart;
		}
		out->corner_count += level->index_count;
	}
	if (ok)
		out->count = (uint32_t)count;
	if (ok && across) {
		ToolLog_Write(TOOL_LOG_WARNING,
					  "[aeron_gltf_cook] %s: %u triangles of the levels of detail join two charts of the "
					  "lightmap, so the lower levels are drawn without it",
					  bake, across);
		light_levels_free(out);
	}
	for (int l = 0; l < count; ++l)
		aeron_lod_level_free(&generated[l]);
	split_free(&split);
	if (!ok)
		light_levels_free(out);
	return ok;
}

/* ---- The texels that only the levels read --------------------------------- */

typedef struct Fill {
	/* For each texel, `chart` is the chart of the first level-0 triangle
	 * that reads it, or -1. */
	int32_t* chart;
	/* For each texel that no level-0 triangle reads, `wanted` is the chart
	 * of the first level triangle that reads it, or -1. */
	int32_t* wanted;
	/* `shared` is 1 for a texel that the levels read but that belongs to
	 * another chart. */
	uint8_t* shared;
	/* `current` is the chart of the triangle that is being visited. */
	int32_t current;
} Fill;

static void mark_chart(void* context, size_t texel) {
	Fill* fill = context;
	if (fill->chart[texel] < 0)
		fill->chart[texel] = fill->current;
}

static void mark_wanted(void* context, size_t texel) {
	Fill* fill = context;
	if (fill->chart[texel] == fill->current)
		return;
	if (fill->chart[texel] >= 0 || (fill->wanted[texel] >= 0 && fill->wanted[texel] != fill->current))
		fill->shared[texel] = 1;
	else
		fill->wanted[texel] = fill->current;
}

/* Returns the texel of chart `chart` that is nearest to (x, y), or NONE
 * when the chart has no texel. Among texels at the same distance, it
 * returns the first in row order. */
static size_t nearest_of_chart(const int32_t* charts, uint32_t width, uint32_t height, uint32_t x, uint32_t y,
							   int32_t chart) {
	size_t best = (size_t)-1;
	int64_t best_distance = INT64_MAX;
	const int64_t limit = width > height ? width : height;
	/* The search goes through square rings around the texel. A ring at
	 * distance r can't hold a texel nearer than r. */
	for (int64_t r = 1; r <= limit && r * r <= best_distance; ++r) {
		for (int64_t dy = -r; dy <= r; ++dy) {
			const int64_t ty = (int64_t)y + dy;
			if (ty < 0 || ty >= (int64_t)height)
				continue;
			const int64_t step = dy == -r || dy == r ? 1 : 2 * r;
			for (int64_t dx = -r; dx <= r; dx += step) {
				const int64_t tx = (int64_t)x + dx;
				if (tx < 0 || tx >= (int64_t)width)
					continue;
				const size_t at = (size_t)ty * width + (size_t)tx;
				const int64_t distance = dx * dx + dy * dy;
				if (charts[at] == chart && distance < best_distance) {
					best_distance = distance;
					best = at;
				}
			}
		}
	}
	return best;
}

bool light_levels_fill(const LightLevels* levels, const int32_t* triangle_chart,
					   AeronFlightEmissiveLight* light, float* rgb, float* sky, uint64_t** used,
					   LightLevelsFill* report) {
	memset(report, 0, sizeof *report);
	const uint32_t width = light->width, height = light->height;
	const uint32_t tiles_x = width / TILE, tiles_y = height / TILE;
	const size_t texels = (size_t)width * height;
	Fill fill = { .chart = malloc(texels * sizeof *fill.chart),
				  .wanted = malloc(texels * sizeof *fill.wanted),
				  .shared = calloc(texels, 1) };
	uint32_t* tile_of = malloc((size_t)tiles_x * tiles_y * sizeof *tile_of);
	bool ok = fill.chart && fill.wanted && fill.shared && tile_of;
	if (ok) {
		memset(fill.chart, 0xFF, texels * sizeof *fill.chart);
		memset(fill.wanted, 0xFF, texels * sizeof *fill.wanted);
		memset(tile_of, 0xFF, (size_t)tiles_x * tiles_y * sizeof *tile_of);
		for (uint32_t i = 0; i < light->tile_count; ++i)
			tile_of[(size_t)light->tiles[i].y * tiles_x + light->tiles[i].x] = i;
		for (uint32_t t = 0; t < light->corner_count / 3; ++t) {
			const uint32_t* uv = &light->corner_uvs[3 * (size_t)t];
			if (uv[0] == NO_UV || triangle_chart[t] < 0)
				continue;
			fill.current = triangle_chart[t];
			emissive_lightmap_triangle_texels(uv, width, height, mark_chart, &fill);
		}
		for (uint32_t i = 0; i + 2 < levels->corner_count; i += 3) {
			const uint32_t* corner = &levels->corners[i];
			const uint32_t uv[3] = { light->corner_uvs[corner[0]], light->corner_uvs[corner[1]],
									 light->corner_uvs[corner[2]] };
			if (uv[0] == NO_UV || triangle_chart[corner[0] / 3] < 0)
				continue;
			fill.current = triangle_chart[corner[0] / 3];
			emissive_lightmap_triangle_texels(uv, width, height, mark_wanted, &fill);
		}
	}
	uint32_t tile_capacity = light->tile_count;
	for (size_t k = 0; ok && k < texels; ++k) {
		report->shared += fill.shared[k];
		if (fill.wanted[k] < 0)
			continue;
		const uint32_t x = (uint32_t)(k % width), y = (uint32_t)(k / width);
		const size_t from = nearest_of_chart(fill.chart, width, height, x, y, fill.wanted[k]);
		if (from == (size_t)-1)
			continue;
		memcpy(&rgb[3 * k], &rgb[3 * from], 3 * sizeof *rgb);
		if (sky)
			sky[k] = sky[from];
		uint32_t* tile = &tile_of[(size_t)(y / TILE) * tiles_x + x / TILE];
		if (*tile == NONE) {
			if (light->tile_count == tile_capacity) {
				tile_capacity = tile_capacity ? 2 * tile_capacity : 64;
				AeronFlightEmissiveTile* tiles = realloc(light->tiles, (size_t)tile_capacity * sizeof *tiles);
				if (tiles)
					light->tiles = tiles;
				uint64_t* masks = realloc(*used, (size_t)tile_capacity * sizeof *masks);
				if (masks)
					*used = masks;
				ok = tiles && masks;
				if (!ok)
					break;
			}
			*tile = light->tile_count++;
			light->tiles[*tile] = (AeronFlightEmissiveTile) { (uint16_t)(x / TILE), (uint16_t)(y / TILE), 0, 0 };
			(*used)[*tile] = 0;
			++report->tiles;
		}
		(*used)[*tile] |= (uint64_t)1 << (y % TILE * TILE + x % TILE);
		++report->texels;
	}
	free(fill.chart);
	free(fill.wanted);
	free(fill.shared);
	free(tile_of);
	return ok;
}
