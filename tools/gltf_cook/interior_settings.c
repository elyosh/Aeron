#include "interior_settings.h"

#include "yaml_json.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One bit for each setting. */
enum {
	KEY_GEOMETRY = 1u << 0,
	KEY_BOX = 1u << 1,
	KEY_BAKE = 1u << 2,
	KEY_INTERIOR = 1u << 3,
	KEY_SKY_VISIBILITY = 1u << 4,
	KEY_FLOOR_REFLECTION = 1u << 5,
	KEY_LIGHT_STRENGTH = 1u << 6,
};

/* `given` has the KEY_* bits of the settings that the file gives. The other
 * values aren't set. */
typedef struct GivenSettings {
	uint32_t given;
	uint64_t geometry;
	InteriorEntry values;
} GivenSettings;

typedef struct Entry {
	char* name;
	GivenSettings settings;
} Entry;

typedef struct GroupModel {
	char* name;
	uint32_t group;
} GroupModel;

struct InteriorSettings {
	float light_strength;
	Entry* entries;
	uint32_t count;
	GivenSettings* groups;
	uint32_t group_count;
	GroupModel* group_models;
	uint32_t group_model_count;
};

/* An error message starts with the file's name and the name of the group or of
 * the model. */
#define WHERE_CAP 640
#define LIGHT_STRENGTH_RULE "light_strength must be a number above 0 and at most %g"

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

static bool read_interior(const cJSON* item, InteriorEntry* entry) {
	if (!cJSON_IsString(item))
		return false;
	entry->whole_model = strcmp(item->valuestring, "whole_model") == 0;
	return entry->whole_model || strcmp(item->valuestring, "search") == 0;
}

/* Reads one setting of a group or of a model's entry into `out`. Only entries
 * can have a geometry hash and a box. `where` starts the error messages. */
static bool read_setting(const cJSON* item, bool is_entry, GivenSettings* out, const char* where, char* error,
						 size_t error_cap) {
	const char* key = item->string;
	InteriorEntry* values = &out->values;
	char strength_rule[96];
	uint32_t bit = 0;
	bool ok = true;
	const char* rule = NULL;
	if (is_entry && strcmp(key, "geometry") == 0) {
		bit = KEY_GEOMETRY;
		ok = read_geometry(item, &out->geometry);
		rule = "geometry must be a hash of 16 hex digits in quotes, as printed by aeron_gltf_cook "
			   "--interior-light --find-only --opt";
	} else if (is_entry && strcmp(key, "box") == 0) {
		bit = KEY_BOX;
		ok = read_box(item, values);
		rule = "box must be { center: [x, y, z], size: [x, y, z] }, with sizes above 0";
	} else if (strcmp(key, "bake") == 0) {
		bit = KEY_BAKE;
		ok = cJSON_IsBool(item);
		values->bake = cJSON_IsTrue(item);
		rule = "bake must be true or false";
	} else if (strcmp(key, "interior") == 0) {
		bit = KEY_INTERIOR;
		ok = read_interior(item, values);
		rule = "interior must be search or whole_model";
	} else if (strcmp(key, "sky_visibility") == 0) {
		bit = KEY_SKY_VISIBILITY;
		ok = cJSON_IsBool(item);
		values->sky_visibility = cJSON_IsTrue(item);
		rule = "sky_visibility must be true or false";
	} else if (strcmp(key, "floor_reflection") == 0) {
		bit = KEY_FLOOR_REFLECTION;
		ok = cJSON_IsBool(item);
		values->floor_reflection =
			cJSON_IsTrue(item) ? INTERIOR_FLOOR_REFLECTION_ON : INTERIOR_FLOOR_REFLECTION_OFF;
		rule = "floor_reflection must be true or false";
	} else if (strcmp(key, "light_strength") == 0) {
		bit = KEY_LIGHT_STRENGTH;
		ok = read_light_strength(item, &values->light_strength);
		snprintf(strength_rule, sizeof strength_rule, LIGHT_STRENGTH_RULE,
				 (double)INTERIOR_MAX_LIGHT_STRENGTH);
		rule = strength_rule;
	} else {
		return fail(error, error_cap,
					"%s: '%s' isn't a setting. The settings are %s, bake, interior, sky_visibility, "
					"floor_reflection and light_strength",
					where, key, is_entry ? "geometry, box" : "models");
	}
	if (out->given & bit)
		return fail(error, error_cap, "%s: %s is given twice", where, key);
	out->given |= bit;
	return ok || fail(error, error_cap, "%s: %s", where, rule);
}

static bool read_entry(const cJSON* object, const char* where, GivenSettings* entry, char* error,
					   size_t error_cap) {
	if (!cJSON_IsObject(object))
		return fail(error, error_cap, "%s: an entry must be a map of settings", where);
	for (const cJSON* item = object->child; item; item = item->next) {
		if (!read_setting(item, true, entry, where, error, error_cap))
			return false;
	}
	if (!(entry->given & KEY_GEOMETRY))
		return fail(error, error_cap,
					"%s: the entry has no geometry hash. aeron_gltf_cook --interior-light "
					"<model.glb> --find-only --opt <model.opt> prints the hash of a model",
					where);
	return true;
}

/* `file` is the file's name, for the error messages. */
static bool add_entries(InteriorSettings* settings, const cJSON* list, const char* file, char* error,
						size_t error_cap) {
	const char* name = list->string;
	for (uint32_t i = 0; i < settings->count; ++i) {
		if (same_name(settings->entries[i].name, name))
			return fail(error, error_cap,
						"%s: the model %s is listed twice. List all its entries under one name", file, name);
	}
	if (!cJSON_IsArray(list) || cJSON_GetArraySize(list) < 1)
		return fail(error, error_cap, "%s: %s must have a list of entries, each starting with '- geometry:'",
					file, name);
	const uint32_t first = settings->count;
	const uint32_t count = (uint32_t)cJSON_GetArraySize(list);
	Entry* entries = realloc(settings->entries, (size_t)(first + count) * sizeof *entries);
	if (!entries)
		return fail(error, error_cap, "%s: out of memory", file);
	settings->entries = entries;
	int number = 0;
	for (const cJSON* item = list->child; item; item = item->next) {
		char where[WHERE_CAP];
		Entry* entry = &entries[settings->count];
		memset(entry, 0, sizeof *entry);
		entry->name = copy_name(name);
		if (!entry->name)
			return fail(error, error_cap, "%s: out of memory", file);
		++settings->count;
		snprintf(where, sizeof where, "%s: %s, entry %d", file, name, ++number);
		if (!read_entry(item, where, &entry->settings, error, error_cap))
			return false;
		for (uint32_t i = first; i + 1 < settings->count; ++i) {
			if (entries[i].settings.geometry == entry->settings.geometry)
				return fail(error, error_cap, "%s: %s has two entries for the geometry %016llx", file, name,
							(unsigned long long)entry->settings.geometry);
		}
	}
	return true;
}

/* Adds the models in `list` to group number `group`. A model can only be in one
 * group. */
static bool add_group_models(InteriorSettings* settings, const cJSON* list, uint32_t group, const char* where,
							 char* error, size_t error_cap) {
	if (!cJSON_IsArray(list))
		return fail(error, error_cap, "%s: models must be a list of model names", where);
	const size_t count = settings->group_model_count + (size_t)cJSON_GetArraySize(list);
	GroupModel* models = realloc(settings->group_models, (count + 1) * sizeof *models);
	if (!models)
		return fail(error, error_cap, "%s: out of memory", where);
	settings->group_models = models;
	for (const cJSON* item = list->child; item; item = item->next) {
		if (!cJSON_IsString(item) || !item->valuestring[0])
			return fail(error, error_cap, "%s: models must be a list of model names", where);
		for (uint32_t i = 0; i < settings->group_model_count; ++i) {
			if (same_name(models[i].name, item->valuestring))
				return fail(error, error_cap, "%s: the model %s is listed twice in the groups", where,
							item->valuestring);
		}
		GroupModel* model = &models[settings->group_model_count];
		*model = (GroupModel) { copy_name(item->valuestring), group };
		if (!model->name)
			return fail(error, error_cap, "%s: out of memory", where);
		++settings->group_model_count;
	}
	return true;
}

static bool add_group(InteriorSettings* settings, const cJSON* object, const char* file, char* error,
					  size_t error_cap) {
	char where[WHERE_CAP];
	snprintf(where, sizeof where, "%s: groups: %s", file, object->string);
	if (!cJSON_IsObject(object))
		return fail(error, error_cap, "%s: a group must be a map of settings with a list of models", where);
	const uint32_t index = settings->group_count;
	GivenSettings* groups = realloc(settings->groups, (size_t)(index + 1) * sizeof *groups);
	if (!groups)
		return fail(error, error_cap, "%s: out of memory", where);
	settings->groups = groups;
	++settings->group_count;
	memset(&groups[index], 0, sizeof *groups);
	for (const cJSON* item = object->child; item; item = item->next) {
		if (strcmp(item->string, "models") == 0
				? !add_group_models(settings, item, index, where, error, error_cap)
				: !read_setting(item, false, &groups[index], where, error, error_cap))
			return false;
	}
	return true;
}

static bool read_settings(InteriorSettings* settings, const cJSON* root, const char* file, char* error,
						  size_t error_cap) {
	if (!cJSON_IsObject(root))
		return fail(error, error_cap, "%s: the file must be a map with light_strength, groups and models",
					file);
	for (const cJSON* item = root->child; item; item = item->next) {
		const bool groups = strcmp(item->string, "groups") == 0;
		if (strcmp(item->string, "light_strength") == 0) {
			if (!read_light_strength(item, &settings->light_strength))
				return fail(error, error_cap, "%s: " LIGHT_STRENGTH_RULE, file,
							(double)INTERIOR_MAX_LIGHT_STRENGTH);
		} else if (groups || strcmp(item->string, "models") == 0) {
			if (cJSON_IsNull(item))
				continue;
			if (!cJSON_IsObject(item))
				return fail(error, error_cap, "%s: %s must be a map of %s names", file, item->string,
							groups ? "group" : "model");
			for (const cJSON* child = item->child; child; child = child->next) {
				if (groups ? !add_group(settings, child, file, error, error_cap)
						   : !add_entries(settings, child, file, error, error_cap))
					return false;
			}
		} else {
			return fail(error, error_cap,
						"%s: '%s' isn't a setting. The file can only have light_strength, groups and models",
						file, item->string);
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
	for (uint32_t i = 0; i < settings->group_model_count; ++i)
		free(settings->group_models[i].name);
	free(settings->group_models);
	free(settings->groups);
	free(settings);
}

/* Replaces the settings of `entry` that `from` gives. */
static void apply(InteriorEntry* entry, const GivenSettings* from) {
	const InteriorEntry* values = &from->values;
	if (from->given & KEY_BOX) {
		entry->has_box = true;
		memcpy(entry->box_min, values->box_min, sizeof entry->box_min);
		memcpy(entry->box_max, values->box_max, sizeof entry->box_max);
	}
	if (from->given & KEY_BAKE)
		entry->bake = values->bake;
	if (from->given & KEY_INTERIOR)
		entry->whole_model = values->whole_model;
	if (from->given & KEY_SKY_VISIBILITY)
		entry->sky_visibility = values->sky_visibility;
	if (from->given & KEY_FLOOR_REFLECTION)
		entry->floor_reflection = values->floor_reflection;
	if (from->given & KEY_LIGHT_STRENGTH)
		entry->light_strength = values->light_strength;
}

void interior_settings_entry(const InteriorSettings* settings, const char* name, uint64_t geometry,
							 InteriorEntry* entry) {
	*entry = (InteriorEntry) { .bake = true,
							   .sky_visibility = true,
							   .floor_reflection = INTERIOR_FLOOR_REFLECTION_AUTO,
							   .light_strength = settings ? settings->light_strength : 1.0f };
	if (!settings)
		return;
	for (uint32_t i = 0; i < settings->group_model_count && !entry->in_group; ++i) {
		const GroupModel* model = &settings->group_models[i];
		if (same_name(model->name, name)) {
			apply(entry, &settings->groups[model->group]);
			entry->in_group = true;
		}
	}
	for (uint32_t i = 0; i < settings->count; ++i) {
		const Entry* e = &settings->entries[i];
		if (!same_name(e->name, name))
			continue;
		++entry->name_entries;
		if (geometry && e->settings.geometry == geometry) {
			apply(entry, &e->settings);
			entry->matched = true;
		}
	}
}

uint32_t interior_settings_group_model_count(const InteriorSettings* settings) {
	return settings ? settings->group_model_count : 0;
}

const char* interior_settings_group_model(const InteriorSettings* settings, uint32_t index) {
	return settings && index < settings->group_model_count ? settings->group_models[index].name : NULL;
}
