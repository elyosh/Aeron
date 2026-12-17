#include "ship_light.h"

#include "cooked_glb.h"
#include "emissive_light_bake.h"
#include "emissive_light_blob.h"
#include "emissive_light_model.h"
#include "emissive_light_trace.h"
#include "interior_light.h"
#include "light_block.h"
#include "ship_light_file.h"

#include "aeron/asset/flight_model.h"
#include "aeron/collision/face_bvh.h"
#include "aeron/time.h"
#include "tool_log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XXH_INLINE_ALL
#include "xxhash.h"

#define BAKE_NAME "ship light"
#define LOG_PREFIX "[aeron_gltf_cook] " BAKE_NAME ": "
/* The triangles that the bake leaves out are on this part slot. Any slot
 * works, because no ray of the bake shows a part. */
#define LEFT_OUT_SLOT 0

/* The smallest texel is 1 / TEXELS_PER_LENGTH of the model's length, so that
 * a small ship gets about as many texels along its length as a large one.
 * It is at most FLOOR_MOST, the interior bake's floor, and at least
 * FLOOR_LEAST, in metres. At 1 / 300, the gaps between the ribs of a 55 m
 * yacht are still soft. At 50 cm, a fighter has almost no sky occlusion. */
#define TEXELS_PER_LENGTH 600.0f
#define FLOOR_MOST 0.5f
#define FLOOR_LEAST 0.01f

/* Returns the smallest texel size for the model, from the longest side of
 * the box around the triangles that the bake keeps. */
static float texel_floor(const AeronGltfModel* render, const uint8_t* left_out) {
	float min[3] = { INFINITY, INFINITY, INFINITY }, max[3] = { -INFINITY, -INFINITY, -INFINITY };
	for (uint32_t t = 0; t < render->index_count / 3; ++t) {
		if (left_out[t] != EMISSIVE_TRACE_NO_PART)
			continue;
		for (uint32_t c = 0; c < 3; ++c) {
			const float* p = emissive_corner(render, t, c)->pos;
			for (int i = 0; i < 3; ++i) {
				min[i] = fminf(min[i], p[i]);
				max[i] = fmaxf(max[i], p[i]);
			}
		}
	}
	const float length = fmaxf(max[0] - min[0], fmaxf(max[1] - min[1], max[2] - min[2]));
	return length > 0.0f ? fminf(FLOOR_MOST, fmaxf(FLOOR_LEAST, length / TEXELS_PER_LENGTH)) : FLOOR_MOST;
}

/* Marks the triangles of the parts in `hidden`. Returns a new array with one
 * slot per level-0 triangle (InteriorSurfaceInput.left_out), and the number
 * of marked triangles in *count. Returns NULL when out of memory. */
static uint8_t* mark_hidden(const AeronFlightModel* model, const uint32_t hidden[8], uint32_t* count) {
	const uint32_t triangle_count = model->render.index_count / 3;
	uint8_t* left_out = malloc(triangle_count ? triangle_count : 1);
	*count = 0;
	if (!left_out)
		return NULL;
	memset(left_out, EMISSIVE_TRACE_NO_PART, triangle_count ? triangle_count : 1);
	for (uint32_t t = 0; t < triangle_count; ++t) {
		const uint32_t component = emissive_triangle_component(model, t);
		if (component < 256 && (hidden[component / 32] & (1u << (component % 32)))) {
			left_out[t] = LEFT_OUT_SLOT;
			++*count;
		}
	}
	return left_out;
}

bool ship_light_material_scales(const AeronGltfModel* render, const ShipLightSkippedTags* skipped,
								float** scales, uint32_t* count) {
	*scales = NULL;
	*count = 0;
	uint32_t mask = 0;
	for (uint32_t k = 0; skipped && k < skipped->count; ++k)
		for (uint32_t g = 0; g < render->tag_groups.count; ++g)
			if (strcmp(render->tag_groups.names[g].name, skipped->names[k]) == 0)
				mask |= 1u << g;
	if (!mask)
		return true;
	*scales = malloc((render->material_count ? render->material_count : 1) * sizeof **scales);
	if (!*scales)
		return false;
	for (uint32_t m = 0; m < render->material_count; ++m) {
		const AeronGltfMaterial* material = &render->materials[m];
		const bool skip = (material->tag_groups & mask) != 0;
		(*scales)[m] = skip ? 0.0f : 1.0f;
		*count += skip;
	}
	return true;
}

static int compare_names(const void* a, const void* b) {
	return strcmp(*(const char* const*)a, *(const char* const*)b);
}

/* Finds the components that a bake leaves out: those of `look`, or of the
 * model's own `Default` profile, `own`, when `look` is NULL. Returns whether
 * they are the same as the components of `own`. */
static bool hidden_components(const AeronFlightLook* look, const uint32_t own[8], int component_count,
							  uint32_t hidden[8]) {
	memcpy(hidden, look ? look->hidden : own, 8 * sizeof *hidden);
	ship_light_clip_hidden(hidden, component_count);
	return memcmp(hidden, own, 8 * sizeof *hidden) == 0;
}

/* Does the same for the model in `glb`, and sets *own_profile to the
 * result. Returns false when the GLB can't be parsed. */
static bool glb_hidden_components(const uint8_t* glb, size_t size, const AeronFlightLook* look,
								  uint32_t hidden[8], bool* own_profile) {
	Glb g = { 0 };
	int* components = NULL;
	int count = 0, root = 0;
	const bool ok = glb_parse(glb, size, &g) && glb_flight_hierarchy(g.json, &root, &components, &count);
	if (ok) {
		uint32_t own[8];
		ship_light_own_hidden(g.json, root, count, own);
		*own_profile = hidden_components(look, own, count, hidden);
	}
	free(components);
	glb_free(&g);
	return ok;
}

bool ship_light_input_hash(const uint64_t denoiser_hash[2], const uint8_t* glb, size_t size,
						   const char* effects_dir, const AeronFlightLook* look,
						   const ShipLightSkippedTags* skipped, const AeronEmissiveLightSamples* samples,
						   uint64_t hash[2]) {
	uint32_t hidden[8];
	bool own_profile = true;
	if (look && !glb_hidden_components(glb, size, look, hidden, &own_profile))
		return false;
	uint8_t* bare = NULL;
	size_t bare_size = 0;
	bool removed = false;
	uint64_t libraries[2] = { 0, 0 };
	char error[256];
	const uint32_t tag_count = skipped ? skipped->count : 0;
	const char** tags = malloc((tag_count ? tag_count : 1) * sizeof *tags);
	XXH3_state_t* state = XXH3_createState();
	uint64_t source[2];
	const bool has_source = glb_bytes_source_hash(glb, size, source);
	bool ok = tags && state && XXH3_128bits_reset(state) == XXH_OK &&
			  (has_source || (aeron_gltf_cook_remove_ship_light(glb, size, &bare, &bare_size, &removed, error,
																sizeof error) &&
							  (!effects_dir || emissive_hash_libraries(glb, size, effects_dir, libraries))));
	if (ok) {
		/* The samples that the bake takes, with the defaults filled in, so
		 * that a new default changes the hash. */
		const uint32_t light_samples =
			samples && samples->samples ? samples->samples : EMISSIVE_LIGHT_SAMPLES;
		const uint32_t hot_samples =
			samples && samples->hot_samples ? samples->hot_samples : EMISSIVE_LIGHT_HOT_SAMPLES;
		const uint32_t numbers[] = { SHIP_LIGHT_BAKE_VERSION,
									 AERON_FLIGHT_EMISSIVE_LIGHT_VERSION,
									 light_samples,
									 hot_samples,
									 has_source,
									 tag_count };
		XXH3_128bits_update(state, numbers, sizeof numbers);
		XXH3_128bits_update(state, denoiser_hash, 2 * sizeof *denoiser_hash);
		/* Sorted, so that the caller's order doesn't change the key. */
		for (uint32_t k = 0; k < tag_count; ++k)
			tags[k] = skipped->names[k];
		qsort(tags, tag_count, sizeof *tags, compare_names);
		for (uint32_t k = 0; k < tag_count; ++k)
			XXH3_128bits_update(state, tags[k], strlen(tags[k]) + 1);
		if (has_source) {
			XXH3_128bits_update(state, source, sizeof source);
		} else {
			const uint64_t glb_size = bare_size;
			XXH3_128bits_update(state, libraries, sizeof libraries);
			XXH3_128bits_update(state, &glb_size, sizeof glb_size);
			XXH3_128bits_update(state, bare, bare_size);
		}
		/* The variants follow the hidden components, so a look without
		 * variants has the key that it had before looks could have them. */
		const bool variants = look && ship_light_has_variants(look);
		if (!own_profile || variants)
			XXH3_128bits_update(state, hidden, sizeof hidden);
		if (variants)
			XXH3_128bits_update(state, look->variants, sizeof look->variants);
		const XXH128_hash_t digest = XXH3_128bits_digest(state);
		hash[0] = digest.low64;
		hash[1] = digest.high64;
	}
	free(bare);
	free(tags);
	XXH3_freeState(state);
	return ok;
}

struct ShipLightModel {
	AeronFlightModel model;
	AeronFaceBvh* bvh;
	float* scales;
	uint32_t skipped_materials;
	ModelTexels texels;
	int component_count;
	uint32_t own_hidden[8]; /* hidden by the model's own `Default` profile */
	/* The model's own material of each primitive, because use_materials
	 * replaces column 0 of prim_variant_material. */
	uint32_t* own_materials;
	bool has_levels;
	const char* effects_dir;
};

ShipLightModel* ship_light_open(const uint8_t* glb, size_t size, const char* name,
								const ShipLightSkippedTags* skipped, const char* effects_dir,
								ShipLightResult* result) {
	Glb g = { 0 };
	int* components = NULL;
	int root = 0;
	uint8_t* bare = NULL;
	size_t bare_size = 0;
	*result = SHIP_LIGHT_FAILED;
	ShipLightModel* m = calloc(1, sizeof *m);
	if (!m) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		return NULL;
	}
	m->effects_dir = effects_dir;
	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &m->component_count)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the file isn't a cooked AERON_flight_model GLB", name);
		goto failed;
	}
	cJSON* cooked = glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	/* A model only has the light of one bake. Replacing the block of a bake
	 * that also wrote probes would leave them without their lightmap. */
	if (light_block_from_other_bake(cooked, LIGHT_BLOCK_SHIP_MARKER)) {
		*result = SHIP_LIGHT_KEPT;
		goto failed;
	}
	ship_light_own_hidden(g.json, root, m->component_count, m->own_hidden);
	m->has_levels = cJSON_GetObjectItemCaseSensitive(cooked, "lodData") != NULL;
	/* The bake reads the model without its earlier ship light. */
	light_block_drop(&g, cooked, LIGHT_BLOCK_SHIP_MARKER);
	if (!glb_serialize(&g, &bare, &bare_size)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		goto failed;
	}
	glb_free(&g);
	memset(&g, 0, sizeof g);
	if (!glb_load_uncooked(bare, bare_size, &m->model)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the model doesn't load", name);
		goto failed;
	}
	if (!m->model.render.index_count) {
		*result = SHIP_LIGHT_NO_SURFACE;
		goto loaded_failed;
	}
	const AeronFaceBvhGeometry geometry = light_block_render_geometry(&m->model);
	char error[256];
	if (!m->model.has_render_data ||
		!AeronFaceBvh_LoadCookedBoxes(m->model.render_data, m->model.render_data_size,
									  m->model.render_mesh_hash, &geometry, &m->bvh, error, sizeof error))
		m->bvh = AeronFaceBvh_BuildBoxes(&geometry);
	if (!m->bvh) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: can't build the render BVH", name);
		goto loaded_failed;
	}
	if (!ship_light_material_scales(&m->model.render, skipped, &m->scales, &m->skipped_materials)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		goto loaded_failed;
	}
	const uint32_t prims = m->model.render.total_prim_count;
	m->own_materials = malloc((prims ? prims : 1) * sizeof *m->own_materials);
	if (!m->own_materials) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		goto loaded_failed;
	}
	for (uint32_t p = 0; p < prims; ++p)
		m->own_materials[p] =
			m->model.render.prim_variant_material[(size_t)p * m->model.render.variant_columns];
	model_texels_open(&m->texels, &m->model.render);
	free(bare);
	free(components);
	*result = SHIP_LIGHT_BAKED;
	return m;

loaded_failed:
	free(m->scales);
	AeronFaceBvh_Free(m->bvh);
	Aeron_FlightModelFree(&m->model);
failed:
	free(m);
	free(bare);
	free(components);
	glb_free(&g);
	return NULL;
}

void ship_light_close(ShipLightModel* m) {
	if (!m)
		return;
	model_texels_close(&m->texels);
	free(m->own_materials);
	free(m->scales);
	AeronFaceBvh_Free(m->bvh);
	Aeron_FlightModelFree(&m->model);
	free(m);
}

/* Puts the materials of the look's first variant, or the model's own
 * materials, in column 0 of the variant table. All the code of the bake
 * reads that column. Returns false when the model doesn't have the variant. */
static bool use_materials(ShipLightModel* m, const AeronFlightLook* look) {
	AeronGltfModel* render = &m->model.render;
	uint32_t column = 0;
	for (uint32_t v = 0; look && v < 256 && !column; ++v)
		if (look->variants[v / 32] & (1u << (v % 32)))
			column = v + 1;
	if (column >= render->variant_columns && column)
		return false;
	for (uint32_t p = 0; p < render->total_prim_count; ++p) {
		uint32_t* materials = &render->prim_variant_material[(size_t)p * render->variant_columns];
		materials[0] = column ? materials[column] : m->own_materials[p];
	}
	return true;
}

ShipLightResult ship_light_bake(ShipLightModel* m, const char* name, const AeronFlightLook* look,
								const uint64_t key[2], const AeronEmissiveLightSamples* samples, int jobs,
								AeronEmissiveLightGpu* gpu, const char* debug_dir, uint8_t** pack,
								size_t* pack_size, ShipLightReport* report) {
	const uint64_t start = Aeron_NowUs();
	*pack = NULL;
	*pack_size = 0;
	memset(report, 0, sizeof *report);
	const AeronGltfModel* render = &m->model.render;
	InteriorSurface surface = { 0 };
	EmissiveTracer* tracer = NULL;
	uint8_t* block = NULL;
	size_t block_size = 0;
	ShipLightResult result = SHIP_LIGHT_FAILED;

	AeronFlightLook baked = { 0 };
	uint32_t hidden_triangles = 0;
	if (look)
		baked = *look;
	const bool own_profile = hidden_components(look, m->own_hidden, m->component_count, baked.hidden);
	uint8_t* left_out = mark_hidden(&m->model, baked.hidden, &hidden_triangles);
	if (!use_materials(m, look)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the model doesn't have this skin", name);
		goto done;
	}
	if (!left_out) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		goto done;
	}
	tracer = emissive_trace_create(render, m->bvh, left_out);
	if (!tracer)
		goto done;

	const InteriorSurfaceInput input = {
		.model = &m->model,
		.tracer = tracer,
		.left_out = left_out,
		.material_scales = m->scales,
		.texels = &m->texels,
		.effects_dir = m->effects_dir,
		.samples = samples ? samples->samples : 0u,
		.hot_samples = samples ? samples->hot_samples : 0u,
		.texel_floor = texel_floor(render, left_out),
		/* A large ship fills the largest lightmap. */
		.max_texels = AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE * AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE,
		.sky_visibility = true,
		/* A model without levels of detail is always drawn at level 0. */
		.levels = m->has_levels,
		.optional = true,
		.bake = BAKE_NAME,
		.jobs = jobs > 0 ? jobs : 1,
		.gpu = gpu,
	};
	InteriorSurfaceReport surface_report;
	if (!interior_surface_bake(&input, &surface, &surface_report)) {
		if (surface_report.too_large)
			result = SHIP_LIGHT_TOO_LARGE;
		goto done;
	}
	if (!surface.width) {
		result = SHIP_LIGHT_NO_SURFACE;
		goto done;
	}
	interior_surface_log(BAKE_NAME, name, &surface, &surface_report);
	if (!aeron_emissive_light_write(surface.block, &block, &block_size) ||
		!ship_light_pack(key, block, block_size, &baked, own_profile, pack, pack_size)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		goto done;
	}
	if (debug_dir && !interior_surface_write_images(&surface, BAKE_NAME, debug_dir, name)) {
		free(*pack);
		*pack = NULL;
		*pack_size = 0;
		goto done;
	}
	char levels[96] = "";
	if (surface_report.level_count == 1)
		snprintf(levels, sizeof levels, ", one lower level of %u triangles", surface_report.level_triangles[0]);
	else if (surface_report.level_count)
		snprintf(levels, sizeof levels, ", lower levels of %u and %u triangles",
				 surface_report.level_triangles[0], surface_report.level_triangles[1]);
	snprintf(report->summary, sizeof report->summary,
			 "lightmap of %.2fM texels of %.0f cm (%.1f MiB) on %u of %u triangles%s, %u triangles left out "
			 "(hidden by the profile), %u material%s skipped%s",
			 (double)surface_report.texels / 1e6, 100.0 * surface.texel, block_size / 1048576.0,
			 surface_report.triangles, render->index_count / 3, levels, hidden_triangles,
			 m->skipped_materials, m->skipped_materials == 1 ? "" : "s",
			 surface.emitters.count ? "" : ", no lit surface, so the lightmap only has the sky visibility");
	result = SHIP_LIGHT_BAKED;

done:
	report->seconds = (double)(Aeron_NowUs() - start) / 1e6;
	free(block);
	interior_surface_free(&surface);
	emissive_trace_free(tracer);
	free(left_out);
	return result;
}
