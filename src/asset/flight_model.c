#include "aeron/asset/flight_model.h"
#include "aeron/asset/flight_names.h"

#include "flight_probes.h"

#include "cJSON.h"
#include "cgltf.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void SDL_Log(const char* fmt, ...);

typedef enum FlightNodeRole {
	FLIGHT_ROLE_NONE,
	FLIGHT_ROLE_MODEL,
	FLIGHT_ROLE_COMPONENT,
	FLIGHT_ROLE_HARDPOINT,
	FLIGHT_ROLE_ENGINE_GLOW,
	FLIGHT_ROLE_COLLISION,
	FLIGHT_ROLE_LIGHT,
	FLIGHT_ROLE_CONTROL,
	FLIGHT_ROLE_INVALID,
} FlightNodeRole;

static const char* node_extension(const cgltf_node* node, const char* name) {
	if (!node)
		return NULL;
	for (cgltf_size index = 0; index < node->extensions_count; ++index) {
		const cgltf_extension* extension = &node->extensions[index];
		if (extension->name && extension->data && strcmp(extension->name, name) == 0)
			return extension->data;
	}
	return NULL;
}

/* Parses the node's AERON_flight_model_cooked extension into *out, or sets
 * *out to NULL when the node has none. Returns false when the extension is
 * not a JSON object. */
static bool parse_cooked_extension(const cgltf_node* node, cJSON** out) {
	const char* extension = node_extension(node, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	*out = extension ? cJSON_ParseWithOpts(extension, NULL, true) : NULL;
	if (extension && !cJSON_IsObject(*out)) {
		cJSON_Delete(*out);
		*out = NULL;
		return false;
	}
	return true;
}

static cJSON* parse_flight_extension(const cgltf_node* node) {
	const char* extension = node_extension(node, AERON_FLIGHT_MODEL_EXTENSION);
	if (!extension)
		return NULL;
	cJSON* object = cJSON_ParseWithOpts(extension, NULL, true);
	if (!cJSON_IsObject(object)) {
		cJSON_Delete(object);
		return NULL;
	}
	return object;
}

static FlightNodeRole json_role(const cJSON* object) {
	const cJSON* role = cJSON_GetObjectItemCaseSensitive(object, "role");
	if (!cJSON_IsString(role) || !role->valuestring)
		return FLIGHT_ROLE_INVALID;
	if (strcmp(role->valuestring, "model") == 0)
		return FLIGHT_ROLE_MODEL;
	if (strcmp(role->valuestring, "component") == 0)
		return FLIGHT_ROLE_COMPONENT;
	if (strcmp(role->valuestring, "hardpoint") == 0)
		return FLIGHT_ROLE_HARDPOINT;
	if (strcmp(role->valuestring, "engineGlow") == 0)
		return FLIGHT_ROLE_ENGINE_GLOW;
	if (strcmp(role->valuestring, "collision") == 0)
		return FLIGHT_ROLE_COLLISION;
	if (strcmp(role->valuestring, "light") == 0)
		return FLIGHT_ROLE_LIGHT;
	if (strcmp(role->valuestring, "control") == 0)
		return FLIGHT_ROLE_CONTROL;
	return FLIGHT_ROLE_INVALID;
}

static bool json_int(const cJSON* value, int32_t* out) {
	if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble) || value->valuedouble < INT32_MIN ||
		value->valuedouble > INT32_MAX || trunc(value->valuedouble) != value->valuedouble)
		return false;
	*out = (int32_t)value->valuedouble;
	return true;
}

static bool json_uint(const cJSON* value, uint32_t* out) {
	if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble) || value->valuedouble < 0.0 ||
		value->valuedouble > UINT32_MAX || trunc(value->valuedouble) != value->valuedouble)
		return false;
	*out = (uint32_t)value->valuedouble;
	return true;
}

/* Reads a name from `list` and stores its value. */
static bool json_flight_name(const cJSON* value, const char* key, AeronFlightNameList list, int32_t* out) {
	const int found = cJSON_IsString(value) ? Aeron_FlightNameFind(list, value->valuestring) : -1;
	if (found < 0) {
		if (cJSON_IsString(value))
			SDL_Log("[flight_model] %s: '%s' isn't a known name", key, value->valuestring);
		else
			SDL_Log("[flight_model] %s must be a name", key);
		return false;
	}
	*out = found;
	return true;
}

/* Reads an array of names from `list` as a bit mask: name n sets bit n. A
   missing array gives 0. */
static bool json_flight_name_mask(const cJSON* value, const char* key, AeronFlightNameList list,
								  uint32_t* out) {
	*out = 0;
	if (!value)
		return true;
	if (!Aeron_FlightNameMask(list, value, out)) {
		SDL_Log("[flight_model] %s must be a list of known names", key);
		return false;
	}
	return true;
}

/* Reads an angle in degrees and rounds it to steps of 1/256 turn. Fails when
   the result is outside [min, max]. Gives `fallback` when the field is
   missing. */
static bool json_degrees_to_turn_steps(const cJSON* object, const char* field, int32_t min, int32_t max,
									   int32_t fallback, int32_t* out) {
	const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, field);
	if (!value) {
		*out = fallback;
		return true;
	}
	const double steps = cJSON_IsNumber(value) && isfinite(value->valuedouble)
							 ? round(value->valuedouble * 256.0 / 360.0)
							 : (double)max + 1.0;
	if (steps < min || steps > max) {
		SDL_Log("[flight_model] %s must be a number of degrees from %.3f to %.3f", field, min * 360.0 / 256.0,
				max * 360.0 / 256.0);
		return false;
	}
	*out = (int32_t)steps;
	return true;
}

static bool json_vector(const cJSON* value, float* out, int count) {
	if (!cJSON_IsArray(value) || cJSON_GetArraySize(value) != count)
		return false;
	for (int index = 0; index < count; ++index) {
		const cJSON* item = cJSON_GetArrayItem(value, index);
		if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) || item->valuedouble < -FLT_MAX ||
			item->valuedouble > FLT_MAX)
			return false;
		out[index] = (float)item->valuedouble;
	}
	return true;
}

static FlightNodeRole node_role(const cgltf_node* node) {
	if (!node_extension(node, AERON_FLIGHT_MODEL_EXTENSION))
		return FLIGHT_ROLE_NONE;
	cJSON* object = parse_flight_extension(node);
	if (!object)
		return FLIGHT_ROLE_INVALID;
	const FlightNodeRole role = json_role(object);
	cJSON_Delete(object);
	return role;
}

static bool finite_node_transform(const cgltf_node* node) {
	if (!node)
		return false;
	if (node->has_translation)
		for (int axis = 0; axis < 3; ++axis)
			if (!isfinite(node->translation[axis]))
				return false;
	if (node->has_rotation)
		for (int axis = 0; axis < 4; ++axis)
			if (!isfinite(node->rotation[axis]))
				return false;
	if (node->has_scale)
		for (int axis = 0; axis < 3; ++axis)
			if (!isfinite(node->scale[axis]))
				return false;
	return true;
}

static bool uniform_positive_transform(const cgltf_node* node) {
	if (!node || node->has_matrix || !finite_node_transform(node))
		return false;
	if (!node->has_scale)
		return true;
	return isfinite(node->scale[0]) && node->scale[0] > 0.0f &&
		   fabsf(node->scale[0] - node->scale[1]) <= 1.0e-6f &&
		   fabsf(node->scale[0] - node->scale[2]) <= 1.0e-6f;
}

static bool identity_rotation_scale(const cgltf_node* node) {
	if (!node)
		return false;
	if (node->has_rotation &&
		(fabsf(node->rotation[0]) > 1.0e-6f || fabsf(node->rotation[1]) > 1.0e-6f ||
		 fabsf(node->rotation[2]) > 1.0e-6f || fabsf(fabsf(node->rotation[3]) - 1.0f) > 1.0e-6f))
		return false;
	return !node->has_scale ||
		   (fabsf(node->scale[0] - 1.0f) <= 1.0e-6f && fabsf(node->scale[1] - 1.0f) <= 1.0e-6f &&
			fabsf(node->scale[2] - 1.0f) <= 1.0e-6f);
}

static void gltf_to_aeron(const float source[3], AeronFlightVec3* out) {
	out->x = -source[0];
	out->y = -source[2];
	out->z = source[1];
}

static void transform_point(const float matrix[16], const float point[3], float out[3]) {
	out[0] = matrix[0] * point[0] + matrix[4] * point[1] + matrix[8] * point[2] + matrix[12];
	out[1] = matrix[1] * point[0] + matrix[5] * point[1] + matrix[9] * point[2] + matrix[13];
	out[2] = matrix[2] * point[0] + matrix[6] * point[1] + matrix[10] * point[2] + matrix[14];
}

static void transform_direction(const float matrix[16], const float direction[3], AeronFlightVec3* out) {
	const float scale = sqrtf(matrix[0] * matrix[0] + matrix[1] * matrix[1] + matrix[2] * matrix[2]);
	float transformed[3] = {
		(matrix[0] * direction[0] + matrix[4] * direction[1] + matrix[8] * direction[2]) / scale,
		(matrix[1] * direction[0] + matrix[5] * direction[1] + matrix[9] * direction[2]) / scale,
		(matrix[2] * direction[0] + matrix[6] * direction[1] + matrix[10] * direction[2]) / scale,
	};
	gltf_to_aeron(transformed, out);
}

static const cgltf_accessor* primitive_position(const cgltf_primitive* primitive) {
	for (cgltf_size index = 0; index < primitive->attributes_count; ++index) {
		const cgltf_attribute* attribute = &primitive->attributes[index];
		if (attribute->type == cgltf_attribute_type_position && attribute->index == 0)
			return attribute->data;
	}
	return NULL;
}

static void bounds_include(AeronFlightBounds* bounds, const AeronFlightVec3* point, bool* initialized) {
	if (!*initialized) {
		bounds->min = bounds->max = *point;
		*initialized = true;
		return;
	}
	if (point->x < bounds->min.x)
		bounds->min.x = point->x;
	if (point->y < bounds->min.y)
		bounds->min.y = point->y;
	if (point->z < bounds->min.z)
		bounds->min.z = point->z;
	if (point->x > bounds->max.x)
		bounds->max.x = point->x;
	if (point->y > bounds->max.y)
		bounds->max.y = point->y;
	if (point->z > bounds->max.z)
		bounds->max.z = point->z;
}

static bool transform_descriptor_geometry(const float matrix[16], const float span[3], const float center[3],
										  const float bounds_min[3], const float bounds_max[3],
										  AeronFlightComponent* component) {
	/* Span is kept signed as authored: stock OPT descriptors include negative
	 * span components, and the games read them as stored. */
	for (int axis = 0; axis < 3; ++axis)
		if (!isfinite(span[axis]) || bounds_min[axis] > bounds_max[axis])
			return false;

	float transformed_center[3];
	transform_point(matrix, center, transformed_center);
	gltf_to_aeron(transformed_center, &component->descriptor_center);

	/* Span is an axis-aligned size, so rotation contributes through absolute matrix coefficients. */
	const float transformed_span[3] = {
		fabsf(matrix[0]) * span[0] + fabsf(matrix[4]) * span[1] + fabsf(matrix[8]) * span[2],
		fabsf(matrix[1]) * span[0] + fabsf(matrix[5]) * span[1] + fabsf(matrix[9]) * span[2],
		fabsf(matrix[2]) * span[0] + fabsf(matrix[6]) * span[1] + fabsf(matrix[10]) * span[2],
	};
	component->descriptor_span = (AeronFlightVec3) {
		.x = transformed_span[0],
		.y = transformed_span[2],
		.z = transformed_span[1],
	};

	bool have_bounds = false;
	for (int corner = 0; corner < 8; ++corner) {
		const float point[3] = {
			(corner & 1) ? bounds_max[0] : bounds_min[0],
			(corner & 2) ? bounds_max[1] : bounds_min[1],
			(corner & 4) ? bounds_max[2] : bounds_min[2],
		};
		float transformed[3];
		transform_point(matrix, point, transformed);
		if (!isfinite(transformed[0]) || !isfinite(transformed[1]) || !isfinite(transformed[2]))
			return false;
		AeronFlightVec3 aeron_point;
		gltf_to_aeron(transformed, &aeron_point);
		bounds_include(&component->descriptor_bounds, &aeron_point, &have_bounds);
	}
	return isfinite(component->descriptor_center.x) && isfinite(component->descriptor_center.y) &&
		   isfinite(component->descriptor_center.z) && isfinite(component->descriptor_span.x) &&
		   isfinite(component->descriptor_span.y) && isfinite(component->descriptor_span.z) && have_bounds;
}

static bool mesh_world_bounds(const cgltf_node* node, AeronFlightBounds* bounds) {
	float matrix[16];
	cgltf_node_transform_world(node, matrix);
	bool have_bounds = false;
	for (cgltf_size primitive_index = 0; primitive_index < node->mesh->primitives_count; ++primitive_index) {
		const cgltf_accessor* positions = primitive_position(&node->mesh->primitives[primitive_index]);
		if (!positions)
			return false;
		for (cgltf_size index = 0; index < positions->count; ++index) {
			float local[3];
			float transformed[3];
			if (!cgltf_accessor_read_float(positions, index, local, 3) || !isfinite(local[0]) ||
				!isfinite(local[1]) || !isfinite(local[2]))
				return false;
			transform_point(matrix, local, transformed);
			if (!isfinite(transformed[0]) || !isfinite(transformed[1]) || !isfinite(transformed[2]))
				return false;
			AeronFlightVec3 position;
			gltf_to_aeron(transformed, &position);
			bounds_include(bounds, &position, &have_bounds);
		}
	}
	return have_bounds;
}

static AeronFlightVec3 bounds_span(const AeronFlightBounds* bounds) {
	return (AeronFlightVec3) {
		bounds->max.x - bounds->min.x,
		bounds->max.y - bounds->min.y,
		bounds->max.z - bounds->min.z,
	};
}

static AeronFlightVec3 bounds_center(const AeronFlightBounds* bounds) {
	return (AeronFlightVec3) {
		(bounds->min.x + bounds->max.x) * 0.5f,
		(bounds->min.y + bounds->max.y) * 0.5f,
		(bounds->min.z + bounds->max.z) * 0.5f,
	};
}

/* Builds the simulation topology from `node`'s mesh: the component itself or
 * its collision child. Degenerate triangles are dropped; when all are, the
 * component has no collision faces. `topology_bounds` receives the bounds of
 * all mesh positions. */
static bool build_component_topology(const cgltf_node* node, AeronFlightComponent* component,
									 AeronFlightBounds* topology_bounds) {
	uint32_t position_count = 0;
	uint32_t face_count = 0;
	for (cgltf_size index = 0; index < node->mesh->primitives_count; ++index) {
		const cgltf_primitive* primitive = &node->mesh->primitives[index];
		const cgltf_accessor* positions = primitive_position(primitive);
		const uint32_t indices = primitive->indices ? (uint32_t)primitive->indices->count
								 : positions        ? (uint32_t)positions->count
													: 0;
		if (!positions || primitive->type != cgltf_primitive_type_triangles || indices == 0 ||
			indices % 3 != 0)
			return false;
		if (UINT32_MAX - position_count < positions->count || UINT32_MAX - face_count < indices / 3)
			return false;
		position_count += (uint32_t)positions->count;
		face_count += indices / 3;
	}
	if (!position_count || !face_count)
		return false;
	component->topology.positions = calloc(position_count, sizeof *component->topology.positions);
	component->topology.faces = calloc(face_count, sizeof *component->topology.faces);
	if (!component->topology.positions || !component->topology.faces)
		return false;
	component->topology.position_count = position_count;

	float matrix[16];
	cgltf_node_transform_world(node, matrix);
	uint32_t position_offset = 0;
	uint32_t face_offset = 0;
	bool have_bounds = false;
	for (cgltf_size primitive_index = 0; primitive_index < node->mesh->primitives_count; ++primitive_index) {
		const cgltf_primitive* primitive = &node->mesh->primitives[primitive_index];
		const cgltf_accessor* positions = primitive_position(primitive);
		for (cgltf_size index = 0; index < positions->count; ++index) {
			float local[3];
			float transformed[3];
			if (!cgltf_accessor_read_float(positions, index, local, 3) || !isfinite(local[0]) ||
				!isfinite(local[1]) || !isfinite(local[2]))
				return false;
			transform_point(matrix, local, transformed);
			if (!isfinite(transformed[0]) || !isfinite(transformed[1]) || !isfinite(transformed[2]))
				return false;
			AeronFlightVec3* position = &component->topology.positions[position_offset + (uint32_t)index];
			gltf_to_aeron(transformed, position);
			bounds_include(topology_bounds, position, &have_bounds);
		}
		const uint32_t index_count =
			primitive->indices ? (uint32_t)primitive->indices->count : (uint32_t)positions->count;
		for (uint32_t index = 0; index < index_count; index += 3) {
			AeronFlightFace* face = &component->topology.faces[face_offset];
			float gltf_points[3][3];
			for (uint32_t corner = 0; corner < 3; ++corner) {
				const cgltf_size local_index =
					primitive->indices ? cgltf_accessor_read_index(primitive->indices, index + corner)
									   : index + corner;
				if (local_index >= positions->count)
					return false;
				face->indices[corner] = position_offset + (uint32_t)local_index;
				float local[3];
				cgltf_accessor_read_float(positions, local_index, local, 3);
				transform_point(matrix, local, gltf_points[corner]);
			}
			const float ab[3] = {
				gltf_points[1][0] - gltf_points[0][0],
				gltf_points[1][1] - gltf_points[0][1],
				gltf_points[1][2] - gltf_points[0][2],
			};
			const float ac[3] = {
				gltf_points[2][0] - gltf_points[0][0],
				gltf_points[2][1] - gltf_points[0][1],
				gltf_points[2][2] - gltf_points[0][2],
			};
			float normal[3] = {
				ab[1] * ac[2] - ab[2] * ac[1],
				ab[2] * ac[0] - ab[0] * ac[2],
				ab[0] * ac[1] - ab[1] * ac[0],
			};
			const float length = sqrtf(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
			if (!isfinite(length))
				return false;
			if (length == 0.0f)
				continue;
			normal[0] /= length;
			normal[1] /= length;
			normal[2] /= length;
			gltf_to_aeron(normal, &face->normal);
			face_offset++;
		}
		position_offset += (uint32_t)positions->count;
	}
	component->topology.face_count = face_offset;
	return true;
}

/* Parses the optional component `tags` array. Malformed tags are invalid;
 * duplicates within one component are dropped. */
static bool build_component_tags(const cJSON* extension, AeronFlightComponent* component) {
	return Aeron_FlightTagsParse(cJSON_GetObjectItemCaseSensitive(extension, "tags"), &component->tags,
								 &component->tag_count);
}

/* Parses an optional integer field within [min, max]; `fallback` when absent. */
static bool json_int_range(const cJSON* object, const char* field, int32_t min, int32_t max, int32_t fallback,
						   int32_t* out) {
	const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, field);
	if (!value) {
		*out = fallback;
		return true;
	}
	return json_int(value, out) && *out >= min && *out <= max;
}

/* Parses the optional model-root `articulations` array. Groups and behaviors
 * follow the tag syntax; the game interprets them. */
static bool build_model_articulations(const cJSON* extension, AeronFlightModel* model) {
	const cJSON* articulations = cJSON_GetObjectItemCaseSensitive(extension, "articulations");
	if (!articulations)
		return true;
	if (!cJSON_IsArray(articulations))
		return false;
	const int count = cJSON_GetArraySize(articulations);
	if (count == 0)
		return true;
	model->articulations = calloc((size_t)count, sizeof *model->articulations);
	if (!model->articulations)
		return false;
	for (int index = 0; index < count; ++index) {
		const cJSON* item = cJSON_GetArrayItem(articulations, index);
		const cJSON* group = cJSON_GetObjectItemCaseSensitive(item, "group");
		const cJSON* behavior = cJSON_GetObjectItemCaseSensitive(item, "behavior");
		AeronFlightArticulation* out = &model->articulations[index];
		int32_t component = 0, angle = 0, speed = 0, speed_back = 0;
		if (!cJSON_IsObject(item) || !cJSON_IsString(group) || !group->valuestring ||
			!Aeron_FlightTagValid(group->valuestring) ||
			!cJSON_GetObjectItemCaseSensitive(item, "component") ||
			!json_int_range(item, "component", 0, 254, 0, &component))
			return false;
		if (!cJSON_GetObjectItemCaseSensitive(item, "angleDegrees") ||
			!cJSON_GetObjectItemCaseSensitive(item, "speedDegrees")) {
			SDL_Log("[flight_model] articulation %d needs angleDegrees and speedDegrees", index);
			return false;
		}
		if (!json_degrees_to_turn_steps(item, "angleDegrees", -128, 255, 0, &angle) ||
			!json_degrees_to_turn_steps(item, "speedDegrees", 0, 255, 0, &speed) ||
			!json_degrees_to_turn_steps(item, "speedBackDegrees", 0, 255, speed, &speed_back))
			return false;
		if (behavior && (!cJSON_IsString(behavior) || !behavior->valuestring ||
						 !Aeron_FlightTagValid(behavior->valuestring)))
			return false;
		strcpy(out->group, group->valuestring);
		if (behavior)
			strcpy(out->behavior, behavior->valuestring);
		out->component = (uint8_t)component;
		out->angle = (int16_t)angle;
		out->speed = (uint8_t)speed;
		out->speed_back = (uint8_t)speed_back;
		model->articulation_count = (uint32_t)index + 1;
	}
	return true;
}

/* Parses the optional model-root `articulationSettings` object: names with
 * the tag syntax, integer values. */
static bool build_model_articulation_settings(const cJSON* extension, AeronFlightModel* model) {
	const cJSON* settings = cJSON_GetObjectItemCaseSensitive(extension, "articulationSettings");
	if (!settings)
		return true;
	if (!cJSON_IsObject(settings))
		return false;
	const int count = cJSON_GetArraySize(settings);
	if (count == 0)
		return true;
	model->articulation_settings = calloc((size_t)count, sizeof *model->articulation_settings);
	if (!model->articulation_settings)
		return false;
	const cJSON* setting = NULL;
	cJSON_ArrayForEach(setting, settings) {
		AeronFlightArticulationSetting* out =
			&model->articulation_settings[model->articulation_setting_count];
		if (!setting->string || !Aeron_FlightTagValid(setting->string) || !json_int(setting, &out->value))
			return false;
		for (uint32_t existing = 0; existing < model->articulation_setting_count; ++existing)
			if (strcmp(model->articulation_settings[existing].name, setting->string) == 0)
				return false;
		strcpy(out->name, setting->string);
		++model->articulation_setting_count;
	}
	return true;
}

/* Parses the optional model-root `componentSets` object: names with the tag
 * syntax, each an array of component ordinals 0..254 (repeats ignored). */
static bool build_model_component_sets(const cJSON* extension, AeronFlightModel* model) {
	const cJSON* sets = cJSON_GetObjectItemCaseSensitive(extension, "componentSets");
	if (!sets)
		return true;
	if (!cJSON_IsObject(sets))
		return false;
	const int count = cJSON_GetArraySize(sets);
	if (count == 0)
		return true;
	model->component_sets = calloc((size_t)count, sizeof *model->component_sets);
	if (!model->component_sets)
		return false;
	const cJSON* set = NULL;
	cJSON_ArrayForEach(set, sets) {
		AeronFlightComponentSet* out = &model->component_sets[model->component_set_count];
		if (!set->string || !Aeron_FlightTagValid(set->string) || !cJSON_IsArray(set))
			return false;
		for (uint32_t existing = 0; existing < model->component_set_count; ++existing)
			if (strcmp(model->component_sets[existing].name, set->string) == 0)
				return false;
		const cJSON* member = NULL;
		cJSON_ArrayForEach(member, set) {
			int32_t component = 0;
			if (!json_int(member, &component) || component < 0 || component > 254)
				return false;
			out->members[component / 32] |= 1u << (component % 32);
		}
		strcpy(out->name, set->string);
		++model->component_set_count;
	}
	return true;
}

/* Parses a 16-digit lower-case hexadecimal hash. */
static bool parse_hash(const cJSON* value, uint64_t* out) {
	if (!cJSON_IsString(value) || !value->valuestring || strlen(value->valuestring) != 16)
		return false;
	uint64_t hash = 0;
	for (const char* c = value->valuestring; *c; ++c) {
		uint64_t digit;
		if (*c >= '0' && *c <= '9')
			digit = (uint64_t)(*c - '0');
		else if (*c >= 'a' && *c <= 'f')
			digit = (uint64_t)(*c - 'a' + 10);
		else
			return false;
		hash = hash << 4 | digit;
	}
	*out = hash;
	return true;
}

/* Parses a cooked-data reference ({ version, bufferView, <hash> }) and sets
 * *bytes to its buffer view. */
static bool reference_view(const cgltf_data* data, const cJSON* reference, const char* hash_field,
						   const uint8_t** bytes, size_t* size, uint64_t* hash) {
	int32_t version = 0;
	uint32_t buffer_view = 0;
	if (!cJSON_IsObject(reference) ||
		!json_int(cJSON_GetObjectItemCaseSensitive(reference, "version"), &version) || version != 1 ||
		!json_uint(cJSON_GetObjectItemCaseSensitive(reference, "bufferView"), &buffer_view) ||
		buffer_view >= data->buffer_views_count ||
		!parse_hash(cJSON_GetObjectItemCaseSensitive(reference, hash_field), hash))
		return false;
	const cgltf_buffer_view* view = &data->buffer_views[buffer_view];
	if (!view->buffer || !view->buffer->data || view->size == 0 || view->offset > view->buffer->size ||
		view->size > view->buffer->size - view->offset)
		return false;
	*bytes = (const uint8_t*)view->buffer->data + view->offset;
	*size = view->size;
	return true;
}

/* Parses the cooked-data reference in an optional field. Sets *bytes to NULL
 * when the field is missing. */
static bool cooked_reference_view(const cgltf_data* data, const cJSON* extension, const char* field,
								  const char* hash_field, const uint8_t** bytes, size_t* size,
								  uint64_t* hash) {
	const cJSON* reference = cJSON_GetObjectItemCaseSensitive(extension, field);
	*bytes = NULL;
	*size = 0;
	return !reference || reference_view(data, reference, hash_field, bytes, size, hash);
}

/* Parses an optional cooked-data reference ({ version, bufferView, <hash> })
 * and copies its buffer view. Its contents are verified later, against the
 * geometry they describe. */
static bool parse_cooked_reference(const cgltf_data* data, const cJSON* extension, const char* field,
								   const char* hash_field, bool* present, uint8_t** bytes, size_t* size,
								   uint64_t* hash) {
	const uint8_t* view = NULL;
	size_t view_size = 0;
	if (!cooked_reference_view(data, extension, field, hash_field, &view, &view_size, hash))
		return false;
	if (!view)
		return true;
	*bytes = malloc(view_size);
	if (!*bytes)
		return false;
	memcpy(*bytes, view, view_size);
	*size = view_size;
	*present = true;
	return true;
}

static bool build_component_simulation_data(const cgltf_data* data, const cgltf_node* node,
											AeronFlightComponent* component) {
	cJSON* cooked = NULL;
	const bool ok =
		parse_cooked_extension(node, &cooked) &&
		parse_cooked_reference(data, cooked, "simulationData", "topologyHash",
							   &component->has_simulation_data, &component->simulation_data,
							   &component->simulation_data_size, &component->simulation_topology_hash);
	cJSON_Delete(cooked);
	return ok;
}

/* Parses the optional model-root `reflectionPlane`: `position` in glTF axes,
 * `size` along glTF x and z, and `distance` (0 to 10, default 0.1). */
static bool build_model_reflection_plane(const cJSON* extension, AeronFlightModel* model) {
	const cJSON* plane = cJSON_GetObjectItemCaseSensitive(extension, "reflectionPlane");
	if (!plane)
		return true;
	const cJSON* distance = cJSON_GetObjectItemCaseSensitive(plane, "distance");
	float position[3], size[2];
	if (!cJSON_IsObject(plane) ||
		!json_vector(cJSON_GetObjectItemCaseSensitive(plane, "position"), position, 3) ||
		!json_vector(cJSON_GetObjectItemCaseSensitive(plane, "size"), size, 2) || !(size[0] > 0.0f) ||
		!(size[1] > 0.0f) ||
		(distance &&
		 (!cJSON_IsNumber(distance) || !(distance->valuedouble >= 0.0) || !(distance->valuedouble <= 10.0))))
		return false;
	AeronFlightVec3 center;
	gltf_to_aeron(position, &center);
	AeronFlightReflectionPlane* out = &model->reflection_plane;
	out->center[0] = center.x;
	out->center[1] = center.y;
	out->center[2] = center.z;
	out->size[0] = size[0];
	out->size[1] = size[1];
	out->distance = distance ? (float)distance->valuedouble : 0.1f;
	model->has_reflection_plane = true;
	return true;
}

static bool build_model_render_data(const cgltf_data* data, const cgltf_node* root, AeronFlightModel* model) {
	cJSON* extension = parse_flight_extension(root);
	cJSON* cooked = NULL;
	if (!extension)
		return false;
	const bool ok =
		parse_cooked_extension(root, &cooked) &&
		parse_cooked_reference(data, cooked, "renderData", "meshHash", &model->has_render_data,
							   &model->render_data, &model->render_data_size, &model->render_mesh_hash) &&
		parse_cooked_reference(data, cooked, "lodData", "meshHash", &model->has_lod_data, &model->lod_data,
							   &model->lod_data_size, &model->lod_mesh_hash) &&
		build_model_articulations(extension, model) && build_model_articulation_settings(extension, model) &&
		build_model_component_sets(extension, model) && build_model_reflection_plane(extension, model);
	cJSON_Delete(cooked);
	cJSON_Delete(extension);
	return ok;
}

static bool has_morph_targets(const cgltf_mesh* mesh) {
	if (mesh->weights_count)
		return true;
	for (cgltf_size index = 0; index < mesh->primitives_count; ++index)
		if (mesh->primitives[index].targets_count)
			return true;
	return false;
}

/* Returns the component's collision child through `out`; NULL when it has
 * none. Fails when there is more than one or the child is malformed. */
static bool find_collision_child(const cgltf_node* node, const cgltf_node** out) {
	*out = NULL;
	for (cgltf_size index = 0; index < node->children_count; ++index) {
		const cgltf_node* child = node->children[index];
		if (node_role(child) != FLIGHT_ROLE_COLLISION)
			continue;
		if (*out || !child->mesh || child->children_count || child->skin || has_morph_targets(child->mesh) ||
			!uniform_positive_transform(child))
			return false;
		*out = child;
	}
	return true;
}

static bool build_component_semantics(const cgltf_data* data, const cgltf_node* node,
									  AeronFlightComponent* component) {
	if (!node->mesh || node->skin || !uniform_positive_transform(node))
		return false;
	cJSON* extension = parse_flight_extension(node);
	if (!extension || json_role(extension) != FLIGHT_ROLE_COMPONENT) {
		cJSON_Delete(extension);
		return false;
	}
	int32_t mesh_type = 0;
	if (!json_flight_name(cJSON_GetObjectItemCaseSensitive(extension, "meshType"), "meshType",
						  AERON_FLIGHT_MESH_TYPES, &mesh_type) ||
		!json_flight_name_mask(cJSON_GetObjectItemCaseSensitive(extension, "explosion"), "explosion",
							   AERON_FLIGHT_EXPLOSION_FLAGS, &component->explosion_flags)) {
		cJSON_Delete(extension);
		return false;
	}
	component->mesh_type = mesh_type;
	const cJSON* target_id = cJSON_GetObjectItemCaseSensitive(extension, "targetId");
	if (target_id && !json_int(target_id, &component->target_id)) {
		cJSON_Delete(extension);
		return false;
	}
	float target[3];
	const cJSON* target_value = cJSON_GetObjectItemCaseSensitive(extension, "target");
	if ((target_value && !json_vector(target_value, target, 3)) ||
		(component->target_id != 0 && !target_value)) {
		cJSON_Delete(extension);
		return false;
	}
	float descriptor_span[3], descriptor_center[3], descriptor_bounds_min[3], descriptor_bounds_max[3];
	const cJSON* descriptor_span_value = cJSON_GetObjectItemCaseSensitive(extension, "span");
	const cJSON* descriptor_center_value = cJSON_GetObjectItemCaseSensitive(extension, "center");
	const cJSON* descriptor_bounds_min_value = cJSON_GetObjectItemCaseSensitive(extension, "boundsMin");
	const cJSON* descriptor_bounds_max_value = cJSON_GetObjectItemCaseSensitive(extension, "boundsMax");
	const int descriptor_geometry_count =
		(descriptor_span_value != NULL) + (descriptor_center_value != NULL) +
		(descriptor_bounds_min_value != NULL) + (descriptor_bounds_max_value != NULL);
	const bool has_descriptor_geometry = descriptor_geometry_count == 4;
	if ((descriptor_geometry_count != 0 && !has_descriptor_geometry) ||
		(has_descriptor_geometry && (!json_vector(descriptor_span_value, descriptor_span, 3) ||
									 !json_vector(descriptor_center_value, descriptor_center, 3) ||
									 !json_vector(descriptor_bounds_min_value, descriptor_bounds_min, 3) ||
									 !json_vector(descriptor_bounds_max_value, descriptor_bounds_max, 3)))) {
		cJSON_Delete(extension);
		return false;
	}
	float pivot[3], rotation_axis[3], direction_axis[3], up_axis[3];
	const cJSON* rotation = cJSON_GetObjectItemCaseSensitive(extension, "rotation");
	const bool has_rotation = rotation != NULL;
	if (rotation &&
		(!cJSON_IsObject(rotation) ||
		 !json_vector(cJSON_GetObjectItemCaseSensitive(rotation, "pivot"), pivot, 3) ||
		 !json_vector(cJSON_GetObjectItemCaseSensitive(rotation, "rotationAxis"), rotation_axis, 3) ||
		 !json_vector(cJSON_GetObjectItemCaseSensitive(rotation, "directionAxis"), direction_axis, 3) ||
		 !json_vector(cJSON_GetObjectItemCaseSensitive(rotation, "upAxis"), up_axis, 3))) {
		cJSON_Delete(extension);
		return false;
	}
	if (!build_component_tags(extension, component) ||
		!build_component_simulation_data(data, node, component)) {
		cJSON_Delete(extension);
		return false;
	}
	cJSON_Delete(extension);

	float matrix[16];
	cgltf_node_transform_world(node, matrix);
	component->has_descriptor = true;
	if (has_descriptor_geometry &&
		!transform_descriptor_geometry(matrix, descriptor_span, descriptor_center, descriptor_bounds_min,
									   descriptor_bounds_max, component))
		return false;
	if (component->target_id != 0) {
		float transformed[3];
		transform_point(matrix, target, transformed);
		gltf_to_aeron(transformed, &component->target);
	}
	if (has_rotation) {
		float transformed[3];
		transform_point(matrix, pivot, transformed);
		gltf_to_aeron(transformed, &component->rotation.pivot);
		transform_direction(matrix, rotation_axis, &component->rotation.rotation_axis);
		transform_direction(matrix, direction_axis, &component->rotation.direction_axis);
		transform_direction(matrix, up_axis, &component->rotation.up_axis);
		component->has_rotation = true;
	}
	const cgltf_node* collision = NULL;
	if (!find_collision_child(node, &collision))
		return false;
	component->has_collision = collision != NULL;
	AeronFlightBounds topology_bounds;
	memset(&topology_bounds, 0, sizeof topology_bounds);
	if (!build_component_topology(collision ? collision : node, component, &topology_bounds))
		return false;
	if (collision) {
		if (!mesh_world_bounds(node, &component->bounds))
			return false;
	} else {
		component->bounds = topology_bounds;
	}
	if (!has_descriptor_geometry) {
		/* The fallback descriptor describes the simulation geometry. */
		component->descriptor_span = bounds_span(&topology_bounds);
		component->descriptor_center = bounds_center(&topology_bounds);
		component->descriptor_bounds = topology_bounds;
	}
	return true;
}

static bool build_hardpoints(const cgltf_node* node, AeronFlightComponent* component) {
	uint32_t count = 0;
	for (cgltf_size index = 0; index < node->children_count; ++index)
		if (node_role(node->children[index]) == FLIGHT_ROLE_HARDPOINT)
			++count;
	if (!count)
		return true;
	component->hardpoints = calloc(count, sizeof *component->hardpoints);
	if (!component->hardpoints)
		return false;
	for (cgltf_size index = 0; index < node->children_count; ++index) {
		const cgltf_node* child = node->children[index];
		if (node_role(child) != FLIGHT_ROLE_HARDPOINT)
			continue;
		cJSON* extension = parse_flight_extension(child);
		int32_t type = 0;
		if (child->mesh || child->children_count || child->has_matrix || !finite_node_transform(child) ||
			!identity_rotation_scale(child) || !extension || json_role(extension) != FLIGHT_ROLE_HARDPOINT ||
			!json_flight_name(cJSON_GetObjectItemCaseSensitive(extension, "type"), "hardpoint type",
							  AERON_FLIGHT_HARDPOINT_TYPES, &type)) {
			cJSON_Delete(extension);
			return false;
		}
		cJSON_Delete(extension);
		/* A camera gives the view from the hardpoint. Its direction is
		   ignored. */
		const cgltf_camera* camera = child->camera;
		if (camera &&
			(camera->type != cgltf_camera_type_perspective ||
			 !(camera->data.perspective.yfov > 0.0f && camera->data.perspective.yfov < 3.14159265f)))
			return false;
		AeronFlightHardpoint* hardpoint = &component->hardpoints[component->hardpoint_count++];
		float matrix[16];
		float origin[3] = { 0.0f, 0.0f, 0.0f };
		float transformed[3];
		cgltf_node_transform_world(child, matrix);
		transform_point(matrix, origin, transformed);
		hardpoint->type = type;
		hardpoint->vertical_fov = camera ? camera->data.perspective.yfov : 0.0f;
		gltf_to_aeron(transformed, &hardpoint->position);
	}
	return true;
}

static bool append_engine_glows(const cgltf_node* node, uint32_t component_index,
								AeronFlightComponent* component, AeronFlightModel* model) {
	component->first_engine_glow = model->engine_glow_count;
	for (cgltf_size index = 0; index < node->children_count; ++index) {
		const cgltf_node* child = node->children[index];
		if (node_role(child) != FLIGHT_ROLE_ENGINE_GLOW)
			continue;
		if (child->mesh || child->children_count || child->has_matrix || !finite_node_transform(child) ||
			child->scale[0] <= 0.0f || child->scale[1] <= 0.0f || child->scale[2] == 0.0f)
			return false;
		cJSON* extension = parse_flight_extension(child);
		float core_rgba[4], outer_rgba[4];
		bool enabled = true;
		const cJSON* enabled_value =
			extension ? cJSON_GetObjectItemCaseSensitive(extension, "enabled") : NULL;
		if (!extension || json_role(extension) != FLIGHT_ROLE_ENGINE_GLOW ||
			!json_vector(cJSON_GetObjectItemCaseSensitive(extension, "coreColor"), core_rgba, 4) ||
			!json_vector(cJSON_GetObjectItemCaseSensitive(extension, "outerColor"), outer_rgba, 4) ||
			(enabled_value && !cJSON_IsBool(enabled_value))) {
			cJSON_Delete(extension);
			return false;
		}
		for (int channel = 0; channel < 4; ++channel) {
			if (core_rgba[channel] < 0.0f || core_rgba[channel] > 1.0f || outer_rgba[channel] < 0.0f ||
				outer_rgba[channel] > 1.0f) {
				cJSON_Delete(extension);
				return false;
			}
		}
		if (enabled_value)
			enabled = cJSON_IsTrue(enabled_value);
		cJSON_Delete(extension);
		AeronFlightEngineGlow* grown = realloc(model->engine_glows, (size_t)(model->engine_glow_count + 1) *
																		sizeof *model->engine_glows);
		if (!grown)
			return false;
		model->engine_glows = grown;
		AeronFlightEngineGlow* glow = &grown[model->engine_glow_count++];
		memset(glow, 0, sizeof *glow);
		float matrix[16];
		float origin[3] = { 0.0f, 0.0f, 0.0f };
		float transformed[3];
		cgltf_node_transform_world(child, matrix);
		transform_point(matrix, origin, transformed);
		gltf_to_aeron(transformed, &glow->position);
		const float signs[3] = { 1.0f, 1.0f, child->scale[2] < 0.0f ? -1.0f : 1.0f };
		AeronFlightVec3* axes[3] = { &glow->right, &glow->up, &glow->look };
		float* dimensions[3] = { &glow->dimensions.x, &glow->dimensions.y, &glow->dimensions.z };
		for (int axis = 0; axis < 3; ++axis) {
			const float column[3] = { matrix[axis * 4 + 0], matrix[axis * 4 + 1], matrix[axis * 4 + 2] };
			const float length = sqrtf(column[0] * column[0] + column[1] * column[1] + column[2] * column[2]);
			if (!(length > 0.0f))
				return false;
			const float direction[3] = {
				column[0] / (length * signs[axis]),
				column[1] / (length * signs[axis]),
				column[2] / (length * signs[axis]),
			};
			gltf_to_aeron(direction, axes[axis]);
			*dimensions[axis] = length * signs[axis];
		}
		memcpy(glow->core_rgba, core_rgba, sizeof core_rgba);
		memcpy(glow->outer_rgba, outer_rgba, sizeof outer_rgba);
		glow->enabled = enabled;
		glow->component_index = component_index;
		++component->engine_glow_count;
	}
	return true;
}

static bool json_positive(const cJSON* value, float* out) {
	if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble) || !(value->valuedouble > 0.0) ||
		value->valuedouble > FLT_MAX)
		return false;
	*out = (float)value->valuedouble;
	return true;
}

/* A light's shape from its AERON_flight_model object: `shape` (point,
 * tube or panel, default point), a tube's `length` and optional
 * `oneSided`, a panel's `size`, and the optional `radius` of a point or a
 * tube. Fields that do not apply to the shape are rejected. */
static bool parse_light_shape(const cJSON* extension, AeronFlightLightShape* shape, float* length,
							  float size[2], bool* one_sided, float* radius) {
	const cJSON* shape_value = cJSON_GetObjectItemCaseSensitive(extension, "shape");
	const cJSON* length_value = cJSON_GetObjectItemCaseSensitive(extension, "length");
	const cJSON* size_value = cJSON_GetObjectItemCaseSensitive(extension, "size");
	const cJSON* one_sided_value = cJSON_GetObjectItemCaseSensitive(extension, "oneSided");
	const cJSON* radius_value = cJSON_GetObjectItemCaseSensitive(extension, "radius");
	*shape = AERON_FLIGHT_LIGHT_POINT;
	*one_sided = false;
	*radius = AERON_FLIGHT_LIGHT_DEFAULT_RADIUS;
	if (shape_value) {
		if (!cJSON_IsString(shape_value) || !shape_value->valuestring)
			return false;
		if (strcmp(shape_value->valuestring, "tube") == 0)
			*shape = AERON_FLIGHT_LIGHT_TUBE;
		else if (strcmp(shape_value->valuestring, "panel") == 0)
			*shape = AERON_FLIGHT_LIGHT_PANEL;
		else if (strcmp(shape_value->valuestring, "point") != 0)
			return false;
	}
	if (radius_value && (*shape == AERON_FLIGHT_LIGHT_PANEL || !json_positive(radius_value, radius)))
		return false;
	switch (*shape) {
		case AERON_FLIGHT_LIGHT_POINT:
			return !length_value && !size_value && !one_sided_value;
		case AERON_FLIGHT_LIGHT_TUBE:
			if (size_value || !json_positive(length_value, length) ||
				(one_sided_value && !cJSON_IsBool(one_sided_value)))
				return false;
			*one_sided = cJSON_IsTrue(one_sided_value);
			return true;
		case AERON_FLIGHT_LIGHT_PANEL:
			if (length_value || (one_sided_value && !cJSON_IsTrue(one_sided_value)) ||
				!cJSON_IsArray(size_value) || cJSON_GetArraySize(size_value) != 2 ||
				!json_positive(cJSON_GetArrayItem(size_value, 0), &size[0]) ||
				!json_positive(cJSON_GetArrayItem(size_value, 1), &size[1]))
				return false;
			*one_sided = true;
			return true;
	}
	return false;
}

/* A node-local vector in glTF scene space, without translation. */
static void transform_vector(const float matrix[16], const float vector[3], float out[3]) {
	for (int row = 0; row < 3; ++row)
		out[row] = matrix[row] * vector[0] + matrix[4 + row] * vector[1] + matrix[8 + row] * vector[2];
}

/* Reads a light's `variants` into `out`: the names of the
 * KHR_materials_variants variants it shines with, and null for the model's
 * own materials. A name must be one of the first 255 variants. */
static bool parse_light_variants(const cJSON* extension, const cgltf_data* data, AeronFlightLight* out) {
	const cJSON* variants = cJSON_GetObjectItemCaseSensitive(extension, "variants");
	if (!variants)
		return true;
	if (!cJSON_IsArray(variants) || cJSON_GetArraySize(variants) == 0)
		return false;
	out->has_variants = true;
	const cJSON* entry = NULL;
	cJSON_ArrayForEach(entry, variants) {
		uint32_t bit = AERON_FLIGHT_LIGHT_OWN_MATERIALS;
		if (cJSON_IsString(entry)) {
			bit = UINT32_MAX;
			for (cgltf_size v = 0; v < data->variants_count && v < AERON_FLIGHT_LIGHT_OWN_MATERIALS; ++v)
				if (data->variants[v].name && strcmp(data->variants[v].name, entry->valuestring) == 0)
					bit = (uint32_t)v;
			if (bit == UINT32_MAX) {
				SDL_Log("[flight_model] a light names no variant '%s'", entry->valuestring);
				return false;
			}
		} else if (!cJSON_IsNull(entry)) {
			return false;
		}
		out->variant_mask[bit / 32] |= 1u << (bit % 32);
	}
	return true;
}

/* KHR_lights_punctual's largest outer cone angle, pi/2. */
#define FLIGHT_LIGHT_MAX_SPOT_ANGLE 1.5707963267948966f

/* Lights on "light" children: the node's KHR_lights_punctual point or spot
 * light gives colour, intensity (candela), range and a spot's cone, its
 * AERON_flight_model object the shape (parse_light_shape), whether it is
 * `baked`, its `variants` (parse_light_variants) and its `tags`, as a mask
 * of the model's tag `groups`. The node's rotation
 * and uniform scale orient and scale it: a tube lies along its local +X, a
 * panel spans its local X and Y, and one-sided and spot lights emit along
 * its local -Z. A spot light must be a point. Directional lights are
 * skipped with a warning; malformed values reject the model. */
static bool append_lights(const cgltf_data* data, const cgltf_node* node, uint32_t component_index,
						  const AeronFlightTagGroups* groups, AeronFlightModel* model) {
	for (cgltf_size index = 0; index < node->children_count; ++index) {
		const cgltf_node* child = node->children[index];
		if (node_role(child) != FLIGHT_ROLE_LIGHT)
			continue;
		const cgltf_light* light = child->light;
		if (child->mesh || child->children_count || !uniform_positive_transform(child) || !light)
			return false;
		const bool spot = light->type == cgltf_light_type_spot;
		if (light->type != cgltf_light_type_point && !spot) {
			SDL_Log("[flight_model] light '%s' is a directional light; ignored",
					child->name ? child->name : "");
			continue;
		}
		if (spot && !(isfinite(light->spot_inner_cone_angle) && isfinite(light->spot_outer_cone_angle) &&
					  light->spot_inner_cone_angle >= 0.0f &&
					  light->spot_inner_cone_angle < light->spot_outer_cone_angle &&
					  light->spot_outer_cone_angle <= FLIGHT_LIGHT_MAX_SPOT_ANGLE))
			return false;
		for (int channel = 0; channel < 3; ++channel)
			if (!isfinite(light->color[channel]) || light->color[channel] < 0.0f)
				return false;
		if (!isfinite(light->intensity) || light->intensity < 0.0f || !isfinite(light->range) ||
			light->range < 0.0f)
			return false;
		cJSON* extension = parse_flight_extension(child);
		AeronFlightLightShape shape;
		float length = 0.0f, size[2] = { 0.0f, 0.0f }, radius;
		bool one_sided;
		const cJSON* baked = extension ? cJSON_GetObjectItemCaseSensitive(extension, "baked") : NULL;
		const bool valid = extension &&
						   parse_light_shape(extension, &shape, &length, size, &one_sided, &radius) &&
						   (!spot || shape == AERON_FLIGHT_LIGHT_POINT) && (!baked || cJSON_IsBool(baked));
		const bool is_baked = cJSON_IsTrue(baked);
		AeronFlightLight light_variants;
		memset(&light_variants, 0, sizeof light_variants);
		const bool variants_valid = valid && parse_light_variants(extension, data, &light_variants);
		const uint32_t tag_groups =
			variants_valid
				? Aeron_FlightTagGroupsMask(groups, cJSON_GetObjectItemCaseSensitive(extension, "tags"))
				: 0;
		cJSON_Delete(extension);
		if (!variants_valid)
			return false;
		AeronFlightLight* grown =
			realloc(model->lights, (size_t)(model->light_count + 1) * sizeof *model->lights);
		if (!grown)
			return false;
		model->lights = grown;
		AeronFlightLight* out = &grown[model->light_count++];
		memset(out, 0, sizeof *out);
		out->has_variants = light_variants.has_variants;
		out->tag_groups = tag_groups;
		memcpy(out->variant_mask, light_variants.variant_mask, sizeof out->variant_mask);
		float matrix[16];
		float origin[3] = { 0.0f, 0.0f, 0.0f };
		float transformed[3];
		cgltf_node_transform_world(child, matrix);
		transform_point(matrix, origin, transformed);
		gltf_to_aeron(transformed, &out->position);
		memcpy(out->color, light->color, sizeof out->color);
		out->intensity = light->intensity;
		out->range = light->range;
		out->component_index = component_index;
		out->shape = shape;
		out->baked = is_baked;
		if (spot) {
			out->spot_inner_angle = light->spot_inner_cone_angle;
			out->spot_outer_angle = light->spot_outer_cone_angle;
		}
		/* Lengths take the node's and its parents' scale. */
		const float local_x[3] = { 0.5f * (shape == AERON_FLIGHT_LIGHT_TUBE ? length : size[0]), 0.0f, 0.0f };
		const float local_y[3] = { 0.0f, 0.5f * size[1], 0.0f };
		const float local_r[3] = { radius, 0.0f, 0.0f };
		const float back[3] = { 0.0f, 0.0f, -1.0f };
		if (shape != AERON_FLIGHT_LIGHT_POINT) {
			transform_vector(matrix, local_x, transformed);
			gltf_to_aeron(transformed, &out->half_x);
		}
		if (shape == AERON_FLIGHT_LIGHT_PANEL) {
			transform_vector(matrix, local_y, transformed);
			gltf_to_aeron(transformed, &out->half_y);
		} else {
			transform_vector(matrix, local_r, transformed);
			out->source_radius = sqrtf(transformed[0] * transformed[0] + transformed[1] * transformed[1] +
									   transformed[2] * transformed[2]);
		}
		if (one_sided || spot) {
			transform_vector(matrix, back, transformed);
			const float length_sq = transformed[0] * transformed[0] + transformed[1] * transformed[1] +
									transformed[2] * transformed[2];
			if (!(length_sq > 0.0f) || !isfinite(length_sq))
				return false;
			const float inverse = 1.0f / sqrtf(length_sq);
			for (int axis = 0; axis < 3; ++axis)
				transformed[axis] *= inverse;
			gltf_to_aeron(transformed, &out->direction);
		}
	}
	return true;
}

/* The row of `node`, a control's parent: a component's index, or the row of
 * one of the controls before `index`. UINT32_MAX when it is neither. */
static uint32_t control_parent_row(const cgltf_node* node, const cgltf_node* root,
								   const cgltf_node* const* controls, uint32_t index,
								   uint32_t component_count) {
	for (cgltf_size component = 0; component < root->children_count; ++component)
		if (root->children[component] == node)
			return (uint32_t)component;
	for (uint32_t control = 0; control < index; ++control)
		if (controls[control] == node)
			return component_count + control;
	return UINT32_MAX;
}

/* Reads a control's `rotate` ({ axis, degrees }) or `translate` (a vector in
 * metres), in the node's frame, into model space. Exactly one is given, and
 * an axis isn't zero. */
static bool parse_control_motion(const cJSON* extension, const float matrix[16], AeronFlightControl* out) {
	const cJSON* rotate = cJSON_GetObjectItemCaseSensitive(extension, "rotate");
	const cJSON* translate = cJSON_GetObjectItemCaseSensitive(extension, "translate");
	float vector[3], world[3];
	if ((rotate != NULL) == (translate != NULL))
		return false;
	if (translate) {
		if (!json_vector(translate, vector, 3))
			return false;
		transform_vector(matrix, vector, world);
		gltf_to_aeron(world, &out->axis);
		out->slides = true;
		return isfinite(out->axis.x) && isfinite(out->axis.y) && isfinite(out->axis.z);
	}
	const cJSON* degrees = cJSON_GetObjectItemCaseSensitive(rotate, "degrees");
	if (!cJSON_IsObject(rotate) ||
		!json_vector(cJSON_GetObjectItemCaseSensitive(rotate, "axis"), vector, 3) ||
		!cJSON_IsNumber(degrees) || !isfinite(degrees->valuedouble))
		return false;
	transform_vector(matrix, vector, world);
	const float length = sqrtf(world[0] * world[0] + world[1] * world[1] + world[2] * world[2]);
	if (!(length > 0.0f) || !isfinite(length))
		return false;
	/* glTF to Aeron axes is a reflection, which turns the other way about
	 * the mapped axis: the same turn is about the opposite axis. */
	for (int k = 0; k < 3; ++k)
		world[k] /= -length;
	gltf_to_aeron(world, &out->axis);
	out->angle = (float)(degrees->valuedouble * (3.14159265358979323846 / 180.0));
	return true;
}

/* Builds the model's controls, in Aeron_GltfControlNodes order. A control
 * has a translation, rotation and positive uniform scale, no skin or morph
 * targets, only control children, at most AERON_FLIGHT_CONTROL_MAX_TAGS tags
 * and its motion (parse_control_motion). The components and controls fit
 * the AERON_MAX_MESH_COMPONENTS rows of a mesh table. */
static bool build_controls(const cgltf_data* data, const char* source_label, AeronFlightModel* model) {
	const uint32_t count = Aeron_GltfControlNodes(data, NULL, 0);
	if (count == 0)
		return true;
	if (model->component_count + count > AERON_MAX_MESH_COMPONENTS) {
		SDL_Log("[flight_model] '%s' has more than %d components and controls", source_label,
				AERON_MAX_MESH_COMPONENTS);
		return false;
	}
	const cgltf_node* nodes[AERON_MAX_MESH_COMPONENTS];
	Aeron_GltfControlNodes(data, nodes, count);
	model->controls = calloc(count, sizeof *model->controls);
	if (!model->controls)
		return false;
	model->control_count = count;
	const cgltf_node* root = data->scene->nodes[0];
	for (uint32_t index = 0; index < count; ++index) {
		const cgltf_node* node = nodes[index];
		AeronFlightControl* control = &model->controls[index];
		if (node->skin || !uniform_positive_transform(node) || (node->mesh && has_morph_targets(node->mesh)))
			return false;
		for (cgltf_size child = 0; child < node->children_count; ++child)
			if (node_role(node->children[child]) != FLIGHT_ROLE_CONTROL)
				return false;
		control->parent_row = control_parent_row(node->parent, root, nodes, index, model->component_count);
		if (control->parent_row == UINT32_MAX)
			return false;
		control->component = control->parent_row < model->component_count
								 ? control->parent_row
								 : model->controls[control->parent_row - model->component_count].component;
		float matrix[16];
		float origin[3] = { 0.0f, 0.0f, 0.0f };
		float transformed[3];
		cgltf_node_transform_world(node, matrix);
		transform_point(matrix, origin, transformed);
		gltf_to_aeron(transformed, &control->pivot);
		cJSON* extension = parse_flight_extension(node);
		AeronFlightTag* tags = NULL;
		uint32_t tag_count = 0;
		const bool valid =
			extension && parse_control_motion(extension, matrix, control) &&
			Aeron_FlightTagsParse(cJSON_GetObjectItemCaseSensitive(extension, "tags"), &tags, &tag_count) &&
			tag_count <= AERON_FLIGHT_CONTROL_MAX_TAGS;
		cJSON_Delete(extension);
		if (valid && tag_count)
			memcpy(control->tags, tags, tag_count * sizeof *tags);
		control->tag_count = valid ? tag_count : 0;
		free(tags);
		if (!valid)
			return false;
		if (node->mesh) {
			memset(&control->bounds, 0, sizeof control->bounds);
			if (!mesh_world_bounds(node, &control->bounds))
				return false;
			control->has_bounds = true;
		}
	}
	return true;
}

static bool build_semantics(const cgltf_data* data, const char* source_label, AeronFlightModel* model) {
	if (!data->scene || data->scene->nodes_count != 1 || data->animations_count || data->skins_count)
		return false;
	AeronFlightTagGroups groups;
	if (!Aeron_FlightTagGroupsBuild(data, source_label, &groups))
		return false;
	const cgltf_node* root = data->scene->nodes[0];
	if (node_role(root) != FLIGHT_ROLE_MODEL || root->mesh || root->skin ||
		!uniform_positive_transform(root) || !build_model_render_data(data, root, model))
		return false;
	/* The renderer's per-component tables hold AERON_MAX_MESH_COMPONENTS entries. */
	if (!root->children_count || root->children_count > AERON_MAX_MESH_COMPONENTS)
		return false;
	/* Set the count only with its array: the failure path frees per component. */
	model->components = calloc(root->children_count, sizeof *model->components);
	if (!model->components)
		return false;
	model->component_count = (uint32_t)root->children_count;
	model->bridge_component = -1;
	bool have_model_bounds = false;
	for (uint32_t index = 0; index < model->component_count; ++index) {
		const cgltf_node* node = root->children[index];
		AeronFlightComponent* component = &model->components[index];
		if (node_role(node) != FLIGHT_ROLE_COMPONENT)
			return false;
		for (cgltf_size child = 0; child < node->children_count; ++child) {
			const FlightNodeRole role = node_role(node->children[child]);
			if (role != FLIGHT_ROLE_HARDPOINT && role != FLIGHT_ROLE_ENGINE_GLOW &&
				role != FLIGHT_ROLE_COLLISION && role != FLIGHT_ROLE_LIGHT && role != FLIGHT_ROLE_CONTROL)
				return false;
		}
		if (!build_component_semantics(data, node, component) || !build_hardpoints(node, component) ||
			!append_engine_glows(node, index, component, model) ||
			!append_lights(data, node, index, &groups, model))
			return false;
		if (component->mesh_type == 7 && model->bridge_component < 0)
			model->bridge_component = (int32_t)index;
		bounds_include(&model->bounds, &component->bounds.min, &have_model_bounds);
		bounds_include(&model->bounds, &component->bounds.max, &have_model_bounds);
	}
	if (!build_controls(data, source_label, model))
		return false;
	for (uint32_t index = 0; index < model->control_count; ++index) {
		if (model->controls[index].has_bounds) {
			bounds_include(&model->bounds, &model->controls[index].bounds.min, &have_model_bounds);
			bounds_include(&model->bounds, &model->controls[index].bounds.max, &have_model_bounds);
		}
	}
	model->max_extent = model->bounds.max.x - model->bounds.min.x;
	const float extent_y = model->bounds.max.y - model->bounds.min.y;
	const float extent_z = model->bounds.max.z - model->bounds.min.z;
	if (extent_y > model->max_extent)
		model->max_extent = extent_y;
	if (extent_z > model->max_extent)
		model->max_extent = extent_z;
	for (cgltf_size index = 0; index < data->nodes_count; ++index) {
		const cgltf_node* node = &data->nodes[index];
		const FlightNodeRole role = node_role(node);
		if (role == FLIGHT_ROLE_INVALID || (role == FLIGHT_ROLE_MODEL && node != root) ||
			(role == FLIGHT_ROLE_COMPONENT && node->parent != root) ||
			((role == FLIGHT_ROLE_HARDPOINT || role == FLIGHT_ROLE_ENGINE_GLOW ||
			  role == FLIGHT_ROLE_COLLISION || role == FLIGHT_ROLE_LIGHT) &&
			 (!node->parent || node_role(node->parent) != FLIGHT_ROLE_COMPONENT ||
			  node->parent->parent != root)) ||
			(role == FLIGHT_ROLE_CONTROL &&
			 (!node->parent ||
			  (node_role(node->parent) != FLIGHT_ROLE_CONTROL &&
			   (node_role(node->parent) != FLIGHT_ROLE_COMPONENT || node->parent->parent != root)))))
			return false;
	}
	return true;
}

/* Loads the cooked probes (`probeData`) of the model root, if present. */
static bool build_model_probes(const cgltf_data* data, AeronFlightModel* model, const char* source_label) {
	cJSON* extension = NULL;
	char error[256] = "malformed " AERON_FLIGHT_MODEL_COOKED_EXTENSION;
	const bool ok =
		parse_cooked_extension(data->scene->nodes[0], &extension) &&
		(!extension || Aeron_FlightProbesFromExtension(data, extension, &model->probes, error, sizeof error));
	if (!ok)
		SDL_Log("[flight_model] '%s' has invalid probeData: %s", source_label, error);
	cJSON_Delete(extension);
	return ok;
}

/* Loads the cooked render BVH, or builds one for an uncooked model. */
static bool build_render_bvh(AeronFlightModel* model, const char* source_label) {
	const AeronGltfModel* render = &model->render;
	if (!render->vertex_count || render->index_count < 3)
		return !model->has_render_data;
	const AeronFaceBvhGeometry geometry = {
		.positions = render->vertices[0].pos,
		.position_stride = sizeof *render->vertices,
		.position_count = render->vertex_count,
		.triangles = render->indices,
		.triangle_stride = 3 * sizeof *render->indices,
		.triangle_count = render->index_count / 3,
	};
	if (model->has_render_data) {
		char detail[160] = { 0 };
		if (AeronFaceBvh_LoadCookedBoxes(model->render_data, model->render_data_size, model->render_mesh_hash,
										 &geometry, &model->render_bvh, detail, sizeof detail))
			return true;
		SDL_Log("[flight_model] '%s' has invalid cooked render data: %s", source_label, detail);
		return false;
	}
	SDL_Log("[flight_model] '%s' has no cooked render data; building its render BVH at load", source_label);
	model->render_bvh = AeronFaceBvh_BuildBoxes(&geometry);
	return model->render_bvh != NULL;
}

/* The meshHash of the merged render triangles (level 0). When renderData
 * loaded, build_render_bvh already checked that the triangles hash to its
 * meshHash. */
static uint64_t render_mesh_hash(const AeronFlightModel* model) {
	if (model->has_render_data)
		return model->render_mesh_hash;
	const AeronGltfModel* render = &model->render;
	const AeronFaceBvhGeometry geometry = {
		.positions = render->vertices[0].pos,
		.position_stride = sizeof *render->vertices,
		.position_count = render->vertex_count,
		.triangles = render->indices,
		.triangle_stride = 3 * sizeof *render->indices,
		.triangle_count = render->index_count / 3,
	};
	return AeronFaceBvh_MeshHash(&geometry);
}

/* Reads a list of numbers from 0 to 255 into a set. */
static bool light_set(const cJSON* list, uint32_t set[8]) {
	if (!cJSON_IsArray(list))
		return false;
	const cJSON* item;
	cJSON_ArrayForEach(item, list) {
		int32_t number = 0;
		if (!json_int(item, &number) || number < 0 || number > 255)
			return false;
		set[number / 32] |= 1u << (number % 32);
	}
	return true;
}

/* Reads the look of a ship light from its reference. `variants` is
 * optional. */
static bool light_look(const cJSON* reference, AeronFlightLook* look) {
	const cJSON* variants = cJSON_GetObjectItemCaseSensitive(reference, "variants");
	memset(look, 0, sizeof *look);
	return light_set(cJSON_GetObjectItemCaseSensitive(reference, "hidden"), look->hidden) &&
		   (!variants || light_set(variants, look->variants));
}

/* Loads the model's ship lights for other looks (`shipLightLooks`), once its
 * emissive light is loaded. The blocks stay packed. A look with an invalid
 * reference is left out, with a message. */
static void build_model_light_looks(const cgltf_data* data, const cJSON* extension, AeronFlightModel* model,
									uint64_t mesh_hash, const char* source_label) {
	const cJSON* list = cJSON_GetObjectItemCaseSensitive(extension, "shipLightLooks");
	const int count = cJSON_GetArraySize(list);
	if (count <= 0)
		return;
	AeronFlightLightLook* looks = calloc((size_t)count + 1, sizeof *looks);
	uint32_t loaded = 1;
	if (!looks ||
		!light_look(cJSON_GetObjectItemCaseSensitive(extension, "emissiveLightData"), &looks[0].look)) {
		SDL_Log("[flight_model] '%s': its ship lights for other looks can't be read; it draws with its "
				"default one",
				source_label);
		free(looks);
		return;
	}
	const cJSON* reference;
	cJSON_ArrayForEach(reference, list) {
		AeronFlightLightLook* look = &looks[loaded];
		const uint8_t* bytes = NULL;
		uint64_t hash = 0;
		if (reference_view(data, reference, "meshHash", &bytes, &look->block_size, &hash) &&
			hash == mesh_hash && light_look(reference, &look->look) &&
			(look->block = malloc(look->block_size)) != NULL) {
			memcpy(look->block, bytes, look->block_size);
			++loaded;
		} else {
			SDL_Log("[flight_model] '%s': one of its ship lights for other looks can't be read; it draws "
					"with another one",
					source_label);
			memset(look, 0, sizeof *look);
		}
	}
	model->light_looks = looks;
	model->light_look_count = loaded;
}

/* Loads the cooked emissive light (`emissiveLightData`) of the model root,
 * if it has one. A block that doesn't fit the model or is malformed is
 * dropped with a message, and the model loads without it. */
static void read_model_emissive_light(const cgltf_data* data, const cJSON* extension, AeronFlightModel* model,
									  const char* source_label) {
	const uint8_t* bytes = NULL;
	size_t size = 0;
	uint64_t hash = 0;
	const bool parsed =
		cooked_reference_view(data, extension, "emissiveLightData", "meshHash", &bytes, &size, &hash);
	if (!parsed) {
		SDL_Log(
			"[flight_model] '%s' has an invalid emissiveLightData reference; it draws without the emissive "
			"light",
			source_label);
		return;
	}
	if (!bytes)
		return;
	const AeronGltfModel* render = &model->render;
	if (!render->vertex_count || render->index_count < 3 || render_mesh_hash(model) != hash) {
		SDL_Log("[flight_model] '%s' has emissive light data made for other triangles; it draws without "
				"the emissive light",
				source_label);
		return;
	}
	AeronFlightEmissiveLight* light = calloc(1, sizeof *light);
	char detail[192];
	const AeronFlightEmissiveLightResult result =
		light ? Aeron_FlightEmissiveLightRead(bytes, size, render, model->component_count, light, detail,
											  sizeof detail)
			  : AERON_FLIGHT_EMISSIVE_LIGHT_OUT_OF_MEMORY;
	if (result == AERON_FLIGHT_EMISSIVE_LIGHT_OK) {
		model->emissive_light = light;
		build_model_light_looks(data, extension, model, hash, source_label);
		return;
	}
	free(light);
	if (result == AERON_FLIGHT_EMISSIVE_LIGHT_STALE)
		SDL_Log("[flight_model] '%s' has emissive light data made for other flipbook frames; it draws "
				"without the emissive light",
				source_label);
	else if (result == AERON_FLIGHT_EMISSIVE_LIGHT_OUT_OF_MEMORY)
		SDL_Log("[flight_model] '%s': out of memory reading its emissive light data; it draws without the "
				"emissive light",
				source_label);
	else
		SDL_Log("[flight_model] '%s' has invalid emissive light data (%s); it draws without the emissive "
				"light",
				source_label, detail);
}

static void build_model_emissive_light(const cgltf_data* data, AeronFlightModel* model,
									   const char* source_label) {
	cJSON* extension = NULL;
	if (parse_cooked_extension(data->scene->nodes[0], &extension))
		read_model_emissive_light(data, extension, model, source_label);
	else
		SDL_Log("[flight_model] '%s' has invalid cooked data; it draws without the emissive light",
				source_label);
	cJSON_Delete(extension);
}

static uint32_t lod_read_u32(const uint8_t* p) {
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static float lod_read_float(const uint8_t* p) {
	const uint32_t bits = lod_read_u32(p);
	float value;
	memcpy(&value, &bits, sizeof value);
	return value;
}

/* An added vertex in lodData: source, primitive, uv[2], normal[3],
 * tangent[4]. */
#define LOD_ADDED_VERTEX_SIZE 44

/* Checks the cooked lodData against level 0 and fills render.lods, with
 * the indices and added vertices. Returns false with `detail` when it
 * doesn't fit. */
static bool load_lod_data(AeronFlightModel* model, char* detail, size_t detail_size) {
	AeronGltfModel* render = &model->render;
	const uint8_t* p = model->lod_data;
	const size_t size = model->lod_data_size;
	if (size < 16 || memcmp(p, "ALOD", 4) != 0 || lod_read_u32(p + 4) != 1) {
		snprintf(detail, detail_size, "not version 1 level data");
		return false;
	}
	const uint32_t levels = lod_read_u32(p + 8);
	if (levels == 0 || levels > AERON_GLTF_MAX_LODS || lod_read_u32(p + 12) != render->vertex_count ||
		size < 16 + (size_t)levels * 36) {
		snprintf(detail, detail_size, "%u levels over %u vertices, for a model of %u vertices", levels,
				 lod_read_u32(p + 12), render->vertex_count);
		return false;
	}
	/* The level indices point into the merged arrays that the loader
	 * builds, so they only fit the triangles they were made from. */
	if (render_mesh_hash(model) != model->lod_mesh_hash) {
		snprintf(detail, detail_size, "made for other geometry");
		return false;
	}
	/* The level headers, and the size they add up to. */
	AeronGltfLod lods[AERON_GLTF_MAX_LODS];
	uint32_t added[AERON_GLTF_MAX_LODS];
	size_t needed = 16 + (size_t)levels * 36;
	uint64_t total_indices = 0, total_added = 0;
	for (uint32_t l = 0; l < levels; l++) {
		const uint8_t* h = p + 16 + (size_t)l * 36;
		lods[l].error = lod_read_float(h);
		lods[l].index_count = lod_read_u32(h + 4);
		lods[l].index_offset = (uint32_t)total_indices;
		uint64_t ranges = 0;
		for (int k = 0; k < 6; k++) {
			lods[l].ranges[k] = lod_read_u32(h + 8 + 4 * (size_t)k);
			if (k % 2 == 0)
				ranges += lods[l].ranges[k];
		}
		added[l] = lod_read_u32(h + 32);
		lods[l].added_vertex_count = added[l];
		if (!(lods[l].error >= 0.0f) || !isfinite(lods[l].error) || lods[l].index_count % 3 != 0 ||
			ranges != lods[l].index_count || lods[l].ranges[1] > lods[l].ranges[0] ||
			lods[l].ranges[3] > lods[l].ranges[2] || lods[l].ranges[5] > lods[l].ranges[4]) {
			snprintf(detail, detail_size, "level %u has invalid ranges", l + 1);
			return false;
		}
		total_indices += lods[l].index_count;
		total_added += added[l];
		needed += 4 * (size_t)lods[l].index_count + LOD_ADDED_VERTEX_SIZE * (size_t)added[l];
	}
	if (needed != size || total_indices > UINT32_MAX || render->vertex_count + total_added > UINT32_MAX) {
		snprintf(detail, detail_size, "size %zu, expected %zu", size, needed);
		return false;
	}
	uint32_t* indices = malloc(sizeof *indices * (size_t)(total_indices ? total_indices : 1));
	AeronGltfVertex* vertices =
		realloc(render->vertices, sizeof *vertices * (size_t)(render->vertex_count + total_added));
	if (!indices || !vertices) {
		free(indices);
		if (vertices)
			render->vertices = vertices;
		snprintf(detail, detail_size, "out of memory");
		return false;
	}
	render->vertices = vertices;
	const uint8_t* q = p + 16 + (size_t)levels * 36;
	uint32_t next = render->vertex_count;
	for (uint32_t l = 0; l < levels; l++) {
		/* A level's indices may use level 0's vertices and those added up to
		 * and including its own. */
		const uint32_t limit = next + added[l];
		for (uint32_t i = 0; i < lods[l].index_count; i++, q += 4) {
			indices[lods[l].index_offset + i] = lod_read_u32(q);
			if (indices[lods[l].index_offset + i] >= limit) {
				free(indices);
				snprintf(detail, detail_size, "level %u indexes past its vertices", l + 1);
				return false;
			}
		}
		for (uint32_t a = 0; a < added[l]; a++, q += LOD_ADDED_VERTEX_SIZE) {
			const uint32_t source = lod_read_u32(q);
			const uint32_t prim = lod_read_u32(q + 4);
			if (source >= render->vertex_count || prim >= render->total_prim_count) {
				free(indices);
				snprintf(detail, detail_size, "level %u adds an invalid vertex", l + 1);
				return false;
			}
			/* The source gives the position and the component. */
			AeronGltfVertex* v = &vertices[next++];
			*v = vertices[source];
			v->prim_id = prim;
			v->uv[0] = lod_read_float(q + 8);
			v->uv[1] = lod_read_float(q + 12);
			for (int k = 0; k < 3; k++)
				v->normal[k] = lod_read_float(q + 16 + 4 * (size_t)k);
			for (int k = 0; k < 4; k++)
				v->tangent[k] = lod_read_float(q + 28 + 4 * (size_t)k);
		}
	}
	render->lod_count = levels;
	memcpy(render->lods, lods, sizeof lods[0] * levels);
	render->lod_indices = indices;
	render->lod_index_count = (uint32_t)total_indices;
	render->lod_vertex_count = (uint32_t)total_added;
	return true;
}

bool Aeron_FlightModelLightLevels(const AeronGltfModel* render, const AeronFlightEmissiveLight* light,
								  AeronGltfModel* out) {
	uint64_t total = light->level_corner_count;
	for (uint32_t l = 0; l < render->lod_count; l++)
		if (render->lods[l].added_vertex_count)
			total += render->lods[l].index_count;
	uint32_t* indices = total <= UINT32_MAX ? malloc(sizeof *indices * (size_t)(total ? total : 1)) : NULL;
	if (!indices)
		return false;
	AeronGltfLod lods[AERON_GLTF_MAX_LODS];
	uint32_t count = 0, offset = 0;
	for (uint32_t l = 0; l < light->level_count && count < AERON_GLTF_MAX_LODS; l++) {
		const AeronFlightEmissiveLightLevel* level = &light->levels[l];
		lods[count] = (AeronGltfLod) { .error = level->error,
									   .index_offset = offset,
									   .index_count = level->corner_count };
		memcpy(lods[count].ranges, level->ranges, sizeof level->ranges);
		for (uint32_t i = 0; i < level->corner_count; i++)
			indices[offset + i] = render->indices[light->level_corners[level->corner_first + i]];
		offset += level->corner_count;
		count++;
	}
	for (uint32_t l = 0; l < render->lod_count && count < AERON_GLTF_MAX_LODS; l++) {
		const AeronGltfLod* lod = &render->lods[l];
		if (!lod->added_vertex_count)
			continue;
		lods[count] = *lod;
		lods[count].index_offset = offset;
		memcpy(indices + offset, render->lod_indices + lod->index_offset, sizeof *indices * lod->index_count);
		offset += lod->index_count;
		count++;
	}
	*out = *render;
	out->lod_indices = indices;
	out->lod_index_count = offset;
	out->lod_count = count;
	memset(out->lods, 0, sizeof out->lods);
	memcpy(out->lods, lods, sizeof lods[0] * count);
	return true;
}

/* Replaces the model's levels of detail with the ones that can read its
 * lightmap. Returns false when out of memory, and doesn't change them. */
static bool use_light_levels(AeronFlightModel* model) {
	AeronGltfModel render;
	if (!Aeron_FlightModelLightLevels(&model->render, model->emissive_light, &render))
		return false;
	free(model->render.lod_indices);
	model->render = render;
	return true;
}

/* Loads the cooked levels of detail. Levels that don't fit the model are
 * left out, with a warning: the model then draws level 0 only. A model
 * whose emissive light has levels takes those first (use_light_levels). */
static void build_lods(AeronFlightModel* model, const char* source_label) {
	if (!model->render.vertex_count || model->render.index_count < 3)
		return;
	char detail[160] = { 0 };
	if (model->has_lod_data && !load_lod_data(model, detail, sizeof detail))
		SDL_Log("[flight_model] '%s' has invalid cooked level data (%s); it draws at full detail only",
				source_label, detail);
	AeronFlightEmissiveLight* light = model->emissive_light;
	if (light && light->level_count && !use_light_levels(model)) {
		SDL_Log("[flight_model] '%s': out of memory for its emissive light's levels of detail; its lower "
				"levels draw without the emissive light",
				source_label);
		/* The model keeps its own levels, which can't read the lightmap, so
		 * the light's levels are removed. */
		light->flags &= ~AERON_FLIGHT_EMISSIVE_LIGHT_LEVELS;
		light->level_count = 0;
		light->level_corner_count = 0;
		free(light->level_corners);
		light->level_corners = NULL;
	}
}

bool Aeron_FlightModelBuildData(const cgltf_data* data, const char* source_label, AeronFlightModel* out) {
	if (!data || !out)
		return false;
	memset(out, 0, sizeof *out);
	if (cgltf_validate((cgltf_data*)data) != cgltf_result_success ||
		!build_semantics(data, source_label, out) ||
		!Aeron_GltfMeshBuildData(data, source_label, &out->render)) {
		SDL_Log("[flight_model] '%s' has an invalid %s contract",
				source_label ? source_label : "<memory glTF>", AERON_FLIGHT_MODEL_EXTENSION);
		Aeron_FlightModelFree(out);
		return false;
	}
	if (!build_render_bvh(out, source_label ? source_label : "<memory glTF>") ||
		!build_model_probes(data, out, source_label ? source_label : "<memory glTF>")) {
		Aeron_FlightModelFree(out);
		return false;
	}
	build_model_emissive_light(data, out, source_label ? source_label : "<memory glTF>");
	build_lods(out, source_label ? source_label : "<memory glTF>");
	return true;
}

static cgltf_data* parse_glb_memory(const void* bytes, size_t size) {
	cgltf_options options = { 0 };
	cgltf_data* data = NULL;
	if (cgltf_parse(&options, bytes, size, &data) != cgltf_result_success)
		return NULL;
	/* Attaches the GLB binary chunk (and decodes data: URIs). Without a base
	 * path, buffers referencing external files fail to load, as they should
	 * for an in-memory GLB. */
	if (cgltf_load_buffers(&options, data, NULL) != cgltf_result_success) {
		cgltf_free(data);
		return NULL;
	}
	for (cgltf_size index = 0; index < data->buffers_count; ++index) {
		if (!data->buffers[index].data) {
			cgltf_free(data);
			return NULL;
		}
	}
	return data;
}

bool Aeron_FlightModelBuildMemory(const void* bytes, size_t size, const char* source_label,
								  AeronFlightModel* out) {
	if (!bytes || !size || !source_label || !source_label[0] || !out)
		return false;
	cgltf_data* data = parse_glb_memory(bytes, size);
	if (!data)
		return false;
	const bool built = Aeron_FlightModelBuildData(data, source_label, out);
	cgltf_free(data);
	return built;
}

bool Aeron_FlightModelBuildSemanticsMemory(const void* bytes, size_t size, const char* source_label,
										   AeronFlightModel* out) {
	if (!bytes || !size || !source_label || !source_label[0] || !out)
		return false;
	memset(out, 0, sizeof *out);
	cgltf_data* data = parse_glb_memory(bytes, size);
	if (!data)
		return false;
	const bool built =
		cgltf_validate(data) == cgltf_result_success && build_semantics(data, source_label, out);
	cgltf_free(data);
	if (!built) {
		SDL_Log("[flight_model] '%s' has an invalid %s contract", source_label, AERON_FLIGHT_MODEL_EXTENSION);
		Aeron_FlightModelFreeSemantics(out);
	}
	return built;
}

bool Aeron_FlightModelReadDescriptorBounds(const void* json, size_t size, AeronFlightBounds* out) {
	if (!json || !size || !out)
		return false;
	cgltf_options options = { 0 };
	cgltf_data* data = NULL;
	if (cgltf_parse(&options, json, size, &data) != cgltf_result_success)
		return false;
	const cgltf_node* root = data->scene && data->scene->nodes_count == 1 ? data->scene->nodes[0] : NULL;
	bool ok = root && node_role(root) == FLIGHT_ROLE_MODEL && root->children_count > 0;
	bool have_bounds = false;
	memset(out, 0, sizeof *out);
	for (cgltf_size index = 0; ok && index < root->children_count; ++index) {
		const cgltf_node* node = root->children[index];
		cJSON* extension = parse_flight_extension(node);
		float span[3], center[3], bounds_min[3], bounds_max[3];
		AeronFlightComponent component;
		ok = extension && json_role(extension) == FLIGHT_ROLE_COMPONENT &&
			 json_vector(cJSON_GetObjectItemCaseSensitive(extension, "span"), span, 3) &&
			 json_vector(cJSON_GetObjectItemCaseSensitive(extension, "center"), center, 3) &&
			 json_vector(cJSON_GetObjectItemCaseSensitive(extension, "boundsMin"), bounds_min, 3) &&
			 json_vector(cJSON_GetObjectItemCaseSensitive(extension, "boundsMax"), bounds_max, 3);
		cJSON_Delete(extension);
		if (!ok)
			break;
		float matrix[16];
		cgltf_node_transform_world(node, matrix);
		memset(&component, 0, sizeof component);
		ok = transform_descriptor_geometry(matrix, span, center, bounds_min, bounds_max, &component);
		if (ok) {
			bounds_include(out, &component.descriptor_bounds.min, &have_bounds);
			bounds_include(out, &component.descriptor_bounds.max, &have_bounds);
		}
	}
	cgltf_free(data);
	return ok && have_bounds;
}

void Aeron_FlightModelReleaseRenderData(AeronFlightModel* model) {
	if (!model)
		return;
	Aeron_GltfMeshFree(&model->render);
	AeronFaceBvh_Free(model->render_bvh);
	model->render_bvh = NULL;
	Aeron_FlightProbesFree(model->probes);
	free(model->probes);
	model->probes = NULL;
	Aeron_FlightEmissiveLightFree(model->emissive_light);
	free(model->emissive_light);
	model->emissive_light = NULL;
	for (uint32_t look = 0; look < model->light_look_count; ++look)
		free(model->light_looks[look].block);
	free(model->light_looks);
	model->light_looks = NULL;
	model->light_look_count = 0;
}

void Aeron_FlightModelReleaseSimulationData(AeronFlightModel* model) {
	if (!model)
		return;
	for (uint32_t index = 0; index < model->component_count; ++index) {
		AeronFlightComponent* component = &model->components[index];
		free(component->topology.positions);
		free(component->topology.faces);
		free(component->hardpoints);
		free(component->tags);
		free(component->simulation_data);
		memset(&component->topology, 0, sizeof component->topology);
		component->hardpoint_count = 0;
		component->hardpoints = NULL;
		component->tag_count = 0;
		component->tags = NULL;
		component->has_simulation_data = false;
		component->simulation_data = NULL;
		component->simulation_data_size = 0;
	}
	free(model->render_data);
	free(model->lod_data);
	free(model->articulations);
	free(model->articulation_settings);
	free(model->component_sets);
	model->has_lod_data = false;
	model->lod_data = NULL;
	model->lod_data_size = 0;
	model->component_set_count = 0;
	model->component_sets = NULL;
	model->has_render_data = false;
	model->render_data = NULL;
	model->render_data_size = 0;
	model->articulation_count = 0;
	model->articulations = NULL;
	model->articulation_setting_count = 0;
	model->articulation_settings = NULL;
}

void Aeron_FlightModelFree(AeronFlightModel* model) {
	if (!model)
		return;
	Aeron_FlightModelReleaseRenderData(model);
	Aeron_FlightModelFreeSemantics(model);
}

void Aeron_FlightModelFreeSemantics(AeronFlightModel* model) {
	if (!model)
		return;
	for (uint32_t index = 0; index < model->component_count; ++index) {
		AeronFlightComponent* component = &model->components[index];
		free(component->topology.positions);
		free(component->topology.faces);
		free(component->hardpoints);
		free(component->tags);
		free(component->simulation_data);
	}
	free(model->components);
	free(model->articulations);
	free(model->articulation_settings);
	free(model->component_sets);
	free(model->engine_glows);
	free(model->lights);
	free(model->controls);
	free(model->render_data);
	free(model->lod_data);
	/* Render data has its own release path; leave it untouched. */
	const AeronGltfModel render = model->render;
	AeronFaceBvh* const render_bvh = model->render_bvh;
	AeronFlightProbes* const probes = model->probes;
	AeronFlightEmissiveLight* const emissive_light = model->emissive_light;
	AeronFlightLightLook* const light_looks = model->light_looks;
	const uint32_t light_look_count = model->light_look_count;
	memset(model, 0, sizeof *model);
	model->render = render;
	model->render_bvh = render_bvh;
	model->probes = probes;
	model->emissive_light = emissive_light;
	model->light_looks = light_looks;
	model->light_look_count = light_look_count;
}

uint32_t Aeron_FlightModelCountTag(const AeronFlightModel* model, const char* tag) {
	uint32_t count = 0;
	if (!model || !tag)
		return 0;
	/* Duplicates within one component are dropped at load, so each match is
	 * a distinct component. */
	for (uint32_t index = 0; index < model->component_count; ++index) {
		const AeronFlightComponent* component = &model->components[index];
		for (uint32_t tag_index = 0; tag_index < component->tag_count; ++tag_index)
			if (strcmp(component->tags[tag_index].name, tag) == 0)
				++count;
	}
	return count;
}
