#include "interior_settings.h"

#include "yaml_json.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Entry {
	char* name;
	uint64_t geometry;
	/* False when the entry has no light strength, so the file's applies. */
	bool has_light_strength;
	InteriorEntry settings;
} Entry;

struct InteriorSettings {
	float light_strength;
	Entry* entries;
	uint32_t count;
	/* `tunnels` holds the names of the tunnel models. The file doesn't have
	 * to give their light strength. */
	char** tunnels;
	uint32_t tunnel_count;
	bool has_tunnel_light_strength;
	float tunnel_light_strength;
};

/* One bit for each key of an entry, to catch keys that are given twice. */
enum {
	KEY_GEOMETRY = 1u << 0,
	KEY_BOX = 1u << 1,
	KEY_BAKE = 1u << 2,
	KEY_FLOOR_REFLECTION = 1u << 3,
	KEY_LIGHT_STRENGTH = 1u << 4,
};

static bool fail(char* error, size_t error_cap, const char* format, ...) {
	va_list args;
	va_start(args, format);
	vsnprintf(error, error_cap, format, args);
	va_end(args);
	return false;
}

static bool same_name(const char* a, const char* b) {
	for (; *a && *b; ++a, ++b) {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
			return false;
	}
	return *a == *b;
}

static char* copy_name(const char* name) {
	const size_t length = strlen(name);
	char* copy = malloc(length + 1);
	if (copy)
		memcpy(copy, name, length + 1);
	return copy;
}

/* Writes the rule for a valid light strength into `text` and returns
 * `text`. The error messages use it. */
static const char* light_strength_rule(char* text, size_t cap) {
	snprintf(text, cap, "light_strength must be a number above 0 and at most %g",
			 (double)INTERIOR_MAX_LIGHT_STRENGTH);
	return text;
}

static bool read_light_strength(const cJSON* item, float* out) {
	if (!cJSON_IsNumber(item) || !(item->valuedouble > 0.0) ||
		item->valuedouble > INTERIOR_MAX_LIGHT_STRENGTH)
		return false;
	*out = (float)item->valuedouble;
	return true;
}

static bool read_vector(const cJSON* item, float out[3]) {
	if (!cJSON_IsArray(item) || cJSON_GetArraySize(item) != 3)
		return false;
	int k = 0;
	for (const cJSON* value = item->child; value; value = value->next, ++k) {
		if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble))
			return false;
		out[k] = (float)value->valuedouble;
	}
	return true;
}

/* The file puts hashes in quotes, because YAML reads an unquoted hash made
 * only of digits as a number. */
static bool read_geometry(const cJSON* item, uint64_t* out) {
	if (!cJSON_IsString(item) || strlen(item->valuestring) != 16)
		return false;
	for (const char* c = item->valuestring; *c; ++c) {
		if (!isxdigit((unsigned char)*c))
			return false;
	}
	*out = strtoull(item->valuestring, NULL, 16);
	return true;
}

static bool read_box(const cJSON* item, InteriorEntry* entry) {
	float center[3], size[3];
	if (!cJSON_IsObject(item) || cJSON_GetArraySize(item) != 2 ||
		!read_vector(cJSON_GetObjectItemCaseSensitive(item, "center"), center) ||
		!read_vector(cJSON_GetObjectItemCaseSensitive(item, "size"), size))
		return false;
	for (int k = 0; k < 3; ++k) {
		if (!(size[k] > 0.0f))
			return false;
		entry->box_min[k] = center[k] - 0.5f * size[k];
		entry->box_max[k] = center[k] + 0.5f * size[k];
	}
	entry->has_box = true;
	return true;
}

/* Reads entry number `index` of the model `name`. `where` is the file name,
 * for the error messages. */
static bool read_entry(const cJSON* object, const char* where, const char* name, int index, Entry* entry,
					   char* error, size_t error_cap) {
	if (!cJSON_IsObject(object))
		return fail(error, error_cap, "%s: %s, entry %d: an entry must be a map of settings", where, name,
					index + 1);
	entry->settings.bake = true;
	entry->settings.floor_reflection = INTERIOR_FLOOR_REFLECTION_AUTO;
	uint32_t keys = 0;
	char strength_rule[96];
	for (const cJSON* item = object->child; item; item = item->next) {
		const char* key = item->string;
		uint32_t bit = 0;
		bool ok = true;
		const char* rule = NULL;
		if (strcmp(key, "geometry") == 0) {
			bit = KEY_GEOMETRY;
			ok = read_geometry(item, &entry->geometry);
			rule = "geometry must be a hash of 16 hex digits in quotes, as printed by aeron_gltf_cook "
				   "--interior-light --find-only --opt";
		} else if (strcmp(key, "box") == 0) {
			bit = KEY_BOX;
			ok = read_box(item, &entry->settings);
			rule = "box must be { center: [x, y, z], size: [x, y, z] }, with sizes above 0";
		} else if (strcmp(key, "bake") == 0) {
			bit = KEY_BAKE;
			ok = cJSON_IsBool(item);
			entry->settings.bake = cJSON_IsTrue(item);
			rule = "bake must be true or false";
		} else if (strcmp(key, "floor_reflection") == 0) {
			bit = KEY_FLOOR_REFLECTION;
			ok = cJSON_IsBool(item);
			entry->settings.floor_reflection =
				cJSON_IsTrue(item) ? INTERIOR_FLOOR_REFLECTION_ON : INTERIOR_FLOOR_REFLECTION_OFF;
			rule = "floor_reflection must be true or false";
		} else if (strcmp(key, "light_strength") == 0) {
			bit = KEY_LIGHT_STRENGTH;
			ok = read_light_strength(item, &entry->settings.light_strength);
			entry->has_light_strength = true;
			rule = light_strength_rule(strength_rule, sizeof strength_rule);
		} else {
			return fail(error, error_cap,
						"%s: %s, entry %d: '%s' isn't a setting. The settings are geometry, box, bake, "
						"floor_reflection and light_strength",
						where, name, index + 1, key);
		}
		if (keys & bit)
			return fail(error, error_cap, "%s: %s, entry %d: %s is given twice", where, name, index + 1, key);
		keys |= bit;
		if (!ok)
			return fail(error, error_cap, "%s: %s, entry %d: %s", where, name, index + 1, rule);
	}
	if (!(keys & KEY_GEOMETRY))
		return fail(error, error_cap,
					"%s: %s, entry %d: the entry has no geometry hash. aeron_gltf_cook --interior-light "
					"<model.glb> --find-only --opt <model.opt> prints the hash of a model",
					where, name, index + 1);
	return true;
}

static bool add_entries(InteriorSettings* settings, const cJSON* list, const char* where, char* error,
						size_t error_cap) {
	const char* name = list->string;
	for (uint32_t i = 0; i < settings->count; ++i) {
		if (same_name(settings->entries[i].name, name))
			return fail(error, error_cap,
						"%s: the model %s is listed twice. List all its entries under one name", where, name);
	}
	if (!cJSON_IsArray(list) || cJSON_GetArraySize(list) < 1)
		return fail(error, error_cap, "%s: %s must have a list of entries, each starting with '- geometry:'",
					where, name);
	const uint32_t first = settings->count;
	const uint32_t count = (uint32_t)cJSON_GetArraySize(list);
	Entry* entries = realloc(settings->entries, (size_t)(first + count) * sizeof *entries);
	if (!entries)
		return fail(error, error_cap, "%s: out of memory", where);
	settings->entries = entries;
	int index = 0;
	for (const cJSON* item = list->child; item; item = item->next, ++index) {
		Entry* entry = &entries[settings->count];
		memset(entry, 0, sizeof *entry);
		entry->name = copy_name(name);
		if (!entry->name)
			return fail(error, error_cap, "%s: out of memory", where);
		++settings->count;
		if (!read_entry(item, where, name, index, entry, error, error_cap))
			return false;
		for (uint32_t i = first; i + 1 < settings->count; ++i) {
			if (entries[i].geometry == entry->geometry)
				return fail(error, error_cap, "%s: %s has two entries for the geometry %016llx", where, name,
							(unsigned long long)entry->geometry);
		}
	}
	return true;
}

/* Adds the model names in `list` to the tunnels. Refuses a name that is
 * already there. */
static bool add_tunnels(InteriorSettings* settings, const cJSON* list, const char* where, char* error,
						size_t error_cap) {
	if (!cJSON_IsArray(list))
		return fail(error, error_cap, "%s: tunnels: models must be a list of model names", where);
	const uint32_t count = (uint32_t)cJSON_GetArraySize(list);
	char** tunnels =
		realloc(settings->tunnels, (size_t)(settings->tunnel_count + count + 1) * sizeof *tunnels);
	if (!tunnels)
		return fail(error, error_cap, "%s: out of memory", where);
	settings->tunnels = tunnels;
	for (const cJSON* item = list->child; item; item = item->next) {
		if (!cJSON_IsString(item) || !item->valuestring[0])
			return fail(error, error_cap, "%s: tunnels: models must be a list of model names", where);
		for (uint32_t i = 0; i < settings->tunnel_count; ++i) {
			if (same_name(tunnels[i], item->valuestring))
				return fail(error, error_cap, "%s: tunnels: the model %s is listed twice", where,
							item->valuestring);
		}
		tunnels[settings->tunnel_count] = copy_name(item->valuestring);
		if (!tunnels[settings->tunnel_count])
			return fail(error, error_cap, "%s: out of memory", where);
		++settings->tunnel_count;
	}
	return true;
}

static bool read_tunnels(InteriorSettings* settings, const cJSON* section, const char* where, char* error,
						 size_t error_cap) {
	if (!cJSON_IsObject(section))
		return fail(error, error_cap, "%s: tunnels must be a map with light_strength and models", where);
	char strength_rule[96];
	for (const cJSON* item = section->child; item; item = item->next) {
		if (strcmp(item->string, "light_strength") == 0) {
			if (!read_light_strength(item, &settings->tunnel_light_strength))
				return fail(error, error_cap, "%s: tunnels: %s", where,
							light_strength_rule(strength_rule, sizeof strength_rule));
			settings->has_tunnel_light_strength = true;
		} else if (strcmp(item->string, "models") == 0) {
			if (!cJSON_IsNull(item) && !add_tunnels(settings, item, where, error, error_cap))
				return false;
		} else {
			return fail(error, error_cap,
						"%s: tunnels: '%s' isn't a setting. tunnels can only have light_strength and models",
						where, item->string);
		}
	}
	return true;
}

static bool read_settings(InteriorSettings* settings, const cJSON* root, const char* where, char* error,
						  size_t error_cap) {
	if (!cJSON_IsObject(root))
		return fail(error, error_cap, "%s: the file must be a map with light_strength, tunnels and models",
					where);
	char strength_rule[96];
	for (const cJSON* item = root->child; item; item = item->next) {
		if (strcmp(item->string, "light_strength") == 0) {
			if (!read_light_strength(item, &settings->light_strength))
				return fail(error, error_cap, "%s: %s", where,
							light_strength_rule(strength_rule, sizeof strength_rule));
		} else if (strcmp(item->string, "tunnels") == 0) {
			if (!cJSON_IsNull(item) && !read_tunnels(settings, item, where, error, error_cap))
				return false;
		} else if (strcmp(item->string, "models") == 0) {
			if (cJSON_IsNull(item))
				continue;
			if (!cJSON_IsObject(item))
				return fail(error, error_cap, "%s: models must be a map of model names", where);
			for (const cJSON* list = item->child; list; list = list->next) {
				if (!add_entries(settings, list, where, error, error_cap))
					return false;
			}
		} else {
			return fail(error, error_cap,
						"%s: '%s' isn't a setting. The file can only have light_strength, tunnels and models",
						where, item->string);
		}
	}
	return true;
}

InteriorSettings* interior_settings_load(const char* path, char* error, size_t error_cap) {
	/* The message from YamlJson_Load already has the file name. */
	cJSON* root = YamlJson_Load(path, error, error_cap);
	if (!root)
		return NULL;
	InteriorSettings* settings = calloc(1, sizeof *settings);
	if (!settings) {
		snprintf(error, error_cap, "%s: out of memory", path);
	} else {
		settings->light_strength = 1.0f;
		if (!read_settings(settings, root, path, error, error_cap)) {
			interior_settings_free(settings);
			settings = NULL;
		}
	}
	cJSON_Delete(root);
	return settings;
}

void interior_settings_free(InteriorSettings* settings) {
	if (!settings)
		return;
	for (uint32_t i = 0; i < settings->count; ++i)
		free(settings->entries[i].name);
	free(settings->entries);
	for (uint32_t i = 0; i < settings->tunnel_count; ++i)
		free(settings->tunnels[i]);
	free(settings->tunnels);
	free(settings);
}

void interior_settings_entry(const InteriorSettings* settings, const char* name, uint64_t geometry,
							 InteriorEntry* entry) {
	memset(entry, 0, sizeof *entry);
	entry->bake = true;
	entry->floor_reflection = INTERIOR_FLOOR_REFLECTION_AUTO;
	entry->light_strength = 1.0f;
	if (!settings)
		return;
	bool tunnel = false;
	for (uint32_t i = 0; i < settings->tunnel_count && !tunnel; ++i)
		tunnel = same_name(settings->tunnels[i], name);
	const Entry* match = NULL;
	uint32_t name_entries = 0;
	for (uint32_t i = 0; i < settings->count; ++i) {
		const Entry* e = &settings->entries[i];
		if (!same_name(e->name, name))
			continue;
		++name_entries;
		if (geometry && e->geometry == geometry)
			match = e;
	}
	if (match) {
		*entry = match->settings;
		entry->matched = true;
	}
	if (!match || !match->has_light_strength)
		entry->light_strength = tunnel && settings->has_tunnel_light_strength
									? settings->tunnel_light_strength
									: settings->light_strength;
	entry->tunnel = tunnel;
	entry->name_entries = name_entries;
}

uint32_t interior_settings_tunnel_count(const InteriorSettings* settings) {
	return settings ? settings->tunnel_count : 0;
}

const char* interior_settings_tunnel_name(const InteriorSettings* settings, uint32_t index) {
	return settings && index < settings->tunnel_count ? settings->tunnels[index] : NULL;
}
