/*
 * Reads and writes the ship lights of a cooked model (ship_light.h).
 *
 * The light of the model's default look is its emissive light block,
 * `emissiveLightData`. The lights of the other looks are in the array
 * `shipLightLooks` beside it. They are always written together, at the end
 * of the file, because only the last block of a file can be removed from it.
 */

#include "ship_light.h"

#include "cooked_glb.h"
#include "light_block.h"
#include "light_pack.h"
#include "ship_light_file.h"

#include "aeron/asset/flight_emissive_light.h"
#include "aeron/asset/flight_model.h"
#include "aeron/collision/face_bvh.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROFILE_SET_PREFIX "hidden_by_profile."
#define DEFAULT_PROFILE "default"
#define COMPONENTS 256
#define HIDDEN_WORDS (COMPONENTS / 32)
#define HIDDEN_BYTES (COMPONENTS / 8)
#define KEY_TEXT 33 /* fits 32 hex digits and the terminating zero */

/* Adds the components in the array `list` to `hidden`. Returns false when
 * an item isn't a component. */
static bool read_components(const cJSON* list, uint32_t hidden[HIDDEN_WORDS]) {
	if (!cJSON_IsArray(list))
		return false;
	const cJSON* item;
	cJSON_ArrayForEach(item, list) {
		if (!cJSON_IsNumber(item) || item->valuedouble != item->valueint || item->valueint < 0 ||
			item->valueint >= COMPONENTS)
			return false;
		hidden[item->valueint / 32] |= 1u << (item->valueint % 32);
	}
	return true;
}

/* Reads the components that a profile hides. `profile` is its name as in
 * the component set. Returns false when the model has no such profile. */
static bool read_profile(const cJSON* flight, const char* profile, uint32_t hidden[HIDDEN_WORDS]) {
	char name[AERON_FLIGHT_TAG_MAX];
	memset(hidden, 0, HIDDEN_WORDS * sizeof *hidden);
	const int length = snprintf(name, sizeof name, PROFILE_SET_PREFIX "%s", profile);
	const cJSON* set = length > 0 && (size_t)length < sizeof name
						   ? cJSON_GetObjectItemCaseSensitive(
								 cJSON_GetObjectItemCaseSensitive(flight, "componentSets"), name)
						   : NULL;
	return set && read_components(set, hidden);
}

/* Writes a profile's name as component sets have it: in lower case, with
 * each character outside [a-z0-9_] as a dot and two hex digits. Returns
 * false when it doesn't fit. */
static bool encode_profile(const char* profile, char* out, size_t size) {
	size_t length = 0;
	for (const unsigned char* c = (const unsigned char*)profile; *c; ++c) {
		const unsigned char lower = *c >= 'A' && *c <= 'Z' ? (unsigned char)(*c - 'A' + 'a') : *c;
		const bool plain = (lower >= 'a' && lower <= 'z') || (lower >= '0' && lower <= '9') || lower == '_';
		const int written = snprintf(out + length, size - length, plain ? "%c" : ".%02x", lower);
		if (written < 0 || (size_t)written >= size - length)
			return false;
		length += (size_t)written;
	}
	return length > 0;
}

void ship_light_clip_hidden(uint32_t hidden[HIDDEN_WORDS], int component_count) {
	for (int c = component_count; c < COMPONENTS; ++c)
		hidden[c / 32] &= ~(1u << (c % 32));
}

void ship_light_own_hidden(cJSON* json, int root, int component_count, uint32_t hidden[HIDDEN_WORDS]) {
	read_profile(glb_root_extension(json, root, AERON_FLIGHT_MODEL_EXTENSION), DEFAULT_PROFILE, hidden);
	ship_light_clip_hidden(hidden, component_count);
}

bool ship_light_profile_look(const char* json, size_t size, const char* profile, ShipLightLook* look) {
	char name[AERON_FLIGHT_TAG_MAX];
	cJSON* document = cJSON_ParseWithLength(json, size);
	int* components = NULL;
	int count = 0, root = 0;
	const cJSON* flight = document && glb_flight_hierarchy(document, &root, &components, &count)
							  ? glb_root_extension(document, root, AERON_FLIGHT_MODEL_EXTENSION)
							  : NULL;
	memset(look, 0, sizeof *look);
	bool found = flight && encode_profile(profile, name, sizeof name);
	if (found) {
		const bool is_default = strcmp(name, DEFAULT_PROFILE) == 0;
		const bool has_profile = read_profile(flight, name, look->hidden);
		static const uint32_t none[HIDDEN_WORDS];
		if (!is_default && has_profile && memcmp(look->hidden, none, sizeof none) == 0)
			read_profile(flight, DEFAULT_PROFILE, look->hidden);
		found = has_profile || is_default;
	}
	free(components);
	cJSON_Delete(document);
	return found;
}

static int compare_profile_names(const void* a, const void* b) {
	return strcmp(((const ShipLightProfile*)a)->name, ((const ShipLightProfile*)b)->name);
}

bool ship_light_list_profiles(const char* json, size_t size, const char* craft_json, size_t craft_size,
							  ShipLightProfile** profiles, size_t* count) {
	static const uint32_t none[HIDDEN_WORDS];
	cJSON* document = cJSON_ParseWithLength(json, size);
	cJSON* craft = craft_json ? cJSON_ParseWithLength(craft_json, craft_size) : NULL;
	cJSON* source = craft_json ? craft : document;
	int *components = NULL, *craft_components = NULL;
	int component_count = 0, craft_count = 0, root = 0, craft_root = 0;
	const bool models = document && source &&
						glb_flight_hierarchy(document, &root, &components, &component_count) &&
						glb_flight_hierarchy(source, &craft_root, &craft_components, &craft_count);
	const cJSON* flight =
		models ? glb_root_extension(source, craft_root, AERON_FLIGHT_MODEL_EXTENSION) : NULL;
	const cJSON* sets = cJSON_GetObjectItemCaseSensitive(flight, "componentSets");
	*count = 0;
	*profiles = models ? calloc((size_t)cJSON_GetArraySize(sets) + 1, sizeof **profiles) : NULL;
	const bool ok = *profiles != NULL;
	if (ok) {
		ShipLightProfile* own = &(*profiles)[(*count)++];
		snprintf(own->name, sizeof own->name, DEFAULT_PROFILE);
		read_profile(flight, DEFAULT_PROFILE, own->look.hidden);
		const size_t prefix = strlen(PROFILE_SET_PREFIX);
		const cJSON* set;
		cJSON_ArrayForEach(set, sets) {
			if (strncmp(set->string, PROFILE_SET_PREFIX, prefix) != 0)
				continue;
			const char* name = set->string + prefix;
			ShipLightProfile* added = &(*profiles)[*count];
			if (strcmp(name, DEFAULT_PROFILE) == 0 || strlen(name) >= sizeof added->name ||
				!read_profile(flight, name, added->look.hidden))
				continue;
			snprintf(added->name, sizeof added->name, "%s", name);
			if (memcmp(added->look.hidden, none, sizeof none) == 0)
				added->look = own->look;
			++*count;
		}
		for (size_t i = 0; i < *count; ++i)
			ship_light_clip_hidden((*profiles)[i].look.hidden, component_count);
		qsort(*profiles + 1, *count - 1, sizeof **profiles, compare_profile_names);
	}
	free(components);
	free(craft_components);
	cJSON_Delete(document);
	cJSON_Delete(craft);
	return ok;
}

bool ship_light_pack(const uint64_t key[2], const uint8_t* block, size_t block_size, const uint32_t* hidden,
					 uint8_t** pack, size_t* pack_size) {
	uint8_t bytes[HIDDEN_BYTES] = { 0 };
	for (uint32_t c = 0; hidden && c < COMPONENTS; ++c)
		if (hidden[c / 32] & (1u << (c % 32)))
			bytes[c / 8] |= (uint8_t)(1u << (c % 8));
	const LightPackPart parts[] = { { LIGHT_PACK_SHIP_LIGHT_BLOCK, block, block_size },
									{ LIGHT_PACK_HIDDEN_PARTS, bytes, sizeof bytes } };
	return light_pack_write(key, 0, parts, hidden ? 2 : 1, pack, pack_size);
}

/* `block` points into the pack that the light comes from. */
typedef struct Light {
	uint64_t key[2];
	const uint8_t* block;
	size_t block_size;
	uint32_t hidden[HIDDEN_WORDS];
} Light;

/* Reads the light of a pack for a model whose own `Default` profile hides
 * `own`. Returns false with the reason in `error`. */
static bool read_pack(const ShipLightPack* in, const uint32_t own[HIDDEN_WORDS], Light* light, char* error,
					  size_t error_size) {
	LightPack pack;
	if (!light_pack_read(in->bytes, in->size, NULL, &pack, error, error_size))
		return false;
	const LightPackPart* block = light_pack_find(&pack, LIGHT_PACK_SHIP_LIGHT_BLOCK);
	const LightPackPart* hidden = light_pack_find(&pack, LIGHT_PACK_HIDDEN_PARTS);
	if (!block || pack.part_count != (hidden ? 2u : 1u) || (hidden && hidden->size != HIDDEN_BYTES)) {
		snprintf(error, error_size, "the pack doesn't come from the ship light bake");
		return false;
	}
	memcpy(light->key, pack.key, sizeof light->key);
	light->block = block->bytes;
	light->block_size = block->size;
	memcpy(light->hidden, own, sizeof light->hidden);
	if (hidden) {
		memset(light->hidden, 0, sizeof light->hidden);
		for (uint32_t c = 0; c < COMPONENTS; ++c)
			if (hidden->bytes[c / 8] & (1u << (c % 8)))
				light->hidden[c / 32] |= 1u << (c % 32);
	}
	return true;
}

static void key_text(const uint64_t key[2], char text[KEY_TEXT]) {
	snprintf(text, KEY_TEXT, "%016llx%016llx", (unsigned long long)key[1], (unsigned long long)key[0]);
}

/* Adds a light's block at the end of the file, and its reference to `parent`.
 * `parent` is the cooked object for the default look, and the array
 * `shipLightLooks` for the other looks. */
static bool add_light(Glb* glb, cJSON* parent, bool default_look, const Light* light, uint64_t mesh_hash) {
	char text[KEY_TEXT];
	uint32_t view = 0;
	if (!glb_append_view(glb, light->block, light->block_size, &view))
		return false;
	cJSON* holder = cJSON_CreateObject();
	cJSON* reference = glb_add_reference(holder, "light", "meshHash", view, mesh_hash)
						   ? cJSON_DetachItemFromObjectCaseSensitive(holder, "light")
						   : NULL;
	cJSON_Delete(holder);
	if (!reference)
		return false;
	if (!(default_look ? cJSON_AddItemToObject(parent, LIGHT_BLOCK_KEY, reference)
					   : cJSON_AddItemToArray(parent, reference))) {
		cJSON_Delete(reference);
		return false;
	}
	key_text(light->key, text);
	if (!cJSON_AddNumberToObject(reference, LIGHT_BLOCK_SHIP_MARKER, SHIP_LIGHT_BAKE_VERSION) ||
		!cJSON_AddStringToObject(reference, "key", text))
		return false;
	cJSON* list = cJSON_AddArrayToObject(reference, "hidden");
	for (uint32_t c = 0; list && c < COMPONENTS; ++c) {
		if (!(light->hidden[c / 32] & (1u << (c % 32))))
			continue;
		cJSON* item = cJSON_CreateNumber(c);
		if (!item || !cJSON_AddItemToArray(list, item)) {
			cJSON_Delete(item);
			return false;
		}
	}
	return list != NULL;
}

/* Loads the new model as the game does, and checks that every light fits
 * it. Returns a message when one doesn't, or NULL. */
static const char* check_model(const uint8_t* glb, size_t size, const Light* lights, uint32_t count) {
	AeronFlightModel model;
	if (!Aeron_FlightModelBuildMemory(glb, size, "ship light", &model))
		return "the model doesn't load with its light";
	const char* problem = !model.emissive_light ? "the light doesn't fit the model"
						  : model.light_look_count != (count > 1 ? count : 0)
							  ? "a light of another look can't be read"
							  : NULL;
	for (uint32_t i = 1; i < count && !problem; ++i) {
		AeronFlightEmissiveLight light;
		char detail[192];
		if (Aeron_FlightEmissiveLightRead(lights[i].block, lights[i].block_size, &model.render,
										  model.component_count, &light, detail,
										  sizeof detail) != AERON_FLIGHT_EMISSIVE_LIGHT_OK)
			problem = "the light of another look doesn't fit the model";
		else
			Aeron_FlightEmissiveLightFree(&light);
	}
	Aeron_FlightModelFree(&model);
	return problem;
}

static int compare_lights(const void* a, const void* b) {
	const Light *x = a, *y = b;
	for (int w = 0; w < HIDDEN_WORDS; ++w)
		if (x->hidden[w] != y->hidden[w])
			return x->hidden[w] < y->hidden[w] ? -1 : 1;
	return 0;
}

bool ship_light_write(const uint8_t* glb, size_t size, const ShipLightPack* packs, uint32_t count,
					  uint8_t** out, size_t* out_size, char* error, size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int component_count = 0, root = 0;
	uint8_t* bare = NULL;
	size_t bare_size = 0;
	AeronFlightModel model;
	bool ok = false;
	*out = NULL;
	*out_size = 0;
	if (!count) {
		snprintf(error, error_size, "no light pack was given");
		return false;
	}
	Light* lights = calloc(count, sizeof *lights);
	if (!lights) {
		snprintf(error, error_size, "out of memory");
		goto done;
	}
	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &component_count)) {
		snprintf(error, error_size, "the model isn't a cooked AERON_flight_model GLB");
		goto done;
	}
	cJSON* cooked = glb_cooked_extension(g.json, root);
	if (light_block_from_other_bake(cooked, LIGHT_BLOCK_SHIP_MARKER)) {
		snprintf(error, error_size, "the model already has the light block of another bake");
		goto done;
	}
	uint32_t own[HIDDEN_WORDS];
	ship_light_own_hidden(g.json, root, component_count, own);
	for (uint32_t i = 0; i < count; ++i)
		if (!read_pack(&packs[i], own, &lights[i], error, error_size))
			goto done;
	/* Sort the looks so that the order of the packs doesn't change the file. */
	if (count > 2)
		qsort(lights + 1, count - 1, sizeof *lights, compare_lights);
	for (uint32_t i = 0; i < count; ++i)
		for (uint32_t j = 0; j < i; ++j)
			if (compare_lights(&lights[i], &lights[j]) == 0) {
				snprintf(error, error_size, "two packs are for the same look");
				goto done;
			}
	/* The mesh hash comes from the model without its old light, as it does
	 * in the bake. */
	light_block_drop(&g, cooked, LIGHT_BLOCK_SHIP_MARKER);
	if (!glb_serialize(&g, &bare, &bare_size)) {
		snprintf(error, error_size, "out of memory");
		goto done;
	}
	if (!glb_load_uncooked(bare, bare_size, &model)) {
		snprintf(error, error_size, "the model doesn't load");
		goto done;
	}
	const AeronFaceBvhGeometry geometry = light_block_render_geometry(&model);
	const uint64_t mesh_hash = AeronFaceBvh_MeshHash(&geometry);
	Aeron_FlightModelFree(&model);
	bool added = add_light(&g, cooked, true, &lights[0], mesh_hash);
	cJSON* looks = added && count > 1 ? cJSON_AddArrayToObject(cooked, LIGHT_BLOCK_SHIP_LOOKS) : NULL;
	for (uint32_t i = 1; i < count && added; ++i)
		added = looks && add_light(&g, looks, false, &lights[i], mesh_hash);
	if (!added || !glb_serialize(&g, out, out_size)) {
		snprintf(error, error_size, "out of memory");
		goto done;
	}
	const char* problem = check_model(*out, *out_size, lights, count);
	if (problem) {
		snprintf(error, error_size, "%s", problem);
		free(*out);
		*out = NULL;
		*out_size = 0;
		goto done;
	}
	ok = true;

done:
	free(lights);
	free(bare);
	free(components);
	glb_free(&g);
	return ok;
}

static bool has_key(const cJSON* reference, const char* text) {
	const cJSON* key = cJSON_GetObjectItemCaseSensitive(reference, "key");
	return cJSON_IsString(key) && strcmp(key->valuestring, text) == 0;
}

bool ship_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2], uint8_t** pack,
						size_t* pack_size, char* error, size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int component_count = 0, root = 0;
	char text[KEY_TEXT];
	bool ok = false;
	*pack = NULL;
	*pack_size = 0;
	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &component_count)) {
		snprintf(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
		goto done;
	}
	const cJSON* cooked = glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	const cJSON* first = cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_KEY);
	if (!light_block_is_from(cooked, LIGHT_BLOCK_SHIP_MARKER)) {
		snprintf(error, error_size, "the model has no ship light");
		goto done;
	}
	key_text(key, text);
	const cJSON* reference = has_key(first, text) ? first : NULL;
	const cJSON* look;
	cJSON_ArrayForEach(look, cJSON_GetObjectItemCaseSensitive(
								 cooked, LIGHT_BLOCK_SHIP_LOOKS)) if (!reference && has_key(look, text))
		reference = look;
	/* A model from an older version has one light, without a key. */
	if (!reference && !cJSON_GetObjectItemCaseSensitive(first, "key"))
		reference = first;
	if (!reference) {
		snprintf(error, error_size, "the model has no ship light with the key %s", text);
		goto done;
	}
	const uint8_t* block = NULL;
	size_t block_size = 0;
	if (!glb_view_bytes(&g, cJSON_GetObjectItemCaseSensitive(reference, "bufferView"), &block, &block_size)) {
		snprintf(error, error_size, "the model's light block isn't inside the file");
		goto done;
	}
	uint32_t own[HIDDEN_WORDS], hidden[HIDDEN_WORDS] = { 0 };
	ship_light_own_hidden(g.json, root, component_count, own);
	const cJSON* list = cJSON_GetObjectItemCaseSensitive(reference, "hidden");
	if (list && !read_components(list, hidden)) {
		snprintf(error, error_size, "the light's `hidden` list isn't valid");
		goto done;
	}
	const bool own_profile = !list || memcmp(hidden, own, sizeof own) == 0;
	ok = ship_light_pack(key, block, block_size, own_profile ? NULL : hidden, pack, pack_size);
	if (!ok)
		snprintf(error, error_size, "out of memory");

done:
	free(components);
	glb_free(&g);
	return ok;
}

bool ship_light_matches(const uint8_t* glb, size_t size, const uint64_t (*keys)[2], size_t count) {
	Glb g = { 0 };
	int* components = NULL;
	int component_count = 0, root = 0;
	bool matches = false;
	if (!glb_parse(glb, size, &g) || !glb_flight_hierarchy(g.json, &root, &components, &component_count))
		goto done;
	const cJSON* cooked = glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	if (!light_block_is_from(cooked, LIGHT_BLOCK_SHIP_MARKER)) {
		matches = count == 0;
		goto done;
	}
	const cJSON* first = cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_KEY);
	const cJSON* others = cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_SHIP_LOOKS);
	if (count != (size_t)cJSON_GetArraySize(others) + 1)
		goto done;
	char text[KEY_TEXT];
	key_text(keys[0], text);
	matches = has_key(first, text) || (count == 1 && !cJSON_GetObjectItemCaseSensitive(first, "key"));
	for (size_t i = 1; matches && i < count; ++i) {
		key_text(keys[i], text);
		bool found = false;
		const cJSON* look;
		cJSON_ArrayForEach(look, others) found = found || has_key(look, text);
		matches = found;
	}

done:
	free(components);
	glb_free(&g);
	return matches;
}

bool ship_light_json_has_light(const char* json, size_t size) {
	cJSON* document = cJSON_ParseWithLength(json, size);
	int* components = NULL;
	int count = 0, root = 0;
	const bool found =
		document && glb_flight_hierarchy(document, &root, &components, &count) &&
		light_block_is_from(glb_root_extension(document, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION),
							LIGHT_BLOCK_SHIP_MARKER);
	free(components);
	cJSON_Delete(document);
	return found;
}

bool aeron_gltf_cook_remove_ship_light(const uint8_t* in, size_t in_size, uint8_t** out, size_t* out_size,
									   bool* removed, char* error, size_t error_size) {
	return light_block_remove(in, in_size, LIGHT_BLOCK_SHIP_MARKER, out, out_size, removed, error,
							  error_size);
}
