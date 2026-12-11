#include "emissive_light.h"

#include "cooked_glb.h"
#include "effect_library_texels.h"
#include "emissive_light_bake.h"
#include "emissive_light_blob.h"
#include "light_pack.h"

#include "aeron/asset/flight_emissive_light.h"
#include "aeron/asset/flight_model.h"
#include "aeron/asset/flight_names.h"
#include "aeron/time.h"
#include "tool_log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XXH_INLINE_ALL
#include "xxhash.h"

#define LOG_PREFIX "[aeron_gltf_cook] emissive light: "
#define PROFILE_SET_PREFIX "hidden_by_profile."
#define DEFAULT_TEXEL 0.01f
#define MIN_TEXEL 0.005f
#define MAX_TEXEL 0.05f
#define MAX_LIGHT_SCALE 4.0

bool aeron_emissive_light_craft_hints(const uint8_t* craft_glb, size_t size, AeronEmissiveLightHints* hints) {
	AeronFlightModel craft;
	if (!Aeron_FlightModelBuildSemanticsMemory(craft_glb, size, "craft model", &craft))
		return false;
	const int pilot_eye = Aeron_FlightNameFind(AERON_FLIGHT_HARDPOINT_TYPES, "pilot_eye");
	for (uint32_t c = 0; c < craft.component_count; ++c)
		for (uint32_t h = 0; h < craft.components[c].hardpoint_count; ++h) {
			const AeronFlightHardpoint* hardpoint = &craft.components[c].hardpoints[h];
			if (hardpoint->type != pilot_eye)
				continue;
			hints->has_eye = true;
			hints->eye[0] = hardpoint->position.x;
			hints->eye[1] = hardpoint->position.y;
			hints->eye[2] = hardpoint->position.z;
		}
	/* A profile set names the craft model's own components first, and can
	 * name cockpit components past them. Only those are optional parts of
	 * the cockpit. */
	for (uint32_t s = 0; s < craft.component_set_count; ++s)
		if (strncmp(craft.component_sets[s].name, PROFILE_SET_PREFIX, strlen(PROFILE_SET_PREFIX)) == 0)
			for (uint32_t c = craft.component_count; c < 256; ++c)
				hints->optional_parts[c / 32] |= craft.component_sets[s].members[c / 32] & (1u << (c % 32));
	Aeron_FlightModelFreeSemantics(&craft);
	hints->has_craft_source = glb_bytes_source_hash(craft_glb, size, hints->craft_source);
	return true;
}

void aeron_emissive_light_eye_from_craft_type(const float cockpit_eye_m[3], AeronEmissiveLightHints* hints) {
	hints->has_eye = true;
	hints->eye[0] = cockpit_eye_m[0];
	hints->eye[1] = -cockpit_eye_m[1];
	hints->eye[2] = cockpit_eye_m[2];
}

/* ---- Settings ------------------------------------------------------------ */

static bool read_vec3(const cJSON* array, float out[3]) {
	if (!cJSON_IsArray(array) || cJSON_GetArraySize(array) != 3)
		return false;
	for (int i = 0; i < 3; ++i) {
		const cJSON* item = cJSON_GetArrayItem(array, i);
		if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble))
			return false;
		out[i] = (float)item->valuedouble;
	}
	return true;
}

/* Reads the model root's `emissiveLight` key. Returns false when a value is
 * wrong, with a message in the tool log. */
static bool read_settings(const cJSON* key, EmissiveBakeSettings* settings) {
	settings->texel = DEFAULT_TEXEL;
	if (!key)
		return true;
	if (!cJSON_IsObject(key)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "`emissiveLight` must be an object");
		return false;
	}
	const cJSON* texel = cJSON_GetObjectItemCaseSensitive(key, "texel");
	if (texel) {
		if (!cJSON_IsNumber(texel) || !(texel->valuedouble >= MIN_TEXEL && texel->valuedouble <= MAX_TEXEL)) {
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "`emissiveLight.texel` must be from %g to %g metres",
						  MIN_TEXEL, MAX_TEXEL);
			return false;
		}
		settings->texel = (float)texel->valuedouble;
	}
	const cJSON* box = cJSON_GetObjectItemCaseSensitive(key, "box");
	if (box) {
		float centre[3], size[3];
		if (!cJSON_IsObject(box) || !read_vec3(cJSON_GetObjectItemCaseSensitive(box, "center"), centre) ||
			!read_vec3(cJSON_GetObjectItemCaseSensitive(box, "size"), size) || !(size[0] > 0.0f) ||
			!(size[1] > 0.0f) || !(size[2] > 0.0f)) {
			ToolLog_Write(TOOL_LOG_ERROR,
						  LOG_PREFIX "`emissiveLight.box` needs a `center` and a `size` of three "
									 "numbers, and the size must be positive");
			return false;
		}
		/* glTF axes to Aeron axes: (x, y, z) becomes (-x, -z, y). */
		const float aeron_centre[3] = { -centre[0], -centre[2], centre[1] };
		const float aeron_size[3] = { size[0], size[2], size[1] };
		for (int i = 0; i < 3; ++i) {
			settings->box_min[i] = aeron_centre[i] - 0.5f * aeron_size[i];
			settings->box_max[i] = aeron_centre[i] + 0.5f * aeron_size[i];
		}
		settings->has_box = true;
	}
	return true;
}

/* Reads each material's `emissiveLightScale` into a new array. *scales stays
 * NULL when no material has one. Returns false when a value is wrong, with
 * a message in the tool log, or when out of memory. */
static bool read_light_scales(const cJSON* json, float** scales) {
	*scales = NULL;
	const cJSON* materials = cJSON_GetObjectItemCaseSensitive(json, "materials");
	const int count = cJSON_GetArraySize(materials);
	for (int m = 0; m < count; ++m) {
		const cJSON* material = cJSON_GetArrayItem(materials, m);
		const cJSON* extension = cJSON_GetObjectItemCaseSensitive(
			cJSON_GetObjectItemCaseSensitive(material, "extensions"), AERON_FLIGHT_MODEL_EXTENSION);
		const cJSON* scale = cJSON_GetObjectItemCaseSensitive(extension, "emissiveLightScale");
		if (!scale)
			continue;
		if (!cJSON_IsNumber(scale) || !(scale->valuedouble >= 0.0 && scale->valuedouble <= MAX_LIGHT_SCALE)) {
			const cJSON* name = cJSON_GetObjectItemCaseSensitive(material, "name");
			ToolLog_Write(TOOL_LOG_ERROR,
						  LOG_PREFIX "material %d (%s): `emissiveLightScale` must be from 0 to %g", m,
						  cJSON_IsString(name) ? name->valuestring : "no name", MAX_LIGHT_SCALE);
			free(*scales);
			*scales = NULL;
			return false;
		}
		if (!*scales) {
			*scales = malloc((size_t)count * sizeof **scales);
			if (!*scales) {
				ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
				return false;
			}
			for (int i = 0; i < count; ++i)
				(*scales)[i] = 1.0f;
		}
		(*scales)[m] = (float)scale->valuedouble;
	}
	return true;
}

/* ---- The GLB ------------------------------------------------------------- */

static cJSON* root_extension(cJSON* json, int root, const char* name) {
	const cJSON* node = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(json, "nodes"), root);
	return cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(node, "extensions"), name);
}

/* Removes the model's old block. When its buffer view is the last one and
 * ends the binary chunk, as after an earlier bake, the view and its bytes go
 * too. */
static void drop_old_block(Glb* glb, int root) {
	cJSON* cooked = root_extension(glb->json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	cJSON* reference = cJSON_GetObjectItemCaseSensitive(cooked, "emissiveLightData");
	const cJSON* view = cJSON_GetObjectItemCaseSensitive(reference, "bufferView");
	if (!reference)
		return;
	cJSON* views = cJSON_GetObjectItemCaseSensitive(glb->json, "bufferViews");
	if (cJSON_IsNumber(view) && view->valueint == cJSON_GetArraySize(views) - 1) {
		const cJSON* last = cJSON_GetArrayItem(views, view->valueint);
		const cJSON* offset = cJSON_GetObjectItemCaseSensitive(last, "byteOffset");
		const cJSON* length = cJSON_GetObjectItemCaseSensitive(last, "byteLength");
		const double end = (cJSON_IsNumber(offset) ? offset->valuedouble : 0.0) +
						   (cJSON_IsNumber(length) ? length->valuedouble : -1.0);
		cJSON* buffer = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(glb->json, "buffers"), 0);
		const cJSON* buffer_index = cJSON_GetObjectItemCaseSensitive(last, "buffer");
		/* A GLB file pads its binary chunk to 4 bytes, so up to 3 bytes of
		 * padding can follow the view. */
		const double padding = (double)glb->bin_size - end;
		if (cJSON_IsNumber(offset) && cJSON_IsNumber(length) && padding >= 0.0 && padding < 4.0 &&
			(!buffer_index || (cJSON_IsNumber(buffer_index) && buffer_index->valueint == 0)) && buffer) {
			glb->bin_size = (size_t)offset->valuedouble;
			cJSON_DeleteItemFromArray(views, view->valueint);
			cJSON_DeleteItemFromObjectCaseSensitive(buffer, "byteLength");
			cJSON_AddNumberToObject(buffer, "byteLength", (double)glb->bin_size);
		}
	}
	cJSON_DeleteItemFromObjectCaseSensitive(cooked, "emissiveLightData");
}

/* Returns the triangles of the model's render mesh, which the block is
 * baked for. */
static AeronFaceBvhGeometry render_geometry(const AeronFlightModel* model) {
	const AeronGltfModel* render = &model->render;
	return (AeronFaceBvhGeometry) {
		.positions = render->vertex_count ? render->vertices[0].pos : NULL,
		.position_stride = sizeof *render->vertices,
		.position_count = render->vertex_count,
		.triangles = render->indices,
		.triangle_stride = 3 * sizeof *render->indices,
		.triangle_count = render->index_count / 3,
	};
}

/* Adds `block` to the model as its `emissiveLightData`, writes the model to
 * *out, and loads it the way a game does to check that the block fits the
 * model. Returns NULL, or what went wrong. The bake and
 * aeron_gltf_cook_emissive_light_attach both end with this, so a light
 * pack gives the same model as the bake that it comes from. */
static const char* add_block(Glb* glb, int root, const uint8_t* block, size_t block_size, uint64_t mesh_hash,
							 uint8_t** out, size_t* out_size) {
	uint32_t view = 0;
	if (!glb_append_view(glb, block, block_size, &view) ||
		!glb_add_reference(glb_cooked_extension(glb->json, root), "emissiveLightData", "meshHash", view,
						   mesh_hash) ||
		!glb_serialize(glb, out, out_size))
		return "out of memory";
	AeronFlightModel model;
	const char* problem = NULL;
	if (!Aeron_FlightModelBuildMemory(*out, *out_size, "emissive light", &model)) {
		problem = "the model doesn't load with its block";
	} else {
		if (!model.emissive_light)
			problem = "the model loads without its block";
		Aeron_FlightModelFree(&model);
	}
	if (problem) {
		free(*out);
		*out = NULL;
		*out_size = 0;
	}
	return problem;
}

bool aeron_emissive_light_wanted(const char* json) {
	/* Most models don't have the key, and parsing their JSON is slow. */
	if (!strstr(json, "\"emissiveLight\""))
		return false;
	cJSON* document = cJSON_Parse(json);
	int* components = NULL;
	int count = 0;
	int root = 0;
	const bool wanted =
		document && glb_uses_flight_extension(document) &&
		glb_flight_hierarchy(document, &root, &components, &count) &&
		cJSON_GetObjectItemCaseSensitive(root_extension(document, root, AERON_FLIGHT_MODEL_EXTENSION),
										 "emissiveLight") != NULL;
	free(components);
	cJSON_Delete(document);
	return wanted;
}

/* Adds the size and contents of `path` to `state`, or a size of -1 if the
 * file doesn't exist. Returns false on a read error. */
static bool hash_file(XXH3_state_t* state, const char* path) {
	FILE* f = fopen(path, "rb");
	long long size = -1;
	bool ok =
		f == NULL || (fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0);
	XXH3_128bits_update(state, &size, sizeof size);
	uint8_t buffer[1 << 16];
	size_t n;
	while (ok && f && (n = fread(buffer, 1, sizeof buffer, f)) > 0)
		XXH3_128bits_update(state, buffer, n);
	if (f) {
		ok = ok && !ferror(f);
		fclose(f);
	}
	return ok;
}

/* Adds to `names` the value of every `library` key in `node`, at any depth,
 * without duplicates. Some may be libraries that the bake doesn't read,
 * which only makes the hash change when it doesn't need to. */
static bool find_libraries(const cJSON* node, const char*** names, size_t* count) {
	const cJSON* child;
	cJSON_ArrayForEach(child, node) {
		if (child->string && strcmp(child->string, "library") == 0 && cJSON_IsString(child)) {
			size_t k = 0;
			while (k < *count && strcmp((*names)[k], child->valuestring) != 0)
				++k;
			if (k == *count) {
				const char** grown = realloc(*names, (*count + 1) * sizeof *grown);
				if (!grown)
					return false;
				*names = grown;
				grown[(*count)++] = child->valuestring;
			}
		} else if ((cJSON_IsObject(child) || cJSON_IsArray(child)) && !find_libraries(child, names, count)) {
			return false;
		}
	}
	return true;
}

void aeron_emissive_light_denoiser_hash(const void* denoiser, size_t size, uint64_t hash[2]) {
	const XXH128_hash_t h = XXH3_128bits(denoiser, size);
	hash[0] = h.low64;
	hash[1] = h.high64;
}

bool aeron_emissive_light_input_hash(const uint64_t denoiser_hash[2], const uint8_t* glb, size_t size,
									 const char* effects_dir, const AeronEmissiveLightHints* hints,
									 const AeronEmissiveLightSamples* samples, bool force, uint64_t hash[2]) {
	Glb g = { 0 };
	const char** libraries = NULL;
	size_t library_count = 0;
	XXH3_state_t* state = XXH3_createState();
	bool ok = state && XXH3_128bits_reset(state) == XXH_OK && glb_parse(glb, size, &g) &&
			  find_libraries(g.json, &libraries, &library_count);
	uint64_t source[2];
	const bool has_source = ok && glb_source_hash(g.json, source);
	if (ok) {
		/* The samples that the bake takes, with the defaults filled in, so
		 * that a new default changes the hash. */
		const uint32_t light_samples =
			samples && samples->samples ? samples->samples : EMISSIVE_LIGHT_SAMPLES;
		const uint32_t hot_samples =
			samples && samples->hot_samples ? samples->hot_samples : EMISSIVE_LIGHT_HOT_SAMPLES;
		const uint32_t numbers[] = { EMISSIVE_LIGHT_BAKE_VERSION,
									 AERON_FLIGHT_EMISSIVE_LIGHT_VERSION,
									 force,
									 hints->has_eye,
									 light_samples,
									 hot_samples,
									 has_source,
									 hints->has_craft_source };
		XXH3_128bits_update(state, numbers, sizeof numbers);
		XXH3_128bits_update(state, denoiser_hash, 2 * sizeof *denoiser_hash);
		if (hints->has_craft_source) {
			XXH3_128bits_update(state, hints->craft_source, sizeof hints->craft_source);
		} else {
			XXH3_128bits_update(state, hints->eye, sizeof hints->eye);
			XXH3_128bits_update(state, hints->optional_parts, sizeof hints->optional_parts);
		}
		if (has_source) {
			XXH3_128bits_update(state, source, sizeof source);
		} else {
			const uint64_t glb_size = size;
			XXH3_128bits_update(state, &glb_size, sizeof glb_size);
			XXH3_128bits_update(state, glb, size);
		}
	}
	/* A model with a source hash doesn't need its effect libraries hashed.
	 * They are made from the installation whose version is in that hash. */
	for (size_t i = 0; ok && !has_source && effects_dir && i < library_count; ++i) {
		XXH3_128bits_update(state, libraries[i], strlen(libraries[i]) + 1);
		for (int file = 0; ok && file < EFFECT_TEXELS_FILES; ++file) {
			char path[4096];
			ok = effect_texels_library_file(effects_dir, libraries[i], file, path, sizeof path) &&
				 hash_file(state, path);
		}
	}
	if (ok) {
		const XXH128_hash_t digest = XXH3_128bits_digest(state);
		hash[0] = digest.low64;
		hash[1] = digest.high64;
	}
	free(libraries);
	glb_free(&g);
	XXH3_freeState(state);
	return ok;
}

bool emissive_hash_libraries(const uint8_t* glb, size_t size, const char* effects_dir, uint64_t hash[2]) {
	Glb g = { 0 };
	const char** libraries = NULL;
	size_t library_count = 0;
	XXH3_state_t* state = XXH3_createState();
	bool ok = state && XXH3_128bits_reset(state) == XXH_OK && glb_parse(glb, size, &g) &&
			  find_libraries(g.json, &libraries, &library_count);
	for (size_t i = 0; ok && effects_dir && i < library_count; ++i) {
		XXH3_128bits_update(state, libraries[i], strlen(libraries[i]) + 1);
		for (int file = 0; ok && file < EFFECT_TEXELS_FILES; ++file) {
			char path[4096];
			ok = effect_texels_library_file(effects_dir, libraries[i], file, path, sizeof path) &&
				 hash_file(state, path);
		}
	}
	if (ok) {
		const XXH128_hash_t digest = XXH3_128bits_digest(state);
		hash[0] = digest.low64;
		hash[1] = digest.high64;
	}
	free(libraries);
	glb_free(&g);
	XXH3_freeState(state);
	return ok;
}

AeronEmissiveLightResult aeron_gltf_cook_emissive_light(const uint8_t* glb, size_t size,
														const char* effects_dir,
														const AeronEmissiveLightHints* hints,
														const AeronEmissiveLightSamples* samples, int jobs,
														AeronEmissiveLightGpu* gpu, bool force, uint8_t** out,
														size_t* out_size, AeronEmissiveLightReport* report) {
	const uint64_t start = Aeron_NowUs();
	memset(report, 0, sizeof *report);
	report->surface_share = -1.0;
	*out = NULL;
	*out_size = 0;

	Glb g = { 0 };
	int* components = NULL;
	int count = 0;
	int root = 0;
	uint8_t* stripped = NULL;
	size_t stripped_size = 0;
	uint8_t* block = NULL;
	size_t block_size = 0;
	AeronFlightModel model;
	bool have_model = false;
	AeronFaceBvh* bvh = NULL;
	AeronFlightEmissiveLight light;
	float* light_scales = NULL;
	EmissiveBakeSettings settings = {
		.hints = *hints, .effects_dir = effects_dir, .jobs = jobs > 0 ? jobs : 1, .gpu = gpu
	};
	if (samples)
		settings.samples = *samples;
	AeronEmissiveLightResult result = AERON_EMISSIVE_LIGHT_FAILED;
	memset(&light, 0, sizeof light);

	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &count)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the file isn't a cooked AERON_flight_model GLB");
		goto done;
	}
	const cJSON* key = cJSON_GetObjectItemCaseSensitive(
		root_extension(g.json, root, AERON_FLIGHT_MODEL_EXTENSION), "emissiveLight");
	if (!key && !force) {
		result = AERON_EMISSIVE_LIGHT_NOT_WANTED;
		goto done;
	}
	if (!read_settings(key, &settings) || !read_light_scales(g.json, &light_scales))
		goto done;
	settings.material_scales = light_scales;
	drop_old_block(&g, root);
	if (!glb_serialize(&g, &stripped, &stripped_size)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "out of memory");
		goto done;
	}
	if (!glb_load_uncooked(stripped, stripped_size, &model)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the model doesn't load");
		goto done;
	}
	have_model = true;
	if (model.has_lod_data) {
		ToolLog_Write(TOOL_LOG_ERROR,
					  LOG_PREFIX "the model has levels of detail, which would use the lightmap "
								 "of other triangles. Set `lods: {generate: false}` on its root.");
		goto done;
	}
	const AeronFaceBvhGeometry geometry = render_geometry(&model);
	if (model.render.index_count >= 3) {
		char error[256];
		if (!model.has_render_data ||
			!AeronFaceBvh_LoadCookedBoxes(model.render_data, model.render_data_size, model.render_mesh_hash,
										  &geometry, &bvh, error, sizeof error))
			bvh = AeronFaceBvh_BuildBoxes(&geometry);
		if (!bvh) {
			ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "can't build the render BVH");
			goto done;
		}
		if (!emissive_light_bake(&model, bvh, &settings, &light, report))
			goto done;
	}

	if (!light.width) {
		*out = stripped;
		*out_size = stripped_size;
		stripped = NULL;
		result = AERON_EMISSIVE_LIGHT_EMPTY;
		goto done;
	}
	const char* problem =
		aeron_emissive_light_write(&light, &block, &block_size)
			? add_block(&g, root, block, block_size, AeronFaceBvh_MeshHash(&geometry), out, out_size)
			: "out of memory";
	if (problem) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "%s", problem);
		goto done;
	}
	report->block_size = block_size;
	result = AERON_EMISSIVE_LIGHT_BAKED;

done:
	report->seconds = (double)(Aeron_NowUs() - start) / 1e6;
	Aeron_FlightEmissiveLightFree(&light);
	AeronFaceBvh_Free(bvh);
	if (have_model)
		Aeron_FlightModelFree(&model);
	free(block);
	free(light_scales);
	free(stripped);
	free(components);
	glb_free(&g);
	return result;
}

/* ---- Light packs --------------------------------------------------------- */

/* Finds the bytes of the buffer view that `reference` names, in the GLB's
 * binary chunk. Returns false when the view isn't inside the chunk. */
static bool view_bytes(const Glb* glb, const cJSON* reference, const uint8_t** bytes, size_t* size) {
	const cJSON* index = cJSON_GetObjectItemCaseSensitive(reference, "bufferView");
	const cJSON* view =
		cJSON_IsNumber(index) && index->valueint >= 0
			? cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(glb->json, "bufferViews"), index->valueint)
			: NULL;
	const cJSON* buffer = cJSON_GetObjectItemCaseSensitive(view, "buffer");
	const cJSON* offset = cJSON_GetObjectItemCaseSensitive(view, "byteOffset");
	const cJSON* length = cJSON_GetObjectItemCaseSensitive(view, "byteLength");
	const double start = cJSON_IsNumber(offset) ? offset->valuedouble : 0.0;
	if (!view || (buffer && (!cJSON_IsNumber(buffer) || buffer->valueint != 0)) || !cJSON_IsNumber(length) ||
		start < 0.0 || length->valuedouble < 0.0 || start + length->valuedouble > (double)glb->bin_size)
		return false;
	*bytes = glb->bin + (size_t)start;
	*size = (size_t)length->valuedouble;
	return true;
}

bool aeron_gltf_cook_emissive_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2],
											uint8_t** pack, size_t* pack_size, char* error,
											size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int count = 0;
	int root = 0;
	bool ok = false;
	*pack = NULL;
	*pack_size = 0;
	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &count)) {
		snprintf(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
		goto done;
	}
	const cJSON* reference = cJSON_GetObjectItemCaseSensitive(
		root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION), "emissiveLightData");
	LightPackPart block = { LIGHT_PACK_LIGHT_BLOCK, NULL, 0 };
	if (reference && cJSON_GetObjectItemCaseSensitive(reference, "interiorLight")) {
		snprintf(error, error_size, "the model's light block comes from the interior light bake");
		goto done;
	}
	if (reference && !view_bytes(&g, reference, &block.bytes, &block.size)) {
		snprintf(error, error_size, "the model's light block isn't inside the file");
		goto done;
	}
	ok = light_pack_write(key, reference ? 0 : LIGHT_PACK_NO_LIGHT, &block, reference ? 1 : 0, pack,
						  pack_size);
	if (!ok)
		snprintf(error, error_size, "out of memory");

done:
	free(components);
	glb_free(&g);
	return ok;
}

bool aeron_gltf_cook_emissive_light_attach(const uint8_t* glb, size_t size, const uint8_t* pack_bytes,
										   size_t pack_size, const uint64_t* key, uint8_t** out,
										   size_t* out_size, bool* has_light, char* error,
										   size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int count = 0;
	int root = 0;
	uint8_t* stripped = NULL;
	size_t stripped_size = 0;
	AeronFlightModel model;
	LightPack pack;
	bool ok = false;
	*out = NULL;
	*out_size = 0;
	*has_light = false;
	if (!light_pack_read(pack_bytes, pack_size, key, &pack, error, error_size))
		return false;
	/* This bake writes one part, the block, or none when it found no
	 * light. */
	const LightPackPart* block = light_pack_find(&pack, LIGHT_PACK_LIGHT_BLOCK);
	const bool no_light = (pack.flags & LIGHT_PACK_NO_LIGHT) != 0;
	if (pack.part_count != (no_light ? 0u : 1u) || (!no_light && !block)) {
		snprintf(error, error_size, "the pack doesn't come from an emissive light bake");
		return false;
	}
	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &count)) {
		snprintf(error, error_size, "the model isn't a cooked AERON_flight_model GLB");
		goto done;
	}
	/* These steps are the bake's, so that the result is the same bytes. */
	drop_old_block(&g, root);
	if (!glb_serialize(&g, &stripped, &stripped_size)) {
		snprintf(error, error_size, "out of memory");
		goto done;
	}
	if (no_light) {
		*out = stripped;
		*out_size = stripped_size;
		stripped = NULL;
		ok = true;
		goto done;
	}
	if (!glb_load_uncooked(stripped, stripped_size, &model)) {
		snprintf(error, error_size, "the model doesn't load");
		goto done;
	}
	const AeronFaceBvhGeometry geometry = render_geometry(&model);
	const uint64_t mesh_hash = AeronFaceBvh_MeshHash(&geometry);
	Aeron_FlightModelFree(&model);
	const char* problem = add_block(&g, root, block->bytes, block->size, mesh_hash, out, out_size);
	if (problem) {
		snprintf(error, error_size, "the pack's light doesn't fit the model: %s", problem);
		goto done;
	}
	*has_light = true;
	ok = true;

done:
	free(stripped);
	free(components);
	glb_free(&g);
	return ok;
}
