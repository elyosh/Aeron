#include "emissive_light.h"

#include "cooked_glb.h"
#include "emissive_light_bake.h"
#include "emissive_light_blob.h"
#include "light_block.h"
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

bool emissive_light_read_settings(const cJSON* key, EmissiveBakeSettings* settings) {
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

bool emissive_light_read_scales(const cJSON* json, float** scales) {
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

/* The cockpit bake's block has no marker. It is the only data that the bake
 * writes, so its light packs hold nothing else. */
static const LightBlockKind kBlock = { .pack_part = LIGHT_PACK_LIGHT_BLOCK, .name = "emissive light" };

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
		cJSON_GetObjectItemCaseSensitive(glb_root_extension(document, root, AERON_FLIGHT_MODEL_EXTENSION),
										 "emissiveLight") != NULL;
	free(components);
	cJSON_Delete(document);
	return wanted;
}

void aeron_emissive_light_denoiser_hash(const void* denoiser, size_t size, uint64_t hash[2]) {
	const XXH128_hash_t h = XXH3_128bits(denoiser, size);
	hash[0] = h.low64;
	hash[1] = h.high64;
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
		glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_EXTENSION), "emissiveLight");
	if (!key && !force) {
		result = AERON_EMISSIVE_LIGHT_NOT_WANTED;
		goto done;
	}
	if (!emissive_light_read_settings(key, &settings) || !emissive_light_read_scales(g.json, &light_scales))
		goto done;
	settings.material_scales = light_scales;
	cJSON* cooked = glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	/* A model only has the light of one bake. Replacing the block of a bake
	 * that also wrote probes would leave them without their lightmap. */
	if (light_block_from_other_bake(cooked, kBlock.marker)) {
		ToolLog_Write(TOOL_LOG_ERROR, LOG_PREFIX "the model already has the light block of another bake");
		goto done;
	}
	light_block_drop(&g, cooked, kBlock.marker);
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
	const AeronFaceBvhGeometry geometry = light_block_render_geometry(&model);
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
	const char* problem = aeron_emissive_light_write(&light, &block, &block_size)
							  ? light_block_add(&g, root, &kBlock, block, block_size,
												AeronFaceBvh_MeshHash(&geometry), out, out_size)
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

bool aeron_gltf_cook_emissive_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2],
											uint8_t** pack, size_t* pack_size, char* error,
											size_t error_size) {
	return light_block_extract(glb, size, &kBlock, key, pack, pack_size, error, error_size);
}

bool aeron_gltf_cook_emissive_light_attach(const uint8_t* glb, size_t size, const uint8_t* pack_bytes,
										   size_t pack_size, const uint64_t* key, uint8_t** out,
										   size_t* out_size, char* error, size_t error_size) {
	return light_block_attach(glb, size, &kBlock, pack_bytes, pack_size, key, out, out_size, error,
							  error_size);
}

bool aeron_gltf_cook_remove_emissive_light(const uint8_t* glb, size_t size, uint8_t** out, size_t* out_size,
										   bool* removed, char* error, size_t error_size) {
	return light_block_remove(glb, size, kBlock.marker, out, out_size, removed, error, error_size);
}
