#include "aeron/scene/environment.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct AeronEnvironmentDefinitionSet {
	AeronEnvironmentDefinition* definitions;
	uint32_t count;
};

static bool env_error(AeronConfigError* error, const AeronConfigNode* node, const char* format, ...) {
	if (error) {
		va_list args;
		memset(error, 0, sizeof *error);
		error->code = AERON_CONFIG_ERROR_INVALID_ARGUMENT;
		if (node) {
			const char* source_path = AeronConfigNode_SourcePath(node);
			error->root = AeronConfigNode_SourceRoot(node);
			error->line = AeronConfigNode_Line(node);
			error->column = AeronConfigNode_Column(node);
			snprintf(error->path, sizeof error->path, "%s", source_path ? source_path : "<configuration>");
		}
		va_start(args, format);
		vsnprintf(error->message, sizeof error->message, format, args);
		va_end(args);
	}
	return false;
}

bool AeronEnvironment_IsValidName(const char* name) {
	if (!name)
		return false;
	const size_t length = strlen(name);
	if (length == 0 || length >= AERON_ENV_NAME_MAX)
		return false;
	for (size_t i = 0; i < length; ++i) {
		const char c = name[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_'))
			return false;
	}
	return true;
}

static bool key_allowed(const char* key, const char* const* allowed, size_t count) {
	for (size_t i = 0; i < count; ++i)
		if (strcmp(key, allowed[i]) == 0)
			return true;
	return false;
}

/* `what` names the map in messages, e.g. "environment 'red_nebula'". */
static bool check_fields(const AeronConfigNode* map, const char* what, const char* const* allowed,
						 size_t count, AeronConfigError* error) {
	for (size_t i = 0; i < AeronConfigNode_MapCount(map); ++i) {
		const char* key = AeronConfigNode_MapKeyAt(map, i);
		if (!key_allowed(key, allowed, count))
			return env_error(error, AeronConfigNode_MapValueAt(map, i),
							 "%s: unknown or disallowed field '%s'", what, key);
	}
	return true;
}

static const AeronConfigNode* require_field(const AeronConfigNode* map, const char* what, const char* key,
											AeronConfigError* error) {
	const AeronConfigNode* node = AeronConfigNode_MapGet(map, key);
	if (!node)
		env_error(error, map, "%s: missing required field '%s'", what, key);
	return node;
}

static bool node_number(const AeronConfigNode* node, double* out) {
	const AeronConfigNodeType type = AeronConfigNode_Type(node);
	if (type != AERON_CONFIG_INT && type != AERON_CONFIG_FLOAT)
		return false;
	*out = AeronConfigNode_Float(node, NAN);
	return isfinite(*out) != 0;
}

static bool read_number(const AeronConfigNode* map, const char* what, const char* key, bool required,
						double min, double max, float* out, AeronConfigError* error) {
	const AeronConfigNode* node = AeronConfigNode_MapGet(map, key);
	if (!node) {
		if (required)
			return env_error(error, map, "%s: missing required field '%s'", what, key);
		return true;
	}
	double value = 0.0;
	if (!node_number(node, &value))
		return env_error(error, node, "%s: '%s' must be a finite number", what, key);
	/* Some limits are floats, and 0.9999 as a double is above 0.9999f. */
	if ((float)value < (float)min || (float)value > (float)max)
		return env_error(error, node, "%s: '%s' must be between %g and %g", what, key, min, max);
	*out = (float)value;
	return true;
}

static bool read_bool(const AeronConfigNode* map, const char* what, const char* key, bool* out,
					  AeronConfigError* error) {
	const AeronConfigNode* node = require_field(map, what, key, error);
	if (!node)
		return false;
	if (AeronConfigNode_Type(node) != AERON_CONFIG_BOOL)
		return env_error(error, node, "%s: '%s' must be boolean", what, key);
	*out = AeronConfigNode_Bool(node, 0) != 0;
	return true;
}

static bool read_path(const AeronConfigNode* map, const char* what, const char* key, char* out, size_t size,
					  AeronConfigError* error) {
	const AeronConfigNode* node = require_field(map, what, key, error);
	if (!node)
		return false;
	if (AeronConfigNode_Type(node) != AERON_CONFIG_STRING)
		return env_error(error, node, "%s: '%s' must be a string", what, key);
	const char* value = AeronConfigNode_String(node, "");
	const size_t length = strlen(value);
	if (length == 0)
		return env_error(error, node, "%s: '%s' must not be empty", what, key);
	if (length >= size)
		return env_error(error, node, "%s: '%s' must be shorter than %zu bytes", what, key, size);
	memcpy(out, value, length + 1);
	return true;
}

/* Reads a three-element numeric sequence. */
static bool read_vec3(const AeronConfigNode* map, const char* what, const char* key, float out[3],
					  const AeronConfigNode** out_node, AeronConfigError* error) {
	const AeronConfigNode* node = require_field(map, what, key, error);
	if (!node)
		return false;
	if (AeronConfigNode_Type(node) != AERON_CONFIG_SEQUENCE || AeronConfigNode_SequenceCount(node) != 3)
		return env_error(error, node, "%s: '%s' must be a sequence of three numbers", what, key);
	for (size_t i = 0; i < 3; ++i) {
		double value = 0.0;
		if (!node_number(AeronConfigNode_SequenceGet(node, i), &value))
			return env_error(error, node, "%s: '%s' must contain three finite numbers", what, key);
		out[i] = (float)value;
	}
	if (out_node)
		*out_node = node;
	return true;
}

/* Linear RGB radiance added uniformly to the diffuse ambient. */
static bool read_ambient_fill(const AeronConfigNode* map, const char* what, float out[3],
							  AeronConfigError* error) {
	const AeronConfigNode* node = NULL;
	if (!read_vec3(map, what, "ambient_fill", out, &node, error))
		return false;
	for (int i = 0; i < 3; ++i)
		if (out[i] < 0.0f || out[i] > AERON_ENV_MAX_RADIANCE)
			return env_error(error, node, "%s: 'ambient_fill' values must be between 0 and %g", what,
							 (double)AERON_ENV_MAX_RADIANCE);
	return true;
}

float AeronEnvironment_NormalizeDegrees(float degrees) {
	float value = fmodf(degrees, 360.0f);
	if (value < 0.0f)
		value += 360.0f;
	return value >= 360.0f ? 0.0f : value;
}

static bool parse_visual(const AeronConfigNode* light_map, const char* what,
						 AeronEnvironmentLightDefinition* light, AeronConfigError* error) {
	static const char* const disc_fields[] = { "kind", "radiance_scale", "glow_radius_degrees",
											   "glow_strength" };
	static const char* const sprite_fields[] = { "kind", "sprite", "angular_size_degrees",
												 "sprite_strength" };

	const AeronConfigNode* visual = AeronConfigNode_MapGet(light_map, "visual");
	if (!visual) {
		light->visual = AERON_ENV_SUN_NONE;
		return true;
	}
	if (AeronConfigNode_Type(visual) == AERON_CONFIG_STRING &&
		strcmp(AeronConfigNode_String(visual, ""), "none") == 0) {
		light->visual = AERON_ENV_SUN_PAINTED;
		return true;
	}
	if (AeronConfigNode_Type(visual) != AERON_CONFIG_MAP)
		return env_error(error, visual, "%s: 'visual' must be a map or 'none'", what);
	const AeronConfigNode* kind = require_field(visual, what, "kind", error);
	if (!kind)
		return false;
	const char* kind_name = AeronConfigNode_String(kind, NULL);
	char visual_what[160];
	snprintf(visual_what, sizeof visual_what, "%s visual", what);

	if (kind_name && strcmp(kind_name, "disc") == 0) {
		light->visual = AERON_ENV_SUN_DISC;
		if (!check_fields(visual, visual_what, disc_fields, sizeof disc_fields / sizeof disc_fields[0],
						  error) ||
			!read_number(visual, visual_what, "radiance_scale", true, 0.0, 16.0, &light->radiance_scale,
						 error) ||
			!read_number(visual, visual_what, "glow_radius_degrees", false, 0.0, 30.0,
						 &light->glow_radius_degrees, error) ||
			!read_number(visual, visual_what, "glow_strength", false, 0.0, 16.0, &light->glow_strength,
						 error))
			return false;
		if (light->glow_strength > 0.0f && light->glow_radius_degrees < light->angular_radius_degrees)
			return env_error(error, visual,
							 "%s: 'glow_radius_degrees' must be at least the light's angular radius when "
							 "'glow_strength' is nonzero",
							 visual_what);
		return true;
	}
	if (kind_name && strcmp(kind_name, "sprite") == 0) {
		light->visual = AERON_ENV_SUN_SPRITE;
		return check_fields(visual, visual_what, sprite_fields,
							sizeof sprite_fields / sizeof sprite_fields[0], error) &&
			   read_path(visual, visual_what, "sprite", light->sprite_path, sizeof light->sprite_path,
						 error) &&
			   read_number(visual, visual_what, "angular_size_degrees", true, 0.01, 60.0,
						   &light->angular_size_degrees, error) &&
			   read_number(visual, visual_what, "sprite_strength", true, 0.0, AERON_ENV_MAX_RADIANCE,
						   &light->sprite_strength, error);
	}
	return env_error(error, kind, "%s: 'kind' must be 'disc' or 'sprite'", visual_what);
}

static bool parse_light(const AeronConfigNode* map, const char* owner, size_t index,
						AeronEnvironmentLightDefinition* light, AeronConfigError* error) {
	static const char* const fields[] = {
		"name",          "direction_cube",         "color_linear", "intensity", "primary",
		"casts_shadows", "angular_radius_degrees", "lens_flare",   "visual",
	};
	char what[160];
	snprintf(what, sizeof what, "%s light %zu", owner, index);
	if (AeronConfigNode_Type(map) != AERON_CONFIG_MAP)
		return env_error(error, map, "%s must be a map", what);
	if (!check_fields(map, what, fields, sizeof fields / sizeof fields[0], error))
		return false;

	const AeronConfigNode* name = require_field(map, what, "name", error);
	if (!name)
		return false;
	if (!AeronEnvironment_IsValidName(AeronConfigNode_String(name, NULL)))
		return env_error(error, name,
						 "%s: 'name' must be 1 to 63 characters of lower-case letters, digits, '.' and '_'",
						 what);
	snprintf(light->name, sizeof light->name, "%s", AeronConfigNode_String(name, ""));
	snprintf(what, sizeof what, "%s light '%s'", owner, light->name);

	const AeronConfigNode* direction_node = NULL;
	if (!read_vec3(map, what, "direction_cube", light->direction_cube, &direction_node, error))
		return false;
	const float length = sqrtf(light->direction_cube[0] * light->direction_cube[0] +
							   light->direction_cube[1] * light->direction_cube[1] +
							   light->direction_cube[2] * light->direction_cube[2]);
	if (!(length > 1e-4f))
		return env_error(error, direction_node, "%s: 'direction_cube' must have a nonzero length", what);
	for (int i = 0; i < 3; ++i)
		light->direction_cube[i] /= length;

	const AeronConfigNode* color_node = NULL;
	if (!read_vec3(map, what, "color_linear", light->color_linear, &color_node, error))
		return false;
	for (int i = 0; i < 3; ++i)
		if (light->color_linear[i] < 0.0f || light->color_linear[i] > 16.0f)
			return env_error(error, color_node, "%s: 'color_linear' values must be between 0 and 16", what);

	return read_number(map, what, "intensity", true, 0.0, AERON_ENV_MAX_LIGHT_INTENSITY, &light->intensity,
					   error) &&
		   read_bool(map, what, "primary", &light->primary, error) &&
		   read_bool(map, what, "casts_shadows", &light->casts_shadows, error) &&
		   read_number(map, what, "angular_radius_degrees", true, 0.01, 5.0, &light->angular_radius_degrees,
					   error) &&
		   read_bool(map, what, "lens_flare", &light->lens_flare, error) &&
		   parse_visual(map, what, light, error);
}

bool AeronEnvironment_ParseLights(const AeronConfigNode* lights, const char* owner,
								  AeronEnvironmentLightDefinition out[AERON_ENV_MAX_LIGHTS],
								  uint32_t* out_count, int32_t* out_primary, AeronConfigError* error) {
	if (!owner)
		owner = "environment";
	if (!lights || !out || !out_count || !out_primary)
		return env_error(error, lights, "%s: missing 'directional_lights'", owner);
	if (AeronConfigNode_Type(lights) != AERON_CONFIG_SEQUENCE)
		return env_error(error, lights, "%s: 'directional_lights' must be a sequence", owner);
	const size_t count = AeronConfigNode_SequenceCount(lights);
	if (count > AERON_ENV_MAX_LIGHTS)
		return env_error(error, lights, "%s: at most %d directional lights are allowed", owner,
						 AERON_ENV_MAX_LIGHTS);

	memset(out, 0, sizeof(AeronEnvironmentLightDefinition) * AERON_ENV_MAX_LIGHTS);
	*out_count = 0;
	*out_primary = -1;
	for (size_t i = 0; i < count; ++i) {
		const AeronConfigNode* node = AeronConfigNode_SequenceGet(lights, i);
		AeronEnvironmentLightDefinition* light = &out[i];
		if (!parse_light(node, owner, i, light, error))
			return false;
		for (size_t j = 0; j < i; ++j)
			if (strcmp(out[j].name, light->name) == 0)
				return env_error(error, node, "%s: duplicate light name '%s'", owner, light->name);
		if (light->casts_shadows && !light->primary)
			return env_error(error, node, "%s light '%s': 'casts_shadows' requires 'primary'", owner,
							 light->name);
		if (light->primary) {
			if (*out_primary >= 0)
				return env_error(error, node, "%s: more than one light sets 'primary'", owner);
			*out_primary = (int32_t)i;
		}
	}
	*out_count = (uint32_t)count;
	return true;
}

static bool parse_lights(const AeronConfigNode* environment_map, AeronEnvironmentDefinition* def,
						 AeronConfigError* error) {
	char what[160];
	snprintf(what, sizeof what, "environment '%s'", def->name);
	const AeronConfigNode* lights = require_field(environment_map, what, "directional_lights", error);
	return lights && AeronEnvironment_ParseLights(lights, what, def->lights, &def->light_count,
												  &def->primary_light_index, error);
}

static bool parse_overlay(const AeronConfigNode* map, const char* what, AeronEnvironmentDefinition* def,
						  AeronConfigError* error) {
	static const char* const fields[] = { "cube", "rotation_degrees" };

	const AeronConfigNode* overlay = AeronConfigNode_MapGet(map, "overlay");
	if (!overlay)
		return true;
	if (AeronConfigNode_Type(overlay) != AERON_CONFIG_MAP)
		return env_error(error, overlay, "%s: 'overlay' must be a map", what);
	if (!AeronConfigNode_MapGet(map, "radiance"))
		return env_error(error, overlay, "%s: 'overlay' requires 'radiance'", what);
	char overlay_what[180];
	snprintf(overlay_what, sizeof overlay_what, "%s overlay", what);
	if (!check_fields(overlay, overlay_what, fields, sizeof fields / sizeof fields[0], error) ||
		!read_path(overlay, overlay_what, "cube", def->overlay_path, sizeof def->overlay_path, error) ||
		(AeronConfigNode_MapGet(overlay, "rotation_degrees") &&
		 !read_vec3(overlay, overlay_what, "rotation_degrees", def->overlay_rotation_degrees, NULL, error)))
		return false;
	for (int i = 0; i < 3; ++i)
		def->overlay_rotation_degrees[i] =
			AeronEnvironment_NormalizeDegrees(def->overlay_rotation_degrees[i]);
	return true;
}

/* Reads `above` or `below`, and `up`, into `fog->layer`. Call this after
 * reading the fog's clouds, which give the layer's default cloud opacity. */
static bool parse_fog_layer(const AeronConfigNode* fog_map, const char* what, AeronEnvironmentFog* fog,
							AeronConfigError* error) {
	static const char* const fields[] = { "altitude", "fade", "visibility", "clouds" };
	static const char* const cloud_fields[] = { "coverage", "opacity" };

	const AeronConfigNode* above = AeronConfigNode_MapGet(fog_map, "above");
	const AeronConfigNode* below = AeronConfigNode_MapGet(fog_map, "below");
	const AeronConfigNode* up = AeronConfigNode_MapGet(fog_map, "up");
	if (above && below)
		return env_error(error, below, "%s: can't have both 'above' and 'below'", what);
	const AeronConfigNode* map = above ? above : below;
	if (!map) {
		if (up)
			return env_error(error, up, "%s: 'up' needs 'above' or 'below'", what);
		return true;
	}
	const char* key = above ? "above" : "below";
	char layer_what[200];
	snprintf(layer_what, sizeof layer_what, "%s %s", what, key);
	if (AeronConfigNode_Type(map) != AERON_CONFIG_MAP)
		return env_error(error, map, "%s: must be a map", layer_what);
	AeronEnvironmentFogLayer* layer = &fog->layer;
	layer->fade_m = AERON_ENV_FOG_DEFAULT_FADE;
	layer->up[2] = 1.0f;
	if (fog->clouds.enabled)
		layer->clouds_opacity = fog->clouds.opacity;
	if (!check_fields(map, layer_what, fields, sizeof fields / sizeof fields[0], error) ||
		!read_number(map, layer_what, "fade", false, AERON_ENV_FOG_MIN_FADE, AERON_ENV_FOG_MAX_FADE,
					 &layer->fade_m, error))
		return false;
	const AeronConfigNode* altitude = require_field(map, layer_what, "altitude", error);
	if (!altitude)
		return false;
	if (!node_number(altitude, &layer->altitude_m))
		return env_error(error, altitude, "%s: 'altitude' must be a finite number", layer_what);
	if (fabs(layer->altitude_m) > AERON_ENV_FOG_MAX_ALTITUDE)
		return env_error(error, altitude, "%s: 'altitude' must be between %.0f and %.0f", layer_what,
						 -AERON_ENV_FOG_MAX_ALTITUDE, AERON_ENV_FOG_MAX_ALTITUDE);
	const AeronConfigNode* visibility = AeronConfigNode_MapGet(map, "visibility");
	if (visibility && AeronConfigNode_Type(visibility) == AERON_CONFIG_STRING) {
		if (strcmp(AeronConfigNode_String(visibility, ""), "none") != 0)
			return env_error(error, visibility, "%s: 'visibility' must be a number or 'none'", layer_what);
	} else if (visibility && !read_number(map, layer_what, "visibility", true, AERON_ENV_FOG_MIN_VISIBILITY,
										  AERON_ENV_FOG_MAX_VISIBILITY, &layer->visibility_m, error)) {
		return false;
	}
	const AeronConfigNode* clouds = AeronConfigNode_MapGet(map, "clouds");
	if (clouds) {
		char cloud_what[220];
		snprintf(cloud_what, sizeof cloud_what, "%s clouds", layer_what);
		if (AeronConfigNode_Type(clouds) != AERON_CONFIG_MAP)
			return env_error(error, clouds, "%s: must be a map", cloud_what);
		if (!fog->clouds.enabled)
			return env_error(error, clouds, "%s: the fog must have 'clouds' too", cloud_what);
		if (!check_fields(clouds, cloud_what, cloud_fields, sizeof cloud_fields / sizeof cloud_fields[0],
						  error) ||
			!read_number(clouds, cloud_what, "coverage", false, 0.0, 1.0, &layer->clouds_coverage, error) ||
			!read_number(clouds, cloud_what, "opacity", false, 0.0, AERON_ENV_FOG_MAX_CLOUD_OPACITY,
						 &layer->clouds_opacity, error))
			return false;
	}
	if (up) {
		if (!read_vec3(fog_map, what, "up", layer->up, NULL, error))
			return false;
		const double length = sqrt((double)layer->up[0] * layer->up[0] + (double)layer->up[1] * layer->up[1] +
								   (double)layer->up[2] * layer->up[2]);
		if (!(length > 1e-6) || !isfinite(length))
			return env_error(error, up, "%s: 'up' can't be [0, 0, 0]", what);
	}
	layer->side = above ? AERON_ENV_FOG_LAYER_ABOVE : AERON_ENV_FOG_LAYER_BELOW;
	return true;
}

bool AeronEnvironment_ParseFog(const AeronConfigNode* node, const char* owner, bool has_specular,
							   AeronEnvironmentFog* out, AeronConfigError* error) {
	static const char* const fields[] = { "visibility", "color",  "intensity", "sun_glow", "clouds",
										  "start",      "lights", "above",     "below",    "up" };
	static const char* const cloud_fields[] = { "opacity", "coverage", "range",      "size",
												"detail",  "drift",    "turbulence", "rise" };

	if (!out)
		return env_error(error, node, "no output fog");
	memset(out, 0, sizeof *out);
	if (!owner)
		owner = "environment";
	char what[180];
	snprintf(what, sizeof what, "%s fog", owner);
	if (!node)
		return env_error(error, NULL, "%s: missing", what);
	if (AeronConfigNode_Type(node) == AERON_CONFIG_STRING) {
		if (strcmp(AeronConfigNode_String(node, ""), "none") == 0)
			return true;
		return env_error(error, node, "%s: must be a map or 'none'", what);
	}
	if (AeronConfigNode_Type(node) != AERON_CONFIG_MAP)
		return env_error(error, node, "%s: must be a map or 'none'", what);
	out->color_from_sky = true;
	out->intensity = AERON_ENV_FOG_DEFAULT_INTENSITY;
	out->start_m = AERON_ENV_FOG_DEFAULT_START;
	out->lights = AERON_ENV_FOG_DEFAULT_LIGHTS;
	out->sun_glow = AERON_ENV_FOG_DEFAULT_SUN_GLOW;
	if (!check_fields(node, what, fields, sizeof fields / sizeof fields[0], error) ||
		!read_number(node, what, "start", false, 0.0, AERON_ENV_FOG_MAX_START, &out->start_m, error) ||
		!read_number(node, what, "lights", false, 0.0, AERON_ENV_FOG_MAX_LIGHTS, &out->lights, error) ||
		!read_number(node, what, "visibility", true, AERON_ENV_FOG_MIN_VISIBILITY,
					 AERON_ENV_FOG_MAX_VISIBILITY, &out->visibility_m, error) ||
		!read_number(node, what, "sun_glow", false, 0.0, AERON_ENV_FOG_MAX_SUN_GLOW, &out->sun_glow, error))
		return false;
	const AeronConfigNode* color = AeronConfigNode_MapGet(node, "color");
	if (color && AeronConfigNode_Type(color) == AERON_CONFIG_STRING) {
		if (strcmp(AeronConfigNode_String(color, ""), "sky") != 0)
			return env_error(error, color, "%s: 'color' must be 'sky' or [r, g, b]", what);
	} else if (color) {
		const AeronConfigNode* color_node = NULL;
		if (!read_vec3(node, what, "color", out->color_linear, &color_node, error))
			return false;
		for (int i = 0; i < 3; ++i)
			if (out->color_linear[i] < 0.0f || out->color_linear[i] > 1.0f)
				return env_error(error, color_node,
								 "%s: 'color' values must be between 0 and 1; use 'intensity' to make the "
								 "fog brighter",
								 what);
		out->color_from_sky = false;
	}
	const AeronConfigNode* intensity = AeronConfigNode_MapGet(node, "intensity");
	if (intensity && out->color_from_sky)
		return env_error(error, intensity, "%s: 'intensity' needs a 'color' given as [r, g, b]", what);
	if (!read_number(node, what, "intensity", false, 0.0, AERON_ENV_MAX_RADIANCE, &out->intensity, error))
		return false;
	const AeronConfigNode* clouds = AeronConfigNode_MapGet(node, "clouds");
	if (clouds) {
		char cloud_what[200];
		snprintf(cloud_what, sizeof cloud_what, "%s clouds", what);
		AeronEnvironmentFogClouds* c = &out->clouds;
		c->opacity = AERON_ENV_FOG_DEFAULT_OPACITY;
		c->coverage = AERON_ENV_FOG_DEFAULT_COVERAGE;
		c->range_m = AERON_ENV_FOG_DEFAULT_CLOUD_RANGE;
		c->detail = AERON_ENV_FOG_DEFAULT_DETAIL;
		if (AeronConfigNode_Type(clouds) != AERON_CONFIG_MAP)
			return env_error(error, clouds, "%s: must be a map", cloud_what);
		if (!check_fields(clouds, cloud_what, cloud_fields, sizeof cloud_fields / sizeof cloud_fields[0],
						  error) ||
			!read_number(clouds, cloud_what, "size", true, AERON_ENV_FOG_MIN_CLOUD_SIZE,
						 AERON_ENV_FOG_MAX_CLOUD_SIZE, &c->size_m, error) ||
			!read_number(clouds, cloud_what, "opacity", false, 0.0, AERON_ENV_FOG_MAX_CLOUD_OPACITY,
						 &c->opacity, error) ||
			!read_number(clouds, cloud_what, "coverage", false, 0.0, 1.0, &c->coverage, error) ||
			!read_number(clouds, cloud_what, "range", false, AERON_ENV_FOG_MIN_CLOUD_RANGE,
						 AERON_ENV_FOG_MAX_CLOUD_RANGE, &c->range_m, error) ||
			!read_number(clouds, cloud_what, "detail", false, 0.0, 1.0, &c->detail, error))
			return false;
		const AeronConfigNode* drift_node = NULL;
		if (AeronConfigNode_MapGet(clouds, "drift")) {
			if (!read_vec3(clouds, cloud_what, "drift", c->drift_mps, &drift_node, error))
				return false;
			for (int i = 0; i < 3; ++i)
				if (fabsf(c->drift_mps[i]) > AERON_ENV_FOG_MAX_DRIFT)
					return env_error(error, drift_node, "%s: 'drift' values must be between %g and %g",
									 cloud_what, -(double)AERON_ENV_FOG_MAX_DRIFT,
									 (double)AERON_ENV_FOG_MAX_DRIFT);
		}
		c->turbulence_mps = AERON_ENV_FOG_DEFAULT_TURBULENCE;
		if (!read_number(clouds, cloud_what, "turbulence", false, 0.0, AERON_ENV_FOG_MAX_TURBULENCE,
						 &c->turbulence_mps, error))
			return false;
		c->rise_mps = c->turbulence_mps > 0.0f ? AERON_ENV_FOG_DEFAULT_RISE : 0.0f;
		if (!read_number(clouds, cloud_what, "rise", false, -AERON_ENV_FOG_MAX_RISE, AERON_ENV_FOG_MAX_RISE,
						 &c->rise_mps, error))
			return false;
		if (c->rise_mps != 0.0f && !(c->turbulence_mps > 0.0f))
			return env_error(error, AeronConfigNode_MapGet(clouds, "rise"),
							 "%s: 'rise' can't be used with 'turbulence: 0'", cloud_what);
		c->enabled = true;
	}
	if (!parse_fog_layer(node, what, out, error))
		return false;
	if (out->color_from_sky && !has_specular)
		return env_error(error, color ? color : node,
						 "%s: the sky's colour needs the environment's 'specular' cube; give 'color' as "
						 "[r, g, b]",
						 what);
	out->enabled = true;
	return true;
}

static bool parse_definition(const char* name, const AeronConfigNode* map, AeronEnvironmentDefinition* def,
							 AeronConfigError* error) {
	static const char* const fields[] = {
		"radiance",  "diffuse",      "diffuse_strength", "specular",           "specular_strength",
		"intensity", "ambient_fill", "rotation_degrees", "directional_lights", "overlay",
		"fog",
	};

	char what[160];
	snprintf(what, sizeof what, "environment '%s'", name);
	memset(def, 0, sizeof *def);
	snprintf(def->name, sizeof def->name, "%s", name);
	def->primary_light_index = -1;

	if (AeronConfigNode_Type(map) != AERON_CONFIG_MAP)
		return env_error(error, map, "%s must be a map", what);
	const AeronConfigNode* kind = AeronConfigNode_MapGet(map, "kind");
	if (kind)
		return env_error(error, kind, "%s: remove 'kind'. The other fields define what an environment does",
						 what);
	if (!check_fields(map, what, fields, sizeof fields / sizeof fields[0], error) ||
		!read_number(map, what, "intensity", true, 0.0, AERON_ENV_MAX_RADIANCE, &def->intensity, error) ||
		(AeronConfigNode_MapGet(map, "ambient_fill") &&
		 !read_ambient_fill(map, what, def->ambient_fill, error)) ||
		(AeronConfigNode_MapGet(map, "rotation_degrees") &&
		 !read_vec3(map, what, "rotation_degrees", def->rotation_degrees, NULL, error)))
		return false;
	for (int i = 0; i < 3; ++i)
		def->rotation_degrees[i] = AeronEnvironment_NormalizeDegrees(def->rotation_degrees[i]);

	/* A cube and its strength must be given together. Without a diffuse
	 * cube, the ambient fill is the only ambient light and the scene binds
	 * no reflections (AeronScene_SetPbrEnvironment). A sky must list its
	 * suns in `directional_lights`, with [] for none. */
	const bool has_radiance = AeronConfigNode_MapGet(map, "radiance") != NULL;
	const bool has_diffuse = AeronConfigNode_MapGet(map, "diffuse") != NULL;
	const bool has_specular = AeronConfigNode_MapGet(map, "specular") != NULL;
	if (has_diffuse != (AeronConfigNode_MapGet(map, "diffuse_strength") != NULL))
		return env_error(error, map, "%s: give both 'diffuse' and 'diffuse_strength', or neither", what);
	if (has_specular != (AeronConfigNode_MapGet(map, "specular_strength") != NULL))
		return env_error(error, map, "%s: give both 'specular' and 'specular_strength', or neither", what);
	if (has_specular && !has_diffuse)
		return env_error(error, map, "%s: 'specular' requires 'diffuse'", what);
	def->has_directional_lights = AeronConfigNode_MapGet(map, "directional_lights") != NULL;
	if (has_radiance && !def->has_directional_lights)
		return env_error(error, map,
						 "%s: 'radiance' requires 'directional_lights' ([] for a sky without suns)", what);
	if ((has_radiance &&
		 !read_path(map, what, "radiance", def->radiance_path, sizeof def->radiance_path, error)) ||
		(has_diffuse &&
		 (!read_path(map, what, "diffuse", def->diffuse_path, sizeof def->diffuse_path, error) ||
		  !read_number(map, what, "diffuse_strength", true, 0.0, AERON_ENV_MAX_CUBE_STRENGTH,
					   &def->diffuse_strength, error))) ||
		(has_specular &&
		 (!read_path(map, what, "specular", def->specular_path, sizeof def->specular_path, error) ||
		  !read_number(map, what, "specular_strength", true, 0.0, AERON_ENV_MAX_CUBE_STRENGTH,
					   &def->specular_strength, error))) ||
		(def->has_directional_lights && !parse_lights(map, def, error)) ||
		!parse_overlay(map, what, def, error) ||
		(AeronConfigNode_MapGet(map, "fog") &&
		 !AeronEnvironment_ParseFog(AeronConfigNode_MapGet(map, "fog"), what, has_specular, &def->fog,
									error)))
		return false;
	for (uint32_t i = 0; has_radiance && i < def->light_count; ++i)
		if (def->lights[i].visual == AERON_ENV_SUN_NONE)
			return env_error(error, AeronConfigNode_MapGet(map, "directional_lights"),
							 "%s light '%s': 'visual' is required with 'radiance'", what,
							 def->lights[i].name);
	return true;
}

bool AeronEnvironment_ParseDefinitions(const AeronConfigNode* environments,
									   AeronEnvironmentDefinitionSet** out_set, AeronConfigError* error) {
	if (!out_set)
		return env_error(error, NULL, "no output set");
	*out_set = NULL;
	AeronEnvironmentDefinitionSet* set = calloc(1, sizeof *set);
	if (!set)
		return env_error(error, environments, "out of memory");
	if (!AeronEnvironment_AddDefinitions(environments, set, error)) {
		AeronEnvironmentDefinitionSet_Destroy(set);
		return false;
	}
	*out_set = set;
	return true;
}

bool AeronEnvironment_AddDefinitions(const AeronConfigNode* environments, AeronEnvironmentDefinitionSet* set,
									 AeronConfigError* error) {
	if (!set)
		return env_error(error, NULL, "no set");
	if (!environments)
		return env_error(error, NULL, "missing 'environments' map");
	if (AeronConfigNode_Type(environments) != AERON_CONFIG_MAP)
		return env_error(error, environments, "'environments' must be a map");
	const size_t count = AeronConfigNode_MapCount(environments);
	if (set->count + count > AERON_ENV_MAX_DEFINITIONS)
		return env_error(error, environments, "at most %d environments are allowed",
						 AERON_ENV_MAX_DEFINITIONS);
	if (count == 0)
		return true;
	AeronEnvironmentDefinition* definitions =
		realloc(set->definitions, (set->count + count) * sizeof *set->definitions);
	if (!definitions)
		return env_error(error, environments, "out of memory");
	set->definitions = definitions;

	const uint32_t first = set->count;
	for (size_t i = 0; i < count; ++i) {
		const char* name = AeronConfigNode_MapKeyAt(environments, i);
		const AeronConfigNode* node = AeronConfigNode_MapValueAt(environments, i);
		AeronEnvironmentDefinition* definition = &set->definitions[set->count];
		memset(definition, 0, sizeof *definition);
		bool ok = true;
		if (!AeronEnvironment_IsValidName(name)) {
			ok = env_error(
				error, node,
				"environment name '%s' must be 1 to 63 characters of lower-case letters, digits, '.' and '_'",
				name ? name : "");
		} else if (AeronEnvironmentDefinitionSet_Find(set, name)) {
			ok = env_error(error, node, "duplicate environment name '%s'", name);
		} else {
			ok = parse_definition(name, node, definition, error);
		}
		if (!ok) {
			set->count = first;
			return false;
		}
		set->count++;
	}
	return true;
}

void AeronEnvironmentDefinitionSet_Destroy(AeronEnvironmentDefinitionSet* set) {
	if (!set)
		return;
	free(set->definitions);
	free(set);
}

uint32_t AeronEnvironmentDefinitionSet_Count(const AeronEnvironmentDefinitionSet* set) {
	return set ? set->count : 0;
}

const AeronEnvironmentDefinition* AeronEnvironmentDefinitionSet_Get(const AeronEnvironmentDefinitionSet* set,
																	uint32_t index) {
	return set && index < set->count ? &set->definitions[index] : NULL;
}

const AeronEnvironmentDefinition* AeronEnvironmentDefinitionSet_Find(const AeronEnvironmentDefinitionSet* set,
																	 const char* name) {
	if (!set || !name)
		return NULL;
	for (uint32_t i = 0; i < set->count; ++i)
		if (strcmp(set->definitions[i].name, name) == 0)
			return &set->definitions[i];
	return NULL;
}

/* ---- YAML output ------------------------------------------------------ */

typedef struct YamlOut {
	char* out;
	size_t size;
	size_t length;
} YamlOut;

static void yaml_printf(YamlOut* y, const char* format, ...) {
	va_list args;
	va_start(args, format);
	const size_t remaining = y->length < y->size ? y->size - y->length : 0;
	const int written = vsnprintf(remaining ? y->out + y->length : NULL, remaining, format, args);
	va_end(args);
	if (written > 0)
		y->length += (size_t)written;
}

static void yaml_string(YamlOut* y, const char* text) {
	yaml_printf(y, "\"");
	for (const char* p = text; *p; ++p)
		yaml_printf(y, (*p == '"' || *p == '\\') ? "\\%c" : "%c", *p);
	yaml_printf(y, "\"");
}

static void yaml_vec3(YamlOut* y, const float v[3]) {
	yaml_printf(y, "[%.9g, %.9g, %.9g]", (double)v[0], (double)v[1], (double)v[2]);
}

size_t AeronEnvironment_FormatDefinitionYaml(const AeronEnvironmentDefinition* d, char* out, size_t size) {
	YamlOut y = { out, out ? size : 0, 0 };
	if (out && size)
		out[0] = '\0';
	if (!d)
		return 0;
	yaml_printf(&y, "environments:\n  %s:\n    intensity: %.9g\n", d->name, (double)d->intensity);
	if (d->radiance_path[0]) {
		yaml_printf(&y, "    radiance: ");
		yaml_string(&y, d->radiance_path);
		yaml_printf(&y, "\n");
	}
	if (d->diffuse_path[0]) {
		yaml_printf(&y, "    diffuse: ");
		yaml_string(&y, d->diffuse_path);
		yaml_printf(&y, "\n");
	}
	if (d->specular_path[0]) {
		yaml_printf(&y, "    specular: ");
		yaml_string(&y, d->specular_path);
		yaml_printf(&y, "\n");
	}
	if (d->diffuse_path[0])
		yaml_printf(&y, "    diffuse_strength: %.9g\n", (double)d->diffuse_strength);
	if (d->specular_path[0])
		yaml_printf(&y, "    specular_strength: %.9g\n", (double)d->specular_strength);
	yaml_printf(&y, "    ambient_fill: ");
	yaml_vec3(&y, d->ambient_fill);
	yaml_printf(&y, "\n    rotation_degrees: ");
	yaml_vec3(&y, d->rotation_degrees);
	yaml_printf(&y, "\n");
	if (d->overlay_path[0]) {
		yaml_printf(&y, "    overlay:\n      cube: ");
		yaml_string(&y, d->overlay_path);
		yaml_printf(&y, "\n      rotation_degrees: ");
		yaml_vec3(&y, d->overlay_rotation_degrees);
		yaml_printf(&y, "\n");
	}
	if (d->fog.enabled) {
		yaml_printf(&y, "    fog:\n      visibility: %.9g\n", (double)d->fog.visibility_m);
		yaml_printf(&y, "      color: ");
		if (d->fog.color_from_sky) {
			yaml_printf(&y, "sky");
		} else {
			yaml_vec3(&y, d->fog.color_linear);
			yaml_printf(&y, "\n      intensity: %.9g", (double)d->fog.intensity);
		}
		yaml_printf(&y, "\n      sun_glow: %.9g\n", (double)d->fog.sun_glow);
		if (d->fog.start_m != AERON_ENV_FOG_DEFAULT_START)
			yaml_printf(&y, "      start: %.9g\n", (double)d->fog.start_m);
		if (d->fog.lights != AERON_ENV_FOG_DEFAULT_LIGHTS)
			yaml_printf(&y, "      lights: %.9g\n", (double)d->fog.lights);
		const AeronEnvironmentFogClouds* clouds = &d->fog.clouds;
		if (clouds->enabled) {
			yaml_printf(&y,
						"      clouds:\n        size: %.9g\n        opacity: %.9g\n        coverage: %.9g\n"
						"        range: %.9g\n        detail: %.9g\n",
						(double)clouds->size_m, (double)clouds->opacity, (double)clouds->coverage,
						(double)clouds->range_m, (double)clouds->detail);
			if (clouds->drift_mps[0] != 0.0f || clouds->drift_mps[1] != 0.0f ||
				clouds->drift_mps[2] != 0.0f) {
				yaml_printf(&y, "        drift: ");
				yaml_vec3(&y, clouds->drift_mps);
				yaml_printf(&y, "\n");
			}
			yaml_printf(&y, "        turbulence: %.9g\n", (double)clouds->turbulence_mps);
			if (clouds->turbulence_mps > 0.0f)
				yaml_printf(&y, "        rise: %.9g\n", (double)clouds->rise_mps);
		}
		const AeronEnvironmentFogLayer* layer = &d->fog.layer;
		if (layer->side != AERON_ENV_FOG_LAYER_NONE) {
			yaml_printf(&y, "      %s:\n        altitude: %.15g\n        fade: %.9g\n        visibility: ",
						layer->side == AERON_ENV_FOG_LAYER_ABOVE ? "above" : "below", layer->altitude_m,
						(double)layer->fade_m);
			if (layer->visibility_m > 0.0f)
				yaml_printf(&y, "%.9g\n", (double)layer->visibility_m);
			else
				yaml_printf(&y, "none\n");
			if (clouds->enabled)
				yaml_printf(&y, "        clouds:\n          coverage: %.9g\n          opacity: %.9g\n",
							(double)layer->clouds_coverage, (double)layer->clouds_opacity);
			if (layer->up[0] != 0.0f || layer->up[1] != 0.0f || layer->up[2] != 1.0f) {
				yaml_printf(&y, "      up: ");
				yaml_vec3(&y, layer->up);
				yaml_printf(&y, "\n");
			}
		}
	}
	if (!d->has_directional_lights)
		return y.length;
	if (d->light_count == 0) {
		yaml_printf(&y, "    directional_lights: []\n");
		return y.length;
	}
	yaml_printf(&y, "    directional_lights:\n");
	for (uint32_t i = 0; i < d->light_count; ++i) {
		const AeronEnvironmentLightDefinition* l = &d->lights[i];
		yaml_printf(&y, "      - name: %s\n        direction_cube: ", l->name);
		yaml_vec3(&y, l->direction_cube);
		yaml_printf(&y, "\n        color_linear: ");
		yaml_vec3(&y, l->color_linear);
		yaml_printf(&y,
					"\n        intensity: %.9g\n        primary: %s\n        casts_shadows: %s\n"
					"        angular_radius_degrees: %.9g\n        lens_flare: %s\n",
					(double)l->intensity, l->primary ? "true" : "false", l->casts_shadows ? "true" : "false",
					(double)l->angular_radius_degrees, l->lens_flare ? "true" : "false");
		if (l->visual == AERON_ENV_SUN_DISC) {
			yaml_printf(&y,
						"        visual:\n          kind: disc\n          radiance_scale: %.9g\n          "
						"glow_radius_degrees: %.9g\n"
						"          glow_strength: %.9g\n",
						(double)l->radiance_scale, (double)l->glow_radius_degrees, (double)l->glow_strength);
		} else if (l->visual == AERON_ENV_SUN_SPRITE) {
			yaml_printf(&y, "        visual:\n          kind: sprite\n          sprite: ");
			yaml_string(&y, l->sprite_path);
			yaml_printf(&y, "\n          angular_size_degrees: %.9g\n          sprite_strength: %.9g\n",
						(double)l->angular_size_degrees, (double)l->sprite_strength);
		} else if (l->visual == AERON_ENV_SUN_PAINTED) {
			yaml_printf(&y, "        visual: none\n");
		}
	}
	return y.length;
}
