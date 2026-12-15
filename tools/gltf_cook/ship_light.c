#include "ship_light.h"

#include "cooked_glb.h"
#include "emissive_light_bake.h"
#include "emissive_light_blob.h"
#include "emissive_light_model.h"
#include "emissive_light_trace.h"
#include "interior_light.h"
#include "light_block.h"
#include "light_pack.h"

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
#define DEFAULT_PROFILE_SET "hidden_by_profile.default"
/* The triangles that the bake leaves out are on this part slot. Any slot
 * works, because no ray of the bake shows a part. */
#define LEFT_OUT_SLOT 0

static const LightBlockKind kBlock = { .marker = LIGHT_BLOCK_SHIP_MARKER,
									   .marker_version = SHIP_LIGHT_BAKE_VERSION,
									   .pack_part = LIGHT_PACK_SHIP_LIGHT_BLOCK,
									   .name = BAKE_NAME };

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

/* Marks the triangles of the parts that the model's default profile hides.
 * Returns a new array with one slot per level-0 triangle
 * (InteriorSurfaceInput.left_out), and the number of marked triangles in
 * *count. Returns NULL when out of memory. */
static uint8_t* default_profile_hidden(const AeronFlightModel* model, uint32_t* count) {
	const uint32_t triangle_count = model->render.index_count / 3;
	uint8_t* left_out = malloc(triangle_count ? triangle_count : 1);
	*count = 0;
	if (!left_out)
		return NULL;
	memset(left_out, EMISSIVE_TRACE_NO_PART, triangle_count ? triangle_count : 1);
	const AeronFlightComponentSet* hidden = NULL;
	for (uint32_t s = 0; s < model->component_set_count; ++s)
		if (strcmp(model->component_sets[s].name, DEFAULT_PROFILE_SET) == 0)
			hidden = &model->component_sets[s];
	for (uint32_t t = 0; hidden && t < triangle_count; ++t) {
		const uint32_t component = emissive_triangle_component(model, t);
		if (component < 256 && (hidden->members[component / 32] & (1u << (component % 32)))) {
			left_out[t] = LEFT_OUT_SLOT;
			++*count;
		}
	}
	return left_out;
}

/* Makes the light scale of each material: 0 for the materials with a
 * skipped tag, and 1 for the others. *scales stays NULL when no material is
 * skipped. *count gets the number of materials with a skipped tag.
 * Returns false when out of memory. */
static bool skipped_scales(const AeronGltfModel* render, const ShipLightSkippedTags* skipped, float** scales,
						   uint32_t* count) {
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

bool ship_light_input_hash(const uint64_t denoiser_hash[2], const uint8_t* glb, size_t size,
						   const char* effects_dir, const ShipLightSkippedTags* skipped,
						   const AeronEmissiveLightSamples* samples, uint64_t hash[2]) {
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
		const XXH128_hash_t digest = XXH3_128bits_digest(state);
		hash[0] = digest.low64;
		hash[1] = digest.high64;
	}
	free(bare);
	free(tags);
	XXH3_freeState(state);
	return ok;
}

ShipLightResult ship_light_bake_glb(const uint8_t* glb, size_t size, const char* name,
									const ShipLightSkippedTags* skipped,
									const AeronEmissiveLightSamples* samples, const char* effects_dir,
									int jobs, AeronEmissiveLightGpu* gpu, const char* debug_dir,
									uint8_t** out, size_t* out_size, ShipLightReport* report) {
	const uint64_t start = Aeron_NowUs();
	*out = NULL;
	*out_size = 0;
	memset(report, 0, sizeof *report);
	jobs = jobs > 0 ? jobs : 1;

	Glb g = { 0 };
	int* components = NULL;
	int count = 0, root = 0;
	uint8_t* bare = NULL;
	size_t bare_size = 0;
	AeronFlightModel model;
	bool have_model = false;
	AeronFaceBvh* bvh = NULL;
	EmissiveTracer* tracer = NULL;
	uint8_t* left_out = NULL;
	float* scales = NULL;
	ModelTexels texels;
	bool have_texels = false;
	InteriorSurface surface = { 0 };
	uint8_t* block = NULL;
	size_t block_size = 0;
	ShipLightResult result = SHIP_LIGHT_FAILED;
	bool had_light = false;

	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &count)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the file isn't a cooked AERON_flight_model GLB", name);
		goto done;
	}
	cJSON* cooked = glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	/* The game reads one block per model, and replacing the block of a bake
	 * that also wrote probes would leave them without their lightmap. */
	if (light_block_from_other_bake(cooked, kBlock.marker)) {
		result = SHIP_LIGHT_KEPT;
		goto done;
	}
	/* The bake reads the model without its earlier ship light, and the new
	 * block then takes the place of the old one at the end of the file. */
	had_light = light_block_drop(&g, cooked, kBlock.marker);
	if (!glb_serialize(&g, &bare, &bare_size)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		goto done;
	}
	if (!glb_load_uncooked(bare, bare_size, &model)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: the model doesn't load", name);
		goto done;
	}
	have_model = true;
	const AeronGltfModel* render = &model.render;
	const uint32_t triangle_count = render->index_count / 3;
	if (!triangle_count) {
		result = SHIP_LIGHT_NO_SURFACE;
		goto done;
	}
	const AeronFaceBvhGeometry geometry = light_block_render_geometry(&model);
	char error[256];
	if (!model.has_render_data ||
		!AeronFaceBvh_LoadCookedBoxes(model.render_data, model.render_data_size, model.render_mesh_hash,
									  &geometry, &bvh, error, sizeof error))
		bvh = AeronFaceBvh_BuildBoxes(&geometry);
	if (!bvh) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: can't build the render BVH", name);
		goto done;
	}
	uint32_t hidden_triangles = 0, skipped_materials = 0;
	left_out = default_profile_hidden(&model, &hidden_triangles);
	if (!left_out || !skipped_scales(render, skipped, &scales, &skipped_materials)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		goto done;
	}
	tracer = emissive_trace_create(render, bvh, left_out);
	if (!tracer)
		goto done;
	model_texels_open(&texels, render);
	have_texels = true;

	const InteriorSurfaceInput input = {
		.model = &model,
		.tracer = tracer,
		.left_out = left_out,
		.material_scales = scales,
		.texels = &texels,
		.effects_dir = effects_dir,
		.samples = samples ? samples->samples : 0u,
		.hot_samples = samples ? samples->hot_samples : 0u,
		.texel_floor = texel_floor(render, left_out),
		/* A large ship fills the largest lightmap. */
		.max_texels = AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE * AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE,
		.sky_visibility = true,
		/* A model without levels of detail is always drawn at level 0. */
		.levels = cJSON_GetObjectItemCaseSensitive(cooked, "lodData") != NULL,
		.optional = true,
		.bake = BAKE_NAME,
		.jobs = jobs,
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
	if (!aeron_emissive_light_write(surface.block, &block, &block_size)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: out of memory", name);
		goto done;
	}
	const char* problem = light_block_add(&g, root, &kBlock, block, block_size,
										  AeronFaceBvh_MeshHash(&geometry), out, out_size);
	if (problem) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s: %s", name, problem);
		goto done;
	}
	if (debug_dir && !interior_surface_write_images(&surface, BAKE_NAME, debug_dir, name)) {
		free(*out);
		*out = NULL;
		*out_size = 0;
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
			 "(hidden by the default profile), %u material%s skipped%s",
			 (double)surface_report.texels / 1e6, 100.0 * surface.texel, block_size / 1048576.0,
			 surface_report.triangles, triangle_count, levels, hidden_triangles, skipped_materials,
			 skipped_materials == 1 ? "" : "s",
			 surface.emitters.count ? "" : ", no lit surface, so the lightmap only has the sky visibility");
	result = SHIP_LIGHT_BAKED;

done:
	if ((result == SHIP_LIGHT_NO_SURFACE || result == SHIP_LIGHT_TOO_LARGE) && had_light) {
		*out = bare;
		*out_size = bare_size;
		bare = NULL;
	}
	report->seconds = (double)(Aeron_NowUs() - start) / 1e6;
	free(block);
	interior_surface_free(&surface);
	emissive_trace_free(tracer);
	if (have_texels)
		model_texels_close(&texels);
	free(scales);
	free(left_out);
	AeronFaceBvh_Free(bvh);
	if (have_model)
		Aeron_FlightModelFree(&model);
	free(bare);
	free(components);
	glb_free(&g);
	return result;
}

bool ship_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2], uint8_t** pack,
						size_t* pack_size, char* error, size_t error_size) {
	return light_block_extract(glb, size, &kBlock, key, pack, pack_size, error, error_size);
}

bool ship_light_attach(const uint8_t* glb, size_t size, const uint8_t* pack, size_t pack_size,
					   const uint64_t* key, uint8_t** out, size_t* out_size, char* error, size_t error_size) {
	return light_block_attach(glb, size, &kBlock, pack, pack_size, key, out, out_size, error, error_size);
}

bool ship_light_json_has_light(const char* json, size_t size) {
	cJSON* document = cJSON_ParseWithLength(json, size);
	int* components = NULL;
	int count = 0, root = 0;
	const bool found =
		document && glb_flight_hierarchy(document, &root, &components, &count) &&
		light_block_is_from(glb_root_extension(document, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION),
							kBlock.marker);
	free(components);
	cJSON_Delete(document);
	return found;
}

bool aeron_gltf_cook_remove_ship_light(const uint8_t* in, size_t in_size, uint8_t** out, size_t* out_size,
									   bool* removed, char* error, size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int count = 0, root = 0;
	*out = NULL;
	*out_size = 0;
	*removed = false;
	bool ok = glb_parse(in, in_size, &g) && glb_uses_flight_extension(g.json) &&
			  glb_flight_hierarchy(g.json, &root, &components, &count);
	if (!ok) {
		snprintf(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
	} else {
		*removed = light_block_drop(&g, glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION),
									kBlock.marker);
		/* A model must give the same bytes here before and after its bake,
		 * for the bake's key (ship_light_input_hash). Removing the block
		 * sets the buffer's length to the size of the binary chunk. The
		 * cooker's length can be up to 3 bytes shorter, so a model without
		 * a ship light gets the chunk's size too. */
		cJSON* buffer = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(g.json, "buffers"), 0);
		if (g.bin && buffer && !cJSON_GetObjectItemCaseSensitive(buffer, "uri")) {
			cJSON_DeleteItemFromObjectCaseSensitive(buffer, "byteLength");
			ok = cJSON_AddNumberToObject(buffer, "byteLength", (double)g.bin_size) != NULL;
		}
		ok = ok && glb_serialize(&g, out, out_size);
		if (!ok)
			snprintf(error, error_size, "out of memory");
	}
	free(components);
	glb_free(&g);
	return ok;
}
