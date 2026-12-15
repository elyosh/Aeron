#include "cooked_glb.h"

#include "cgltf.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { GLB_MAGIC = 0x46546C67u, GLB_JSON = 0x4E4F534Au, GLB_BIN = 0x004E4942u };

static uint32_t read_u32(const uint8_t* in) {
	return (uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
}

static void write_u32(uint8_t* out, uint32_t value) {
	out[0] = (uint8_t)value;
	out[1] = (uint8_t)(value >> 8);
	out[2] = (uint8_t)(value >> 16);
	out[3] = (uint8_t)(value >> 24);
}

bool glb_parse(const uint8_t* bytes, size_t size, Glb* glb) {
	memset(glb, 0, sizeof *glb);
	if (size < 20 || read_u32(bytes) != GLB_MAGIC || read_u32(bytes + 4) != 2 || read_u32(bytes + 8) != size)
		return false;
	const size_t json_size = read_u32(bytes + 12);
	if (read_u32(bytes + 16) != GLB_JSON || json_size > size - 20)
		return false;
	glb->json = cJSON_ParseWithLength((const char*)bytes + 20, json_size);
	if (!cJSON_IsObject(glb->json))
		return false;
	size_t at = 20 + json_size;
	if (at + 8 <= size && read_u32(bytes + at + 4) == GLB_BIN) {
		const size_t bin_size = read_u32(bytes + at);
		if (bin_size > size - at - 8)
			return false;
		glb->bin = malloc(bin_size ? bin_size : 1);
		if (!glb->bin)
			return false;
		memcpy(glb->bin, bytes + at + 8, bin_size);
		glb->bin_size = bin_size;
		glb->bin_capacity = bin_size;
	}
	return true;
}

void glb_free(Glb* glb) {
	cJSON_Delete(glb->json);
	free(glb->bin);
	memset(glb, 0, sizeof *glb);
}

bool glb_view_bytes(const Glb* glb, const cJSON* index, const uint8_t** bytes, size_t* size) {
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

bool glb_append_view(Glb* glb, const uint8_t* bytes, size_t size, uint32_t* view_index) {
	const size_t offset = (glb->bin_size + 3) & ~(size_t)3;
	if (offset + size > glb->bin_capacity) {
		size_t capacity = glb->bin_capacity ? glb->bin_capacity : 4096;
		while (capacity < offset + size)
			capacity *= 2;
		uint8_t* grown = realloc(glb->bin, capacity);
		if (!grown)
			return false;
		glb->bin = grown;
		glb->bin_capacity = capacity;
	}
	memset(glb->bin + glb->bin_size, 0, offset - glb->bin_size);
	memcpy(glb->bin + offset, bytes, size);
	glb->bin_size = offset + size;

	cJSON* buffers = cJSON_GetObjectItemCaseSensitive(glb->json, "buffers");
	cJSON* views = cJSON_GetObjectItemCaseSensitive(glb->json, "bufferViews");
	if (!buffers) {
		buffers = cJSON_AddArrayToObject(glb->json, "buffers");
		cJSON_AddItemToArray(buffers, cJSON_CreateObject());
	}
	if (!views)
		views = cJSON_AddArrayToObject(glb->json, "bufferViews");
	cJSON* buffer = cJSON_GetArrayItem(buffers, 0);
	cJSON* view = cJSON_CreateObject();
	if (!buffer || !view || cJSON_GetObjectItemCaseSensitive(buffer, "uri"))
		return false;
	cJSON_DeleteItemFromObjectCaseSensitive(buffer, "byteLength");
	cJSON_AddNumberToObject(buffer, "byteLength", (double)glb->bin_size);
	cJSON_AddNumberToObject(view, "buffer", 0);
	cJSON_AddNumberToObject(view, "byteOffset", (double)offset);
	cJSON_AddNumberToObject(view, "byteLength", (double)size);
	*view_index = (uint32_t)cJSON_GetArraySize(views);
	cJSON_AddItemToArray(views, view);
	return true;
}

bool glb_serialize(const Glb* glb, uint8_t** out, size_t* out_size) {
	char* json = cJSON_PrintUnformatted(glb->json);
	if (!json)
		return false;
	const size_t json_size = strlen(json);
	const size_t json_padded = (json_size + 3) & ~(size_t)3;
	const size_t bin_padded = (glb->bin_size + 3) & ~(size_t)3;
	const size_t total = 12 + 8 + json_padded + (glb->bin ? 8 + bin_padded : 0);
	uint8_t* bytes = malloc(total);
	if (!bytes || total > UINT32_MAX) {
		free(json);
		free(bytes);
		return false;
	}
	write_u32(bytes, GLB_MAGIC);
	write_u32(bytes + 4, 2);
	write_u32(bytes + 8, (uint32_t)total);
	write_u32(bytes + 12, (uint32_t)json_padded);
	write_u32(bytes + 16, GLB_JSON);
	memcpy(bytes + 20, json, json_size);
	memset(bytes + 20 + json_size, ' ', json_padded - json_size);
	free(json);
	if (glb->bin) {
		uint8_t* chunk = bytes + 20 + json_padded;
		write_u32(chunk, (uint32_t)bin_padded);
		write_u32(chunk + 4, GLB_BIN);
		memcpy(chunk + 8, glb->bin, glb->bin_size);
		memset(chunk + 8 + glb->bin_size, 0, bin_padded - glb->bin_size);
	}
	*out = bytes;
	*out_size = total;
	return true;
}

bool glb_drop_last_view(Glb* glb, int view) {
	cJSON* views = cJSON_GetObjectItemCaseSensitive(glb->json, "bufferViews");
	if (view != cJSON_GetArraySize(views) - 1)
		return false;
	const cJSON* last = cJSON_GetArrayItem(views, view);
	const cJSON* offset = cJSON_GetObjectItemCaseSensitive(last, "byteOffset");
	const cJSON* length = cJSON_GetObjectItemCaseSensitive(last, "byteLength");
	const cJSON* buffer_index = cJSON_GetObjectItemCaseSensitive(last, "buffer");
	cJSON* buffer = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(glb->json, "buffers"), 0);
	if (!cJSON_IsNumber(offset) || !cJSON_IsNumber(length) || !buffer ||
		offset->valuedouble + length->valuedouble > (double)glb->bin_size ||
		offset->valuedouble + length->valuedouble + 4.0 <= (double)glb->bin_size ||
		(buffer_index && (!cJSON_IsNumber(buffer_index) || buffer_index->valueint != 0)))
		return false;
	glb->bin_size = (size_t)offset->valuedouble;
	cJSON_DeleteItemFromArray(views, view);
	cJSON_DeleteItemFromObjectCaseSensitive(buffer, "byteLength");
	cJSON_AddNumberToObject(buffer, "byteLength", (double)glb->bin_size);
	return true;
}

cJSON* glb_root_extension(cJSON* json, int root, const char* name) {
	const cJSON* node = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(json, "nodes"), root);
	return cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(node, "extensions"), name);
}

cJSON* glb_cooked_extension(cJSON* json, int node_index) {
	cJSON* node = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(json, "nodes"), node_index);
	if (!cJSON_IsObject(node))
		return NULL;
	cJSON* extensions = cJSON_GetObjectItemCaseSensitive(node, "extensions");
	if (!extensions)
		extensions = cJSON_AddObjectToObject(node, "extensions");
	cJSON* cooked = cJSON_GetObjectItemCaseSensitive(extensions, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	return cooked ? cooked : cJSON_AddObjectToObject(extensions, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
}

bool glb_flight_hierarchy(cJSON* json, int* root, int** components, int* component_count) {
	const cJSON* scene_value = cJSON_GetObjectItemCaseSensitive(json, "scene");
	const int scene = cJSON_IsNumber(scene_value) ? scene_value->valueint : 0;
	cJSON* scene_nodes = cJSON_GetObjectItemCaseSensitive(
		cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(json, "scenes"), scene), "nodes");
	const cJSON* root_value = cJSON_GetArrayItem(scene_nodes, 0);
	if (!cJSON_IsNumber(root_value))
		return false;
	*root = root_value->valueint;
	cJSON* children = cJSON_GetObjectItemCaseSensitive(
		cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(json, "nodes"), *root), "children");
	*component_count = cJSON_GetArraySize(children);
	*components = malloc((size_t)(*component_count ? *component_count : 1) * sizeof **components);
	if (!*components)
		return false;
	for (int index = 0; index < *component_count; ++index) {
		const cJSON* child = cJSON_GetArrayItem(children, index);
		if (!cJSON_IsNumber(child))
			return false;
		(*components)[index] = child->valueint;
	}
	return true;
}

bool glb_uses_flight_extension(const cJSON* json) {
	const cJSON* used = cJSON_GetObjectItemCaseSensitive(json, "extensionsUsed");
	const cJSON* item = NULL;
	cJSON_ArrayForEach(item, used) {
		if (cJSON_IsString(item) && strcmp(item->valuestring, AERON_FLIGHT_MODEL_EXTENSION) == 0)
			return true;
	}
	return false;
}

bool glb_add_reference(cJSON* extension, const char* field, const char* hash_field, uint32_t view,
					   uint64_t hash) {
	char text[17];
	snprintf(text, sizeof text, "%016" PRIx64, hash);
	cJSON* reference = cJSON_CreateObject();
	if (!extension || !reference)
		return false;
	cJSON_AddNumberToObject(reference, "version", 1);
	cJSON_AddNumberToObject(reference, "bufferView", view);
	cJSON_AddStringToObject(reference, hash_field, text);
	cJSON_AddItemToObject(extension, field, reference);
	return true;
}

bool glb_set_source_hash(cJSON* json, int root, const uint64_t hash[2]) {
	char text[33];
	snprintf(text, sizeof text, "%016" PRIx64 "%016" PRIx64, hash[1], hash[0]);
	cJSON* cooked = glb_cooked_extension(json, root);
	return cooked && cJSON_AddStringToObject(cooked, "sourceHash", text) != NULL;
}

bool glb_source_hash(cJSON* json, uint64_t hash[2]) {
	int root = 0, component_count = 0;
	int* components = NULL;
	const bool found = glb_flight_hierarchy(json, &root, &components, &component_count);
	free(components);
	if (!found)
		return false;
	const cJSON* node = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(json, "nodes"), root);
	const cJSON* cooked = cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(node, "extensions"), AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	const cJSON* text = cJSON_GetObjectItemCaseSensitive(cooked, "sourceHash");
	return cJSON_IsString(text) && strlen(text->valuestring) == 32 &&
		   sscanf(text->valuestring, "%16" SCNx64 "%16" SCNx64, &hash[1], &hash[0]) == 2;
}

bool glb_bytes_source_hash(const uint8_t* bytes, size_t size, uint64_t hash[2]) {
	Glb glb = { 0 };
	const bool found = glb_parse(bytes, size, &glb) && glb_source_hash(glb.json, hash);
	glb_free(&glb);
	return found;
}

bool glb_load_uncooked(const uint8_t* bytes, size_t size, AeronFlightModel* model) {
	if (!Aeron_FlightModelBuildSemanticsMemory(bytes, size, "cooked GLB", model))
		return false;
	cgltf_options options = { 0 };
	cgltf_data* data = NULL;
	bool ok = cgltf_parse(&options, bytes, size, &data) == cgltf_result_success &&
			  cgltf_load_buffers(&options, data, NULL) == cgltf_result_success &&
			  Aeron_GltfMeshBuildData(data, "cooked GLB", &model->render);
	cgltf_free(data);
	if (!ok)
		Aeron_FlightModelFree(model);
	return ok;
}
