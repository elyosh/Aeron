#include "capture.h"

#include "aeron/scene/environment.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int number(const AeronConfigFile* yaml, const char* key, double min, double max, double* out) {
	const AeronConfigNode* node = AeronConfigFile_GetNode(yaml, key);
	AeronConfigNodeType type = AeronConfigNode_Type(node);
	double value = AeronConfigNode_Float(node, NAN);
	if ((type != AERON_CONFIG_INT && type != AERON_CONFIG_FLOAT) || !isfinite(value) || value < min ||
		value > max) {
		fprintf(stderr, "Invalid or missing '%s' (expected %g..%g)\n", key, min, max);
		return 0;
	}
	*out = value;
	return 1;
}

static int integer(const AeronConfigFile* yaml, const char* key, int min, int max, int* out) {
	double value;
	if (!number(yaml, key, min, max, &value))
		return 0;
	if (value != floor(value)) {
		fprintf(stderr, "'%s' must be an integer\n", key);
		return 0;
	}
	*out = (int)value;
	return 1;
}

static int copy_path(char* out, size_t capacity, const char* value) {
	if (!value || !value[0] || strlen(value) >= capacity)
		return 0;
	for (const unsigned char* p = (const unsigned char*)value; *p; ++p)
		if (*p < 32 || *p == 127)
			return 0;
	memcpy(out, value, strlen(value) + 1);
	return 1;
}

static int load_models(const AeronConfigFile* yaml, CaptureConfig* config) {
	const AeronConfigNode* root = AeronConfigFile_GetNode(yaml, "asset_root");
	const char* asset_root = root ? AeronConfigNode_String(root, NULL) : ".";
	if (!copy_path(config->asset_root, sizeof config->asset_root, asset_root)) {
		fprintf(stderr, "Invalid asset_root\n");
		return 0;
	}
	config->model_count = 0;
	const AeronConfigNode* effect_dir = AeronConfigFile_GetNode(yaml, "effect_dir");
	config->effect_dir[0] = '\0';
	if (effect_dir &&
		!copy_path(config->effect_dir, sizeof config->effect_dir, AeronConfigNode_String(effect_dir, NULL))) {
		fprintf(stderr, "Invalid effect_dir\n");
		return 0;
	}
	config->animation_time = 0;
	if (AeronConfigFile_GetNode(yaml, "time") && !number(yaml, "time", 0, 1e6, &config->animation_time))
		return 0;
	config->anim_enabled = 0;
	memset(&config->anim, 0, sizeof config->anim);
	const AeronConfigNode* anim = AeronConfigFile_GetNode(yaml, "anim");
	if (anim) {
		static const char* const anim_keys[] = { "state_mask", "seed",         "damage_stage",
												 "energy",     "energy_start", "onset" };
		for (size_t i = 0; i < AeronConfigNode_MapCount(anim); ++i) {
			size_t k = 0;
			while (k < 6 && strcmp(AeronConfigNode_MapKeyAt(anim, i), anim_keys[k]) != 0)
				k++;
			if (k == 6) {
				fprintf(stderr, "Unknown anim setting: %s\n", AeronConfigNode_MapKeyAt(anim, i));
				return 0;
			}
		}
		const int64_t stage = AeronConfigNode_Int(AeronConfigNode_MapGet(anim, "damage_stage"), 0);
		const int64_t energy = AeronConfigNode_Int(AeronConfigNode_MapGet(anim, "energy"), 0);
		const AeronConfigNode* onset = AeronConfigNode_MapGet(anim, "onset");
		if (stage < 0 || stage > 3 || energy < 0 || energy > 3 || AeronConfigNode_SequenceCount(onset) > 32) {
			fprintf(stderr, "anim: damage_stage and energy are 0-3, onset at most 32 values\n");
			return 0;
		}
		config->anim_enabled = 1;
		config->anim.state_mask =
			(uint32_t)AeronConfigNode_Int(AeronConfigNode_MapGet(anim, "state_mask"), 0);
		config->anim.seed = (uint32_t)AeronConfigNode_Int(AeronConfigNode_MapGet(anim, "seed"), 0);
		config->anim.damage_stage = (uint32_t)stage;
		config->anim.energy = (uint32_t)energy;
		config->anim.energy_start =
			(float)AeronConfigNode_Float(AeronConfigNode_MapGet(anim, "energy_start"), 0);
		for (size_t i = 0; i < AeronConfigNode_SequenceCount(onset); ++i)
			config->anim.onset[i] = (float)AeronConfigNode_Float(AeronConfigNode_SequenceGet(onset, i), 0);
	}
	config->blast_image[0] = '\0';
	const AeronConfigNode* blast = AeronConfigFile_GetNode(yaml, "blast_mark");
	const AeronConfigNode* blast_center = AeronConfigNode_MapGet(blast, "center");
	double blast_size = 0;
	const char* blast_image = AeronConfigNode_String(AeronConfigNode_MapGet(blast, "image"), NULL);
	if (blast) {
		blast_size = AeronConfigNode_Float(AeronConfigNode_MapGet(blast, "size"), 0);
		if (!effect_dir || !blast_image || strlen(blast_image) >= sizeof config->blast_image ||
			AeronConfigNode_SequenceCount(blast_center) != 3 || !(blast_size > 0)) {
			fprintf(stderr, "blast_mark needs effect_dir, image, center: [x, y, z] and size > 0\n");
			return 0;
		}
		snprintf(config->blast_image, sizeof config->blast_image, "%s", blast_image);
		for (int k = 0; k < 3; ++k)
			config->blast_center[k] =
				(float)AeronConfigNode_Float(AeronConfigNode_SequenceGet(blast_center, (size_t)k), 0);
		config->blast_size = (float)blast_size;
	}
	const AeronConfigNode* models = AeronConfigFile_GetNode(yaml, "models");
	if (!models)
		return 1;
	size_t count = AeronConfigNode_SequenceCount(models);
	if (AeronConfigNode_Type(models) != AERON_CONFIG_SEQUENCE || count == 0 || count > CAPTURE_MAX_MODELS) {
		fprintf(stderr, "models must list 1-%d OPT or cooked GLB paths relative to asset_root\n",
				CAPTURE_MAX_MODELS);
		return 0;
	}
	for (size_t i = 0; i < count; ++i) {
		const char* value = AeronConfigNode_String(AeronConfigNode_SequenceGet(models, i), NULL);
		if (!copy_path(config->models[i], sizeof config->models[i], value)) {
			fprintf(stderr, "Invalid model path at index %zu\n", i);
			return 0;
		}
		for (size_t j = 0; j < i; ++j) {
			if (strcmp(config->models[i], config->models[j]) == 0) {
				fprintf(stderr, "Duplicate model path: %s\n", value);
				return 0;
			}
		}
	}
	config->model_count = (int)count;
	return 1;
}

static int load_effects(const AeronConfigFile* yaml, CaptureConfig* config) {
	double emission = 1;
	if (AeronConfigFile_GetNode(yaml, "emissive_scale") && !number(yaml, "emissive_scale", 0, 64, &emission))
		return 0;
	config->emissive_scale = (float)emission;
	double ev100 = AERON_SCENE_UNIT_EXPOSURE_EV100;
	if (AeronConfigFile_GetNode(yaml, "exposure_ev100") && !number(yaml, "exposure_ev100", -6, 24, &ev100))
		return 0;
	config->exposure_ev100 = (float)ev100;

	const AeronConfigNode* fixture_node = AeronConfigFile_GetNode(yaml, "fixture");
	const char* fixture = fixture_node ? AeronConfigNode_String(fixture_node, NULL) : "shapes";
	if (!fixture || (strcmp(fixture, "shapes") && strcmp(fixture, "bloom_chart"))) {
		fprintf(stderr, "fixture must be shapes or bloom_chart\n");
		return 0;
	}
	config->bloom_chart = !strcmp(fixture, "bloom_chart");
	config->msaa_samples = 2;
	if (AeronConfigFile_GetNode(yaml, "msaa_samples") &&
		!integer(yaml, "msaa_samples", 1, 8, &config->msaa_samples))
		return 0;
	if (config->msaa_samples != 1 && config->msaa_samples != 2 && config->msaa_samples != 4 &&
		config->msaa_samples != 8) {
		fprintf(stderr, "msaa_samples must be 1, 2, 4 or 8\n");
		return 0;
	}
	config->views = 1;
	if (AeronConfigFile_GetNode(yaml, "views") && !integer(yaml, "views", 1, 3, &config->views))
		return 0;
	const AeronConfigNode* cull_node = AeronConfigFile_GetNode(yaml, "cull");
	const char* cull = cull_node ? AeronConfigNode_String(cull_node, NULL) : "none";
	if (!cull || (strcmp(cull, "none") && strcmp(cull, "front") && strcmp(cull, "back"))) {
		fprintf(stderr, "cull must be none, front or back\n");
		return 0;
	}
	config->cull_mode = !strcmp(cull, "back")    ? AERON_CULL_BACK
						: !strcmp(cull, "front") ? AERON_CULL_FRONT
												 : AERON_CULL_NONE;
	const AeronConfigNode* fill_node = AeronConfigFile_GetNode(yaml, "backface_fill");
	if (fill_node && AeronConfigNode_Type(fill_node) != AERON_CONFIG_BOOL) {
		fprintf(stderr, "backface_fill must be true or false\n");
		return 0;
	}
	config->backface_fill = fill_node ? AeronConfigNode_Bool(fill_node, 1) : 1;

	const AeronConfigNode* screen = AeronConfigFile_GetNode(yaml, "screen_test");
	config->screen_display_strength = 1.0f;
	if (screen) {
		const AeronConfigNode* eye = AeronConfigNode_MapGet(screen, "eye");
		if (AeronConfigNode_Type(screen) != AERON_CONFIG_MAP || AeronConfigNode_SequenceCount(eye) != 3 ||
			!config->model_count) {
			fprintf(stderr, "screen_test needs models and eye: [x, y, z]\n");
			return 0;
		}
		const AeronConfigNode* display = AeronConfigNode_MapGet(screen, "display_strength");
		if (display) {
			const double strength = AeronConfigNode_Float(display, NAN);
			if (!(strength >= 0.0 && isfinite(strength))) {
				fprintf(stderr, "screen_test.display_strength must be 0 or more\n");
				return 0;
			}
			config->screen_display_strength = (float)strength;
		}
		for (int k = 0; k < 3; ++k)
			config->screen_eye[k] =
				(float)AeronConfigNode_Float(AeronConfigNode_SequenceGet(eye, (size_t)k), 0);
		config->screen_yaw = (float)AeronConfigNode_Float(AeronConfigNode_MapGet(screen, "yaw_degrees"), 0);
		config->screen_pitch =
			(float)AeronConfigNode_Float(AeronConfigNode_MapGet(screen, "pitch_degrees"), 0);
		config->screen_test = 1;
	}

	const AeronConfigNode* tonemap_node = AeronConfigFile_GetNode(yaml, "tonemap");
	const char* tonemap = tonemap_node ? AeronConfigNode_String(tonemap_node, NULL) : "agx";
	if (!tonemap || (strcmp(tonemap, "agx") && strcmp(tonemap, "aces"))) {
		fprintf(stderr, "tonemap must be agx or aces\n");
		return 0;
	}
	config->tonemap =
		!strcmp(tonemap, "aces") ? AERON_SCENE_TONEMAP_ACES : AERON_SCENE_TONEMAP_AGX_PARAMETRIC;
	const AeronConfigNode* highlight = AeronConfigFile_GetNode(yaml, "agx_highlight");
	if (highlight) {
		if (AeronConfigNode_Type(highlight) != AERON_CONFIG_MAP) {
			fprintf(stderr, "agx_highlight must be a mapping\n");
			return 0;
		}
		for (size_t i = 0; i < AeronConfigNode_MapCount(highlight); ++i) {
			const char* key = AeronConfigNode_MapKeyAt(highlight, i);
			if (strcmp(key, "saturation") && strcmp(key, "ev_start") && strcmp(key, "ev_end") &&
				strcmp(key, "hue")) {
				fprintf(stderr, "Unknown agx_highlight setting: %s\n", key);
				return 0;
			}
		}
		double saturation, start, end, hue = 0.0;
		if ((AeronConfigNode_MapGet(highlight, "hue") && !number(yaml, "agx_highlight.hue", 0, 1, &hue)) ||
			!number(yaml, "agx_highlight.saturation", 0, 3, &saturation) ||
			!number(yaml, "agx_highlight.ev_start", -16, 16, &start) ||
			!number(yaml, "agx_highlight.ev_end", -16, 16, &end))
			return 0;
		if (!(end > start + 0.1)) {
			fprintf(stderr, "agx_highlight.ev_end must be above ev_start\n");
			return 0;
		}
		config->agx_highlight = 1;
		config->agx_highlight_saturation = (float)saturation;
		config->agx_highlight_ev_start = (float)start;
		config->agx_highlight_ev_end = (float)end;
		config->agx_highlight_hue = (float)hue;
	}
	config->bloom_kernel = AERON_SCENE_BLOOM_KERNEL_4_TAP;
	config->bloom_intensity = .2f;
	const AeronConfigNode* bloom = AeronConfigFile_GetNode(yaml, "bloom");
	if (bloom) {
		if (AeronConfigNode_Type(bloom) != AERON_CONFIG_MAP) {
			fprintf(stderr, "bloom must be a mapping\n");
			return 0;
		}
		for (size_t i = 0; i < AeronConfigNode_MapCount(bloom); ++i) {
			const char* key = AeronConfigNode_MapKeyAt(bloom, i);
			if (strcmp(key, "intensity") && strcmp(key, "kernel")) {
				fprintf(stderr, "Unknown bloom setting: %s\n", key);
				return 0;
			}
		}
		double intensity;
		int kernel;
		if (!number(yaml, "bloom.intensity", 0, 1, &intensity) ||
			!integer(yaml, "bloom.kernel", 1, 4, &kernel))
			return 0;
		if (kernel != 1 && kernel != 4) {
			fprintf(stderr, "bloom.kernel must be 1 or 4\n");
			return 0;
		}
		config->bloom_enabled = 1;
		config->bloom_intensity = (float)intensity;
		config->bloom_kernel = kernel == 1 ? AERON_SCENE_BLOOM_KERNEL_1_TAP : AERON_SCENE_BLOOM_KERNEL_4_TAP;
	}
	if (config->bloom_chart &&
		(config->model_count || config->quality || config->pan_speed || config->reference_samples ||
		 config->msaa_samples != 1 || config->emissive_scale != 1)) {
		fprintf(stderr, "bloom_chart requires no models, quality/pan/reference_samples 0, msaa_samples 1 and "
						"emissive_scale 1\n");
		return 0;
	}
	return 1;
}

/* A list of `count` finite numbers. */
static int floats(const AeronConfigNode* node, float* out, size_t count) {
	if (AeronConfigNode_Type(node) != AERON_CONFIG_SEQUENCE || AeronConfigNode_SequenceCount(node) != count)
		return 0;
	for (size_t k = 0; k < count; ++k) {
		const AeronConfigNode* item = AeronConfigNode_SequenceGet(node, k);
		const double v = AeronConfigNode_Float(item, NAN);
		if ((AeronConfigNode_Type(item) != AERON_CONFIG_INT &&
			 AeronConfigNode_Type(item) != AERON_CONFIG_FLOAT) ||
			!isfinite(v))
			return 0;
		out[k] = (float)v;
	}
	return 1;
}

static int vec3(const AeronConfigNode* node, float out[3]) { return floats(node, out, 3); }

/* Reads a finite number. */
static int scalar(const AeronConfigNode* node, float* out) {
	const double v = AeronConfigNode_Float(node, NAN);
	if ((AeronConfigNode_Type(node) != AERON_CONFIG_INT &&
		 AeronConfigNode_Type(node) != AERON_CONFIG_FLOAT) ||
		!isfinite(v))
		return 0;
	*out = (float)v;
	return 1;
}

static int only_keys(const AeronConfigNode* map, const char* what, const char* const* keys, size_t count) {
	if (AeronConfigNode_Type(map) != AERON_CONFIG_MAP) {
		fprintf(stderr, "%s must be a mapping\n", what);
		return 0;
	}
	for (size_t i = 0; i < AeronConfigNode_MapCount(map); ++i) {
		const char* key = AeronConfigNode_MapKeyAt(map, i);
		size_t k;
		for (k = 0; k < count && strcmp(key, keys[k]); ++k) {
		}
		if (k == count) {
			fprintf(stderr, "Unknown %s setting: %s\n", what, key);
			return 0;
		}
	}
	return 1;
}

static int game_bool(const AeronConfigNode* map, const char* key, int fallback, int* out) {
	const AeronConfigNode* node = AeronConfigNode_MapGet(map, key);
	if (node && AeronConfigNode_Type(node) != AERON_CONFIG_BOOL) {
		fprintf(stderr, "game_scene.%s must be true or false\n", key);
		return 0;
	}
	*out = node ? AeronConfigNode_Bool(node, fallback) : fallback;
	return 1;
}

static int load_game_instances(const AeronConfigNode* list, CaptureConfig* config) {
	CaptureGameScene* game = &config->game;
	const size_t count = AeronConfigNode_SequenceCount(list);
	if (AeronConfigNode_Type(list) != AERON_CONFIG_SEQUENCE || count == 0 || count > CAPTURE_MAX_INSTANCES) {
		fprintf(stderr, "game_scene.instances must list 1-%d instances\n", CAPTURE_MAX_INSTANCES);
		return 0;
	}
	static const char* const keys[] = {
		"model",  "role",     "position",       "rotation_degrees",    "markings",
		"probes", "velocity", "emissive_light", "emissive_light_dark", "profile"
	};
	for (size_t i = 0; i < count; ++i) {
		const AeronConfigNode* item = AeronConfigNode_SequenceGet(list, i);
		CaptureInstance* out = &game->instances[i];
		if (!only_keys(item, "game_scene.instances item", keys, sizeof keys / sizeof keys[0]))
			return 0;
		const char* model = AeronConfigNode_String(AeronConfigNode_MapGet(item, "model"), NULL);
		out->model = -1;
		for (int m = 0; model && m < config->model_count; ++m)
			if (!strcmp(model, config->models[m]))
				out->model = m;
		if (out->model < 0) {
			fprintf(stderr, "game_scene.instances[%zu].model must be one of models\n", i);
			return 0;
		}
		const AeronConfigNode* role_node = AeronConfigNode_MapGet(item, "role");
		const char* role = role_node ? AeronConfigNode_String(role_node, NULL) : "ship";
		if (!role || (strcmp(role, "ship") && strcmp(role, "hangar") && strcmp(role, "cockpit") &&
					  strcmp(role, "exterior"))) {
			fprintf(stderr, "game_scene.instances[%zu].role must be ship, hangar, cockpit or exterior\n", i);
			return 0;
		}
		out->role = !strcmp(role, "cockpit")    ? CAPTURE_ROLE_COCKPIT
					: !strcmp(role, "exterior") ? CAPTURE_ROLE_EXTERIOR
					: !strcmp(role, "hangar")   ? CAPTURE_ROLE_HANGAR
												: CAPTURE_ROLE_SHIP;
		if ((out->role == CAPTURE_ROLE_COCKPIT || out->role == CAPTURE_ROLE_EXTERIOR) &&
			!config->screen_test) {
			fprintf(stderr, "game_scene cockpit and exterior instances need screen_test's eye\n");
			return 0;
		}
		const AeronConfigNode* markings = AeronConfigNode_MapGet(item, "markings");
		out->markings = markings ? (int)AeronConfigNode_Int(markings, -1) : -1;
		if (markings && (AeronConfigNode_Type(markings) != AERON_CONFIG_INT || out->markings < 0 ||
						 out->markings > CAPTURE_MAX_MARKINGS)) {
			fprintf(stderr, "game_scene.instances[%zu].markings must be 0..%d\n", i, CAPTURE_MAX_MARKINGS);
			return 0;
		}
		const AeronConfigNode* probes = AeronConfigNode_MapGet(item, "probes");
		const char* folder = AeronConfigNode_String(probes, "");
		if (probes && (AeronConfigNode_Type(probes) != AERON_CONFIG_STRING || !folder[0] ||
					   strlen(folder) >= sizeof out->probes)) {
			fprintf(stderr, "game_scene.instances[%zu].probes must be a probes bake folder\n", i);
			return 0;
		}
		snprintf(out->probes, sizeof out->probes, "%s", folder);
		const AeronConfigNode* emissive_light = AeronConfigNode_MapGet(item, "emissive_light");
		if (emissive_light && AeronConfigNode_Type(emissive_light) != AERON_CONFIG_BOOL) {
			fprintf(stderr, "game_scene.instances[%zu].emissive_light must be true or false\n", i);
			return 0;
		}
		out->emissive_light = out->role == CAPTURE_ROLE_COCKPIT || AeronConfigNode_Bool(emissive_light, 0);
		const AeronConfigNode* dark = AeronConfigNode_MapGet(item, "emissive_light_dark");
		if (dark && AeronConfigNode_Type(dark) != AERON_CONFIG_BOOL) {
			fprintf(stderr, "game_scene.instances[%zu].emissive_light_dark must be true or false\n", i);
			return 0;
		}
		out->emissive_light_dark = AeronConfigNode_Bool(dark, 0);
		const AeronConfigNode* profile = AeronConfigNode_MapGet(item, "profile");
		const char* profile_name = AeronConfigNode_String(profile, "");
		if (profile && (AeronConfigNode_Type(profile) != AERON_CONFIG_STRING || !profile_name[0] ||
						strlen(profile_name) >= sizeof out->profile)) {
			fprintf(stderr, "game_scene.instances[%zu].profile must be a profile's name\n", i);
			return 0;
		}
		snprintf(out->profile, sizeof out->profile, "%s", profile_name);
		const AeronConfigNode* position = AeronConfigNode_MapGet(item, "position");
		const AeronConfigNode* rotation = AeronConfigNode_MapGet(item, "rotation_degrees");
		const AeronConfigNode* velocity = AeronConfigNode_MapGet(item, "velocity");
		if (((out->role == CAPTURE_ROLE_SHIP || out->role == CAPTURE_ROLE_HANGAR) &&
			 !vec3(position, out->position)) ||
			(rotation && !vec3(rotation, out->rotation)) || (velocity && !vec3(velocity, out->velocity))) {
			fprintf(stderr,
					"game_scene.instances[%zu]: a ship or hangar needs position: [x, y, z]; "
					"rotation_degrees is [yaw, pitch, roll]; velocity is [x, y, z]\n",
					i);
			return 0;
		}
	}
	game->instance_count = (int)count;
	return 1;
}

static int load_game_lights(const AeronConfigNode* list, CaptureGameScene* game) {
	const size_t count = AeronConfigNode_SequenceCount(list);
	if (AeronConfigNode_Type(list) != AERON_CONFIG_SEQUENCE || count > CAPTURE_MAX_LIGHTS) {
		fprintf(stderr, "game_scene.point_lights must list at most %d lights\n", CAPTURE_MAX_LIGHTS);
		return 0;
	}
	static const char* const keys[] = { "position", "intensity", "half_axis", "direction", "cone" };
	for (size_t i = 0; i < count; ++i) {
		const AeronConfigNode* item = AeronConfigNode_SequenceGet(list, i);
		CaptureLight* out = &game->lights[i];
		if (!only_keys(item, "game_scene.point_lights item", keys, sizeof keys / sizeof keys[0]) ||
			!vec3(AeronConfigNode_MapGet(item, "position"), out->position) ||
			!vec3(AeronConfigNode_MapGet(item, "intensity"), out->intensity) ||
			!(fmaxf(out->intensity[0], fmaxf(out->intensity[1], out->intensity[2])) > 0) ||
			fminf(out->intensity[0], fminf(out->intensity[1], out->intensity[2])) < 0) {
			fprintf(stderr, "game_scene.point_lights[%zu] needs position and a positive intensity\n", i);
			return 0;
		}
		const AeronConfigNode* half_axis = AeronConfigNode_MapGet(item, "half_axis");
		if (half_axis && !vec3(half_axis, out->half_axis)) {
			fprintf(stderr, "game_scene.point_lights[%zu].half_axis must be [x, y, z]\n", i);
			return 0;
		}
		const AeronConfigNode* direction = AeronConfigNode_MapGet(item, "direction");
		if (direction && !vec3(direction, out->direction)) {
			fprintf(stderr, "game_scene.point_lights[%zu].direction must be [x, y, z]\n", i);
			return 0;
		}
		const AeronConfigNode* cone = AeronConfigNode_MapGet(item, "cone");
		if (cone && (!floats(cone, out->cone_degrees, 2) || !direction || half_axis ||
					 !(out->cone_degrees[0] >= 0 && out->cone_degrees[0] < out->cone_degrees[1] &&
					   out->cone_degrees[1] <= 90))) {
			fprintf(
				stderr,
				"game_scene.point_lights[%zu].cone must be [inner, outer] degrees, 0 <= inner < outer <= 90, "
				"with a direction and no half_axis\n",
				i);
			return 0;
		}
	}
	game->light_count = (int)count;
	return 1;
}

/* A number from 0 to 1 for copy `copy` of an explosion, drawn from `seed` and `key`. */
static float copy_random(float seed, int copy, int key) {
	uint32_t hash =
		(uint32_t)(int32_t)seed * 0x9e3779b1u ^ (uint32_t)copy * 0x85ebca77u ^ (uint32_t)key * 0xc2b2ae3du;
	hash ^= hash >> 16;
	hash *= 0x7feb352du;
	hash ^= hash >> 15;
	hash *= 0x846ca68bu;
	hash ^= hash >> 16;
	return (float)(hash >> 8) / 16777216.0f;
}

/* Item `item`'s `copies: {count, spread, time_spread, seed}`: explosion `*made` becomes `count` copies of
 * itself. Each copy moves by up to half of `spread` each way along each axis, starts up to `time_spread`
 * seconds later in its flipbook or pack, and turns by a roll of 0 to 360 degrees more, all drawn from `seed`.
 */
static int explosion_copies(const AeronConfigNode* copies, size_t item, CaptureVolumeEffects* effects,
							int* made) {
	static const char* const keys[] = { "count", "spread", "time_spread", "seed" };
	const AeronConfigNode* spread_node = AeronConfigNode_MapGet(copies, "spread");
	const AeronConfigNode* time_spread_node = AeronConfigNode_MapGet(copies, "time_spread");
	const AeronConfigNode* seed_node = AeronConfigNode_MapGet(copies, "seed");
	float count = 0, spread[3] = { 0, 0, 0 }, time_spread = 0, seed = 0;
	if (!only_keys(copies, "volume_effects.explosions item's copies", keys, sizeof keys / sizeof keys[0]) ||
		!scalar(AeronConfigNode_MapGet(copies, "count"), &count) || !(count >= 1) || count != floorf(count) ||
		(spread_node && !vec3(spread_node, spread)) ||
		(time_spread_node && (!scalar(time_spread_node, &time_spread) || !(time_spread >= 0))) ||
		(seed_node && !scalar(seed_node, &seed))) {
		fprintf(stderr,
				"volume_effects.explosions[%zu].copies needs a whole count of 1 or more; spread is three "
				"numbers, "
				"time_spread 0 or more, seed a number\n",
				item);
		return 0;
	}
	if (count > (float)(CAPTURE_MAX_EXPLOSIONS - *made)) {
		fprintf(stderr, "volume_effects.explosions must make at most %d explosions, with their copies\n",
				CAPTURE_MAX_EXPLOSIONS);
		return 0;
	}
	const CaptureExplosion original = effects->explosions[*made];
	for (int copy = 0; copy < (int)count; ++copy) {
		CaptureExplosion* explosion = &effects->explosions[*made + copy];
		*explosion = original;
		for (int axis = 0; axis < 3; ++axis)
			explosion->position[axis] += (copy_random(seed, copy, axis) - 0.5f) * spread[axis];
		explosion->time += copy_random(seed, copy, 3) * time_spread;
		explosion->roll += copy_random(seed, copy, 4) * 360.0f;
	}
	*made += (int)count;
	return 1;
}

static int load_volume_effects(const AeronConfigFile* yaml, CaptureConfig* config) {
	CaptureVolumeEffects* v = &config->volume_effects;
	v->resolution = 0.5f;
	v->sun_direction[0] = 1, v->sun_direction[1] = 0, v->sun_direction[2] = 0;
	v->sun_color[0] = v->sun_color[1] = v->sun_color[2] = 1;
	v->lighting = (AeronSceneVolumeEffectLighting) {
		.fitted_illuminance = 1, .point_lights = 1, .ambient = 1, .shadowed_lights = 4, .weak_light = 0.01f
	};
	const AeronConfigNode* node = AeronConfigFile_GetNode(yaml, "volume_effects");
	if (!node)
		return 1;
	static const char* const keys[] = { "resolution", "sun",     "explosions", "alone",
										"background", "lights",  "ambient",    "lighting",
										"fog",        "sprites", "streaming" };
	if (!only_keys(node, "volume_effects", keys, sizeof keys / sizeof keys[0]))
		return 0;
	const AeronConfigNode* resolution = AeronConfigNode_MapGet(node, "resolution");
	if (resolution && (!scalar(resolution, &v->resolution) || !(v->resolution > 0 && v->resolution <= 1))) {
		fprintf(stderr, "volume_effects.resolution must be above 0 and at most 1\n");
		return 0;
	}
	const AeronConfigNode* alone = AeronConfigNode_MapGet(node, "alone");
	if (alone && AeronConfigNode_Type(alone) != AERON_CONFIG_BOOL) {
		fprintf(stderr, "volume_effects.alone must be true or false\n");
		return 0;
	}
	v->alone = alone && AeronConfigNode_Bool(alone, 0);
	const AeronConfigNode* background = AeronConfigNode_MapGet(node, "background");
	if (background && (!v->alone || !scalar(background, &v->background) || !(v->background >= 0))) {
		fprintf(stderr, "volume_effects.background needs alone: true, and is a number of 0 or more\n");
		return 0;
	}
	const AeronConfigNode* streaming = AeronConfigNode_MapGet(node, "streaming");
	if (streaming) {
		static const char* const streaming_keys[] = { "async", "pool_mb" };
		const AeronConfigNode* async = AeronConfigNode_MapGet(streaming, "async");
		const AeronConfigNode* pool = AeronConfigNode_MapGet(streaming, "pool_mb");
		float pool_mb = 0;
		if (!only_keys(streaming, "volume_effects.streaming", streaming_keys, 2) ||
			(async && AeronConfigNode_Type(async) != AERON_CONFIG_BOOL) ||
			(pool && (!scalar(pool, &pool_mb) || pool_mb < 0))) {
			fprintf(stderr,
					"volume_effects.streaming: async is true or false, pool_mb a number of 0 or more\n");
			return 0;
		}
		v->stream_async = async && AeronConfigNode_Bool(async, 0);
		v->pool_mb = (int)pool_mb;
	}
	const AeronConfigNode* sun = AeronConfigNode_MapGet(node, "sun");
	if (sun) {
		static const char* const sun_keys[] = { "direction", "color" };
		if (!only_keys(sun, "volume_effects.sun", sun_keys, 2) ||
			!vec3(AeronConfigNode_MapGet(sun, "direction"), v->sun_direction) ||
			(AeronConfigNode_MapGet(sun, "color") &&
			 !vec3(AeronConfigNode_MapGet(sun, "color"), v->sun_color))) {
			fprintf(stderr, "volume_effects.sun needs a direction, and its color is three numbers\n");
			return 0;
		}
	}
	const AeronConfigNode* ambient = AeronConfigNode_MapGet(node, "ambient");
	if (ambient && (!scalar(ambient, &v->ambient) || !(v->ambient >= 0))) {
		fprintf(stderr, "volume_effects.ambient must be a number of 0 or more\n");
		return 0;
	}
	const AeronConfigNode* fog = AeronConfigNode_MapGet(node, "fog");
	if (fog) {
		static const char* const fog_keys[] = { "visibility", "color", "quality" };
		const AeronConfigNode* quality = AeronConfigNode_MapGet(fog, "quality");
		float q = 0;
		if (!only_keys(fog, "volume_effects.fog", fog_keys, 3) ||
			!scalar(AeronConfigNode_MapGet(fog, "visibility"), &v->fog_visibility) ||
			!(v->fog_visibility > 0) || !vec3(AeronConfigNode_MapGet(fog, "color"), v->fog_color) ||
			(quality && (!scalar(quality, &q) || !(q >= 0 && q <= 3)))) {
			fprintf(stderr,
					"volume_effects.fog needs visibility above 0 and color [r, g, b]; quality is 0 to 3\n");
			return 0;
		}
		v->fog_quality = (int)q;
	}
	const AeronConfigNode* lighting = AeronConfigNode_MapGet(node, "lighting");
	if (lighting) {
		static const char* const lighting_keys[] = { "fitted_illuminance", "point_lights",    "ambient",
													 "shadow_steps",       "shadowed_lights", "weak_light" };
		const AeronConfigNode* fitted = AeronConfigNode_MapGet(lighting, "fitted_illuminance");
		const AeronConfigNode* points = AeronConfigNode_MapGet(lighting, "point_lights");
		const AeronConfigNode* amb = AeronConfigNode_MapGet(lighting, "ambient");
		const AeronConfigNode* steps = AeronConfigNode_MapGet(lighting, "shadow_steps");
		const AeronConfigNode* shadowed = AeronConfigNode_MapGet(lighting, "shadowed_lights");
		const AeronConfigNode* weak = AeronConfigNode_MapGet(lighting, "weak_light");
		float steps_value = 0, shadowed_value = 4;
		if (!only_keys(lighting, "volume_effects.lighting", lighting_keys, 6) ||
			(weak && (!scalar(weak, &v->lighting.weak_light) || !(v->lighting.weak_light >= 0))) ||
			(shadowed &&
			 (!scalar(shadowed, &shadowed_value) || !(shadowed_value >= 0 && shadowed_value <= 16))) ||
			(fitted &&
			 (!scalar(fitted, &v->lighting.fitted_illuminance) || !(v->lighting.fitted_illuminance > 0))) ||
			(points && (!scalar(points, &v->lighting.point_lights) || !(v->lighting.point_lights >= 0))) ||
			(amb && (!scalar(amb, &v->lighting.ambient) || !(v->lighting.ambient >= 0))) ||
			(steps && (!scalar(steps, &steps_value) || !(steps_value >= 0 && steps_value <= 16)))) {
			fprintf(
				stderr,
				"volume_effects.lighting: fitted_illuminance above 0, point_lights and ambient 0 or more, "
				"shadow_steps and shadowed_lights 0 to 16, weak_light 0 or more\n");
			return 0;
		}
		v->lighting.shadow_steps = (int)steps_value;
		v->lighting.shadowed_lights = (int)shadowed_value;
	}
	const AeronConfigNode* lights = AeronConfigNode_MapGet(node, "lights");
	const size_t light_count = lights ? AeronConfigNode_SequenceCount(lights) : 0;
	if (lights &&
		(AeronConfigNode_Type(lights) != AERON_CONFIG_SEQUENCE || light_count > CAPTURE_MAX_VOLUME_LIGHTS)) {
		fprintf(stderr, "volume_effects.lights must list at most %d lights\n", CAPTURE_MAX_VOLUME_LIGHTS);
		return 0;
	}
	static const char* const light_keys[] = { "position",  "velocity", "intensity",
											  "half_axis", "range",    "radius" };
	for (size_t i = 0; i < light_count; ++i) {
		const AeronConfigNode* item = AeronConfigNode_SequenceGet(lights, i);
		CaptureVolumeLight* l = &v->lights[i];
		const AeronConfigNode* vel = AeronConfigNode_MapGet(item, "velocity");
		const AeronConfigNode* axis = AeronConfigNode_MapGet(item, "half_axis");
		const AeronConfigNode* rng = AeronConfigNode_MapGet(item, "range");
		const AeronConfigNode* rad = AeronConfigNode_MapGet(item, "radius");
		memset(l, 0, sizeof *l);
		l->radius = 0.25f;
		if (!only_keys(item, "volume_effects.lights item", light_keys,
					   sizeof light_keys / sizeof light_keys[0]) ||
			!vec3(AeronConfigNode_MapGet(item, "position"), l->position) ||
			!vec3(AeronConfigNode_MapGet(item, "intensity"), l->intensity) ||
			(vel && !vec3(vel, l->velocity)) || (axis && !vec3(axis, l->half_axis)) ||
			(rng && (!scalar(rng, &l->range) || !(l->range > 0))) ||
			(rad && (!scalar(rad, &l->radius) || !(l->radius > 0)))) {
			fprintf(
				stderr,
				"volume_effects.lights[%zu] needs position and intensity; velocity and half_axis are three "
				"numbers, range and radius above 0\n",
				i);
			return 0;
		}
	}
	v->light_count = (int)light_count;
	const AeronConfigNode* sprites = AeronConfigNode_MapGet(node, "sprites");
	const size_t sprite_count = sprites ? AeronConfigNode_SequenceCount(sprites) : 0;
	if (sprites && (AeronConfigNode_Type(sprites) != AERON_CONFIG_SEQUENCE ||
					sprite_count > CAPTURE_MAX_VOLUME_SPRITES)) {
		fprintf(stderr, "volume_effects.sprites must list at most %d sprites\n", CAPTURE_MAX_VOLUME_SPRITES);
		return 0;
	}
	static const char* const sprite_keys[] = { "from", "to", "width", "color", "velocity" };
	for (size_t i = 0; i < sprite_count; ++i) {
		const AeronConfigNode* item = AeronConfigNode_SequenceGet(sprites, i);
		CaptureVolumeSprite* sp = &v->sprites[i];
		const AeronConfigNode* vel = AeronConfigNode_MapGet(item, "velocity");
		memset(sp, 0, sizeof *sp);
		if (!only_keys(item, "volume_effects.sprites item", sprite_keys,
					   sizeof sprite_keys / sizeof sprite_keys[0]) ||
			!vec3(AeronConfigNode_MapGet(item, "from"), sp->from) ||
			!vec3(AeronConfigNode_MapGet(item, "to"), sp->to) ||
			!vec3(AeronConfigNode_MapGet(item, "color"), sp->color) ||
			!scalar(AeronConfigNode_MapGet(item, "width"), &sp->width) || !(sp->width > 0) ||
			(vel && !vec3(vel, sp->velocity))) {
			fprintf(stderr,
					"volume_effects.sprites[%zu] needs from, to, color and width above 0; velocity is three "
					"numbers\n",
					i);
			return 0;
		}
	}
	v->sprite_count = (int)sprite_count;
	const AeronConfigNode* list = AeronConfigNode_MapGet(node, "explosions");
	const size_t count = list ? AeronConfigNode_SequenceCount(list) : 0;
	if (list && AeronConfigNode_Type(list) != AERON_CONFIG_SEQUENCE) {
		fprintf(stderr, "volume_effects.explosions must be a list\n");
		return 0;
	}
	static const char* const item_keys[] = { "dir",
											 "name",
											 "time",
											 "position",
											 "rotation",
											 "scale",
											 "smoke_lighting",
											 "play",
											 "sixway",
											 "roll",
											 "smoke_tint",
											 "fire_tint",
											 "fire_brightness",
											 "opacity",
											 "mirror",
											 "fire_ramp",
											 "loop",
											 "small",
											 "copies",
											 "flat" };
	/* the explosions so far, with the copies */
	int made = 0;
	for (size_t i = 0; i < count; ++i) {
		const AeronConfigNode* item = AeronConfigNode_SequenceGet(list, i);
		if (made >= CAPTURE_MAX_EXPLOSIONS) {
			fprintf(stderr, "volume_effects.explosions must make at most %d explosions, with their copies\n",
					CAPTURE_MAX_EXPLOSIONS);
			return 0;
		}
		CaptureExplosion* e = &v->explosions[made];
		memset(e, 0, sizeof *e);
		const char* dir = AeronConfigNode_String(AeronConfigNode_MapGet(item, "dir"), NULL);
		const char* name = AeronConfigNode_String(AeronConfigNode_MapGet(item, "name"), NULL);
		const AeronConfigNode* rot = AeronConfigNode_MapGet(item, "rotation");
		const AeronConfigNode* sc = AeronConfigNode_MapGet(item, "scale");
		const AeronConfigNode* sb = AeronConfigNode_MapGet(item, "smoke_lighting");
		const AeronConfigNode* play = AeronConfigNode_MapGet(item, "play");
		const AeronConfigNode* six = AeronConfigNode_MapGet(item, "sixway");
		const AeronConfigNode* roll = AeronConfigNode_MapGet(item, "roll");
		const AeronConfigNode* small = AeronConfigNode_MapGet(item, "small");
		const AeronConfigNode* flat = AeronConfigNode_MapGet(item, "flat");
		e->rotation[0] = 1, e->rotation[1] = e->rotation[2] = e->rotation[3] = 0;
		e->scale = 1, e->smoke_lighting = 1;
		if (!only_keys(item, "volume_effects.explosions item", item_keys,
					   sizeof item_keys / sizeof item_keys[0]) ||
			!dir || !name || !copy_path(e->dir, sizeof e->dir, dir) || strlen(name) >= sizeof e->name ||
			!scalar(AeronConfigNode_MapGet(item, "time"), &e->time) ||
			!vec3(AeronConfigNode_MapGet(item, "position"), e->position) ||
			(rot && !floats(rot, e->rotation, 4)) || (sc && (!scalar(sc, &e->scale) || !(e->scale > 0))) ||
			(sb && !scalar(sb, &e->smoke_lighting)) ||
			(play && AeronConfigNode_Type(play) != AERON_CONFIG_BOOL) ||
			(six && AeronConfigNode_Type(six) != AERON_CONFIG_BOOL) || (roll && !scalar(roll, &e->roll)) ||
			(small && AeronConfigNode_Type(small) != AERON_CONFIG_BOOL) ||
			(flat && AeronConfigNode_Type(flat) != AERON_CONFIG_BOOL)) {
			fprintf(stderr,
					"volume_effects.explosions[%zu] needs dir, name, time and position; rotation is four "
					"numbers, scale "
					"is above 0, play, sixway, small and flat are true or false, roll is a number\n",
					i);
			return 0;
		}
		strcpy(e->name, name);
		e->play = play && AeronConfigNode_Bool(play, 0);
		e->sixway = six && AeronConfigNode_Bool(six, 0);
		e->small = small && AeronConfigNode_Bool(small, 0);
		e->flat = flat && AeronConfigNode_Bool(flat, 0);
		if (e->small && !e->sixway) {
			fprintf(stderr, "volume_effects.explosions[%zu]: small needs sixway\n", i);
			return 0;
		}
		if (e->flat && e->sixway) {
			fprintf(stderr, "volume_effects.explosions[%zu]: an explosion is flat or sixway, not both\n", i);
			return 0;
		}
		AeronSceneSixwaySpriteLook_Default(&e->look);
		const AeronConfigNode* smoke_tint = AeronConfigNode_MapGet(item, "smoke_tint");
		const AeronConfigNode* fire_tint = AeronConfigNode_MapGet(item, "fire_tint");
		const AeronConfigNode* brightness = AeronConfigNode_MapGet(item, "fire_brightness");
		const AeronConfigNode* opacity = AeronConfigNode_MapGet(item, "opacity");
		const AeronConfigNode* mirror = AeronConfigNode_MapGet(item, "mirror");
		const AeronConfigNode* ramp = AeronConfigNode_MapGet(item, "fire_ramp");
		int look_ok = (!smoke_tint || vec3(smoke_tint, e->look.smoke_tint)) &&
					  (!fire_tint || vec3(fire_tint, e->look.fire_tint)) &&
					  (!brightness || scalar(brightness, &e->look.fire_brightness)) &&
					  (!opacity || scalar(opacity, &e->look.opacity)) &&
					  (!mirror || AeronConfigNode_Type(mirror) == AERON_CONFIG_BOOL);
		e->look.mirror = mirror && AeronConfigNode_Bool(mirror, 0);
		const size_t stops = ramp ? AeronConfigNode_SequenceCount(ramp) : 0;
		look_ok = look_ok && (!ramp || (AeronConfigNode_Type(ramp) == AERON_CONFIG_SEQUENCE && stops >= 1 &&
										stops <= AERON_SIXWAY_FIRE_RAMP_MAX));
		for (size_t k = 0; look_ok && k < stops; ++k) {
			const AeronConfigNode* stop = AeronConfigNode_SequenceGet(ramp, k);
			look_ok = AeronConfigNode_SequenceCount(stop) == 2 &&
					  scalar(AeronConfigNode_SequenceGet(stop, 0), &e->look.fire_ramp_at[k]) &&
					  vec3(AeronConfigNode_SequenceGet(stop, 1), e->look.fire_ramp_color[k]);
		}
		e->look.fire_ramp_count = (int)stops;
		/* the loop: from_s and to_s, and blend_s (default 0) */
		const AeronConfigNode* loop = AeronConfigNode_MapGet(item, "loop");
		if (loop) {
			static const char* const loop_keys[] = { "from_s", "to_s", "blend_s" };
			const AeronConfigNode* blend = AeronConfigNode_MapGet(loop, "blend_s");
			look_ok = look_ok && only_keys(loop, "volume_effects.explosions item's loop", loop_keys, 3) &&
					  scalar(AeronConfigNode_MapGet(loop, "from_s"), &e->loop.from) &&
					  scalar(AeronConfigNode_MapGet(loop, "to_s"), &e->loop.to) &&
					  (!blend || scalar(blend, &e->loop.blend)) && e->loop.to > e->loop.from;
		}
		if (!look_ok) {
			fprintf(
				stderr,
				"volume_effects.explosions[%zu]: smoke_tint and fire_tint must be three numbers, "
				"fire_brightness and opacity numbers, mirror true or false, fire_ramp a list of "
				"1 to %d stops [place, [r, g, b]], and loop {from_s, to_s, blend_s} with to_s after from_s\n",
				i, AERON_SIXWAY_FIRE_RAMP_MAX);
			return 0;
		}
		const AeronConfigNode* copies = AeronConfigNode_MapGet(item, "copies");
		if (!copies) {
			++made;
			continue;
		}
		if (!explosion_copies(copies, i, v, &made))
			return 0;
	}
	v->count = made;
	return 1;
}

static int load_suns(const AeronConfigFile* yaml, CaptureConfig* config) {
	const AeronConfigNode* list = AeronConfigFile_GetNode(yaml, "suns");
	const size_t count = AeronConfigNode_SequenceCount(list);
	if (!list)
		return 1;
	if (AeronConfigNode_Type(list) != AERON_CONFIG_SEQUENCE || count > CAPTURE_MAX_SUNS) {
		fprintf(stderr, "suns must list at most %d suns\n", CAPTURE_MAX_SUNS);
		return 0;
	}
	static const char* const keys[] = { "direction", "color",           "size_degrees",
										"radiance",  "core_brightness", "flare" };
	int flares = 0;
	for (size_t i = 0; i < count; ++i) {
		const AeronConfigNode* item = AeronConfigNode_SequenceGet(list, i);
		CaptureSun* out = &config->suns[i];
		const AeronConfigNode* size = AeronConfigNode_MapGet(item, "size_degrees");
		const AeronConfigNode* radiance = AeronConfigNode_MapGet(item, "radiance");
		const AeronConfigNode* core = AeronConfigNode_MapGet(item, "core_brightness");
		float value = 0;
		if (!only_keys(item, "suns item", keys, sizeof keys / sizeof keys[0]) ||
			!vec3(AeronConfigNode_MapGet(item, "direction"), out->direction) ||
			!(out->direction[0] * out->direction[0] + out->direction[1] * out->direction[1] +
				  out->direction[2] * out->direction[2] >
			  0) ||
			!vec3(AeronConfigNode_MapGet(item, "color"), out->color) ||
			fminf(out->color[0], fminf(out->color[1], out->color[2])) < 0 ||
			fmaxf(out->color[0], fmaxf(out->color[1], out->color[2])) > 1 || !scalar(size, &value)) {
			fprintf(stderr, "suns[%zu] needs a direction, a colour from 0 to 1 and size_degrees\n", i);
			return 0;
		}
		out->size_degrees = value;
		if (!(value > 0 && value < 90)) {
			fprintf(stderr, "suns[%zu].size_degrees must be above 0 and below 90\n", i);
			return 0;
		}
		out->radiance = 1;
		if (radiance && (!scalar(radiance, &out->radiance) || !(out->radiance >= 0))) {
			fprintf(stderr, "suns[%zu].radiance must be a number of 0 or more\n", i);
			return 0;
		}
		out->core_brightness = 0;
		if (core && (!scalar(core, &out->core_brightness) || !(out->core_brightness >= 0))) {
			fprintf(stderr, "suns[%zu].core_brightness must be a number of 0 or more\n", i);
			return 0;
		}
		const AeronConfigNode* flare = AeronConfigNode_MapGet(item, "flare");
		if (flare && AeronConfigNode_Type(flare) != AERON_CONFIG_BOOL) {
			fprintf(stderr, "suns[%zu].flare must be true or false\n", i);
			return 0;
		}
		out->flare = flare && AeronConfigNode_Bool(flare, 0);
		flares += out->flare;
	}
	if (flares > 1) {
		fprintf(stderr, "only one sun may have a flare\n");
		return 0;
	}
	if (flares && !config->lens_flare.element_count) {
		fprintf(stderr, "a sun with a flare needs lens_flare.elements\n");
		return 0;
	}
	config->sun_count = (int)count;
	return 1;
}

static int load_lens_flare(const AeronConfigFile* yaml, CaptureLensFlare* flare) {
	const AeronConfigNode* node = AeronConfigFile_GetNode(yaml, "lens_flare");
	flare->intensity = 1;
	if (!node)
		return 1;
	static const char* const keys[] = { "intensity", "elements" };
	if (!only_keys(node, "lens_flare", keys, sizeof keys / sizeof keys[0]))
		return 0;
	const AeronConfigNode* intensity = AeronConfigNode_MapGet(node, "intensity");
	if (intensity && (!scalar(intensity, &flare->intensity) || !(flare->intensity >= 0))) {
		fprintf(stderr, "lens_flare.intensity must be a number of 0 or more\n");
		return 0;
	}
	AeronConfigError error;
	if (!AeronSceneLensFlare_ParseElements(AeronConfigNode_MapGet(node, "elements"), flare->elements,
										   AERON_SCENE_LENS_FLARE_MAX_ELEMENTS, &flare->element_count,
										   &error)) {
		fprintf(stderr, "lens_flare.elements, line %d: %s\n", error.line, error.message);
		return 0;
	}
	return 1;
}

static int load_game_bolts(const AeronConfigNode* node, CaptureConfig* config) {
	CaptureBolts* bolts = &config->game.bolts;
	static const char* const keys[] = { "models", "count",        "center",        "extent",
										"seed",   "min_width_px", "fade_width_px", "fade_power" };
	if (!only_keys(node, "game_scene.bolts", keys, sizeof keys / sizeof keys[0]))
		return 0;
	const AeronConfigNode* models = AeronConfigNode_MapGet(node, "models");
	const size_t model_count = AeronConfigNode_SequenceCount(models);
	if (AeronConfigNode_Type(models) != AERON_CONFIG_SEQUENCE || model_count == 0 ||
		model_count > CAPTURE_MAX_BOLT_MODELS) {
		fprintf(stderr, "game_scene.bolts.models must list 1-%d of models\n", CAPTURE_MAX_BOLT_MODELS);
		return 0;
	}
	for (size_t i = 0; i < model_count; ++i) {
		const char* model = AeronConfigNode_String(AeronConfigNode_SequenceGet(models, i), NULL);
		bolts->models[i] = -1;
		for (int m = 0; model && m < config->model_count; ++m)
			if (!strcmp(model, config->models[m]))
				bolts->models[i] = m;
		if (bolts->models[i] < 0) {
			fprintf(stderr, "game_scene.bolts.models[%zu] must be one of models\n", i);
			return 0;
		}
	}
	bolts->model_count = (int)model_count;
	const AeronConfigNode* count = AeronConfigNode_MapGet(node, "count");
	const AeronConfigNode* seed = AeronConfigNode_MapGet(node, "seed");
	const int64_t count_value = count ? AeronConfigNode_Int(count, -1) : -1;
	const int64_t seed_value = seed ? AeronConfigNode_Int(seed, -1) : 1;
	if (!count || AeronConfigNode_Type(count) != AERON_CONFIG_INT || count_value < 1 ||
		count_value > CAPTURE_MAX_BOLTS || (seed && AeronConfigNode_Type(seed) != AERON_CONFIG_INT) ||
		seed_value < 1 || seed_value > UINT32_MAX ||
		!vec3(AeronConfigNode_MapGet(node, "center"), bolts->center) ||
		!vec3(AeronConfigNode_MapGet(node, "extent"), bolts->extent)) {
		fprintf(stderr,
				"game_scene.bolts needs count (1-%d), center: [x, y, z] and extent: [x, y, z], and takes a "
				"seed above 0\n",
				CAPTURE_MAX_BOLTS);
		return 0;
	}
	bolts->count = (int)count_value;
	bolts->seed = (uint32_t)seed_value;
	static const char* const sizes[] = { "min_width_px", "fade_width_px", "fade_power" };
	float* const values[] = { &bolts->min_width_px, &bolts->fade_width_px, &bolts->fade_power };
	for (int k = 0; k < 3; ++k) {
		const AeronConfigNode* value = AeronConfigNode_MapGet(node, sizes[k]);
		*values[k] = 0.0f;
		if (value && (!scalar(value, values[k]) || !(*values[k] >= 0.0f))) {
			fprintf(stderr, "game_scene.bolts.%s must be a number of 0 or more\n", sizes[k]);
			return 0;
		}
	}
	return 1;
}

static int load_game_small_objects(const AeronConfigNode* node, CaptureGameScene* game) {
	static const char* const keys[] = { "prepass_min_size", "draw_min_size", "shadow_min_size" };
	float* const values[] = { &game->small_prepass_min_size, &game->small_draw_min_size,
							  &game->small_shadow_min_size };
	if (!only_keys(node, "game_scene.small_objects", keys, sizeof keys / sizeof keys[0]))
		return 0;
	for (int k = 0; k < 3; ++k) {
		const AeronConfigNode* value = AeronConfigNode_MapGet(node, keys[k]);
		if (value && (!scalar(value, values[k]) || !(*values[k] >= 0.0f))) {
			fprintf(stderr, "game_scene.small_objects.%s must be a number of 0 or more\n", keys[k]);
			return 0;
		}
	}
	return 1;
}

static int load_game_model_lod(const AeronConfigNode* node, CaptureGameScene* game) {
	static const char* const keys[] = { "max_error", "force", "tint" };
	if (!only_keys(node, "game_scene.model_lod", keys, sizeof keys / sizeof keys[0]))
		return 0;
	const AeronConfigNode* max_error = AeronConfigNode_MapGet(node, "max_error");
	const AeronConfigNode* force = AeronConfigNode_MapGet(node, "force");
	const int64_t level = force ? AeronConfigNode_Int(force, -2) : -1;
	if ((max_error && (!scalar(max_error, &game->lod_max_error) || !(game->lod_max_error >= 0.0f))) ||
		(force && (AeronConfigNode_Type(force) != AERON_CONFIG_INT || level < 0 || level > 3))) {
		fprintf(stderr, "game_scene.model_lod takes max_error (0 or more) and force (0 to 3)\n");
		return 0;
	}
	game->lod_force = (int)level;
	return game_bool(node, "tint", 0, &game->lod_tint);
}

/* Reads key `key` of game_scene.emissive_light, a strength, into `out`,
 * which keeps its value when the key is missing. */
static int emissive_light_strength(const AeronConfigNode* node, const char* key, float* out) {
	const float highest = AERON_SCENE_EMISSIVE_LIGHT_MAX_STRENGTH;
	const AeronConfigNode* value = AeronConfigNode_MapGet(node, key);
	if (value && (!scalar(value, out) || !(*out >= 0.0f && *out <= highest))) {
		fprintf(stderr, "game_scene.emissive_light.%s must be 0..%g\n", key, (double)highest);
		return 0;
	}
	return 1;
}

static int load_game_emissive_light(const AeronConfigNode* node, CaptureGameScene* game) {
	static const char* const keys[] = { "strength", "static_strength", "static_levels" };
	if (!only_keys(node, "game_scene.emissive_light", keys, sizeof keys / sizeof keys[0]) ||
		!emissive_light_strength(node, "strength", &game->emissive_light_strength) ||
		!emissive_light_strength(node, "static_strength", &game->emissive_light_static_strength))
		return 0;
	const AeronConfigNode* levels = AeronConfigNode_MapGet(node, "static_levels");
	if (levels)
		game->emissive_light_static_levels = (int)AeronConfigNode_Int(levels, -1);
	if (levels && (AeronConfigNode_Type(levels) != AERON_CONFIG_INT || game->emissive_light_static_levels < 0 ||
				   game->emissive_light_static_levels > AERON_GLTF_MAX_LODS)) {
		fprintf(stderr, "game_scene.emissive_light.static_levels must be 0..%d\n", AERON_GLTF_MAX_LODS);
		return 0;
	}
	return 1;
}

static int load_game_scene(AeronVfs* vfs, const AeronConfigFile* yaml, CaptureConfig* config) {
	const AeronConfigNode* node = AeronConfigFile_GetNode(yaml, "game_scene");
	if (!node)
		return 1;
	static const char* const keys[] = { "defaults",
										"ssao",
										"shadows",
										"sun_direction",
										"sun_color",
										"ambient",
										"point_lights",
										"instances",
										"cockpit_follows_camera",
										"model_light_intensity",
										"key_probe_shadow",
										"key_shadow_all_sides",
										"probe_occlusion",
										"planar_reflection",
										"temporal_upscaling",
										"cluster_debug",
										"environment",
										"bolts",
										"small_objects",
										"model_lod",
										"emissive_light",
										"isolate" };
	CaptureGameScene* game = &config->game;
	if (!only_keys(node, "game_scene", keys, sizeof keys / sizeof keys[0]))
		return 0;
	if (!config->model_count || config->bloom_chart) {
		fprintf(stderr, "game_scene needs models and the shapes fixture\n");
		return 0;
	}

	/* The game's Scene3D defaults: SSAO, shadows (tonemap stays the capture's). */
	const char* path = AeronConfigNode_String(AeronConfigNode_MapGet(node, "defaults"), NULL);
	AeronConfigFile* file = NULL;
	AeronConfigError error = { 0 };
	AeronSceneTonemapSettings tonemap;
	if (!path || !AeronConfigFile_LoadYamlEx(vfs, AERON_VFS_ROOT_ASSET, path, &file, &error) ||
		!AeronSceneSettings_Load(AeronConfigFile_Root(file), &game->ssao, &game->shadows, &tonemap, &error)) {
		fprintf(stderr, "game_scene.defaults: cannot load Scene3D defaults '%s': %s\n", path ? path : "",
				error.message);
		AeronConfigFile_Destroy(file);
		return 0;
	}
	AeronConfigFile_Destroy(file);
	int ssao, shadows;
	if (!game_bool(node, "cockpit_follows_camera", 0, &game->cockpit_follows_camera) ||
		!game_bool(node, "cluster_debug", 0, &game->cluster_debug))
		return 0;
	const AeronConfigNode* temporal = AeronConfigNode_MapGet(node, "temporal_upscaling");
	if (temporal) {
		static const char* const temporal_keys[] = { "mode", "sharpness" };
		const char* mode = AeronConfigNode_String(AeronConfigNode_MapGet(temporal, "mode"), NULL);
		const AeronConfigNode* sharpness = AeronConfigNode_MapGet(temporal, "sharpness");
		const double sharpness_value = sharpness ? AeronConfigNode_Float(sharpness, NAN) : 0.0;
		if (AeronConfigNode_Type(temporal) != AERON_CONFIG_MAP ||
			!only_keys(temporal, "game_scene.temporal_upscaling", temporal_keys,
					   sizeof temporal_keys / sizeof temporal_keys[0]) ||
			!AeronTemporal_ParseMode(mode, &game->temporal_mode) || !isfinite(sharpness_value) ||
			sharpness_value < 0 || sharpness_value > 1) {
			fprintf(stderr, "game_scene.temporal_upscaling needs mode (off, native_aa, quality, balanced or "
							"performance) and optional sharpness 0..1\n");
			return 0;
		}
		game->temporal_sharpness = (float)sharpness_value;
		if (game->temporal_mode != AERON_TEMPORAL_OFF && config->msaa_samples != 1) {
			fprintf(stderr, "game_scene.temporal_upscaling needs msaa_samples: 1, as in the game\n");
			return 0;
		}
	}
	/* The game's default: 1/683, Blender's W/m^2 per lux. */
	game->model_light_intensity = 1.0f / 683.0f;
	const AeronConfigNode* model_light_intensity = AeronConfigNode_MapGet(node, "model_light_intensity");
	if (model_light_intensity) {
		const double value = AeronConfigNode_Float(model_light_intensity, NAN);
		if (!isfinite(value) || value < 0 || value > 1) {
			fprintf(stderr, "game_scene.model_light_intensity must be 0..1\n");
			return 0;
		}
		game->model_light_intensity = (float)value;
	}
	game->key_probe_shadow = -1.0f;
	const AeronConfigNode* key_probe_shadow = AeronConfigNode_MapGet(node, "key_probe_shadow");
	if (key_probe_shadow) {
		const double value = AeronConfigNode_Float(key_probe_shadow, NAN);
		if (!isfinite(value) || value < 0 || value > 1) {
			fprintf(stderr, "game_scene.key_probe_shadow must be 0..1\n");
			return 0;
		}
		game->key_probe_shadow = (float)value;
	}
	if (!game_bool(node, "ssao", 1, &ssao) || !game_bool(node, "shadows", 1, &shadows) ||
		!game_bool(node, "key_shadow_all_sides", 1, &game->key_shadow_all_sides) ||
		!game_bool(node, "probe_occlusion", 0, &game->probe_occlusion) ||
		!game_bool(node, "planar_reflection", 0, &game->planar_reflection))
		return 0;
	if (!ssao)
		game->ssao.ssao_quality = 0;
	game->shadows.enabled = game->shadows.enabled && shadows;

	/* A white sun of 2.513 W/m^2 and an ambient of 0.08 W/m^2/sr, lit for the
	 * default exposure (AERON_SCENE_UNIT_EXPOSURE_EV100). */
	const float default_direction[3] = { -.5f, -.6f, .62f };
	memcpy(game->sun_direction, default_direction, sizeof default_direction);
	game->sun_color[0] = game->sun_color[1] = game->sun_color[2] = 2.513f;
	game->ambient = .08f;
	const AeronConfigNode* direction = AeronConfigNode_MapGet(node, "sun_direction");
	const AeronConfigNode* color = AeronConfigNode_MapGet(node, "sun_color");
	const AeronConfigNode* ambient = AeronConfigNode_MapGet(node, "ambient");
	if ((direction && !vec3(direction, game->sun_direction)) || (color && !vec3(color, game->sun_color))) {
		fprintf(stderr, "game_scene.sun_direction and sun_color must be [x, y, z]\n");
		return 0;
	}
	const float norm = sqrtf(game->sun_direction[0] * game->sun_direction[0] +
							 game->sun_direction[1] * game->sun_direction[1] +
							 game->sun_direction[2] * game->sun_direction[2]);
	if (!(norm > 1e-6f)) {
		fprintf(stderr, "game_scene.sun_direction must be non-zero\n");
		return 0;
	}
	for (int k = 0; k < 3; ++k)
		game->sun_direction[k] /= norm;
	if (ambient) {
		const double value = AeronConfigNode_Float(ambient, NAN);
		if (!isfinite(value) || value < 0 || value > 4) {
			fprintf(stderr, "game_scene.ambient must be 0..4\n");
			return 0;
		}
		game->ambient = (float)value;
	}
	const AeronConfigNode* environment = AeronConfigNode_MapGet(node, "environment");
	if (environment) {
		static const char* const environment_keys[] = { "folder", "manifest", "name", "sky", "fog_quality" };
		const char* manifest = AeronConfigNode_String(AeronConfigNode_MapGet(environment, "manifest"), NULL);
		const char* name = AeronConfigNode_String(AeronConfigNode_MapGet(environment, "name"), "");
		const char* folder = AeronConfigNode_String(AeronConfigNode_MapGet(environment, "folder"), "");
		if (AeronConfigNode_Type(environment) != AERON_CONFIG_MAP ||
			!only_keys(environment, "game_scene.environment", environment_keys,
					   sizeof environment_keys / sizeof environment_keys[0]) ||
			!manifest || !manifest[0] || (name[0] && !AeronEnvironment_IsValidName(name))) {
			fprintf(stderr, "game_scene.environment needs manifest (a file in folder), and takes folder "
							"(default: asset_root), name (the environment the scene uses), sky (true to "
							"draw its sky) and fog_quality (0 to 3; default 2)\n");
			return 0;
		}
		game->environment_sky = AeronConfigNode_Bool(AeronConfigNode_MapGet(environment, "sky"), 0) != 0;
		const int64_t fog_quality =
			AeronConfigNode_Int(AeronConfigNode_MapGet(environment, "fog_quality"), 2);
		if (fog_quality < 0 || fog_quality > 3) {
			fprintf(stderr, "game_scene.environment.fog_quality must be 0, 1, 2 or 3\n");
			return 0;
		}
		game->fog_quality = (int)fog_quality;
		snprintf(game->environment_folder, sizeof game->environment_folder, "%s", folder);
		snprintf(game->environment_manifest, sizeof game->environment_manifest, "%s", manifest);
		snprintf(game->environment_name, sizeof game->environment_name, "%s", name);
	}
	const AeronConfigNode* lights = AeronConfigNode_MapGet(node, "point_lights");
	const AeronConfigNode* bolts = AeronConfigNode_MapGet(node, "bolts");
	const AeronConfigNode* small = AeronConfigNode_MapGet(node, "small_objects");
	const AeronConfigNode* lod = AeronConfigNode_MapGet(node, "model_lod");
	const AeronConfigNode* light = AeronConfigNode_MapGet(node, "emissive_light");
	const AeronConfigNode* isolate = AeronConfigNode_MapGet(node, "isolate");
	game->lod_force = -1;
	game->emissive_light_strength = 1.0f;
	game->emissive_light_static_strength = 1.0f;
	game->emissive_light_static_levels = AERON_GLTF_MAX_LODS;
	game->isolate = isolate ? (int)AeronConfigNode_Int(isolate, -1) : 0;
	if (isolate &&
		(AeronConfigNode_Type(isolate) != AERON_CONFIG_INT || game->isolate < 0 || game->isolate > 15)) {
		fprintf(stderr, "game_scene.isolate must be 0..15\n");
		return 0;
	}
	if ((lights && !load_game_lights(lights, game)) ||
		!load_game_instances(AeronConfigNode_MapGet(node, "instances"), config) ||
		(bolts && !load_game_bolts(bolts, config)) || (small && !load_game_small_objects(small, game)) ||
		(lod && !load_game_model_lod(lod, game)) || (light && !load_game_emissive_light(light, game)))
		return 0;
	game->enabled = 1;
	return 1;
}

static int load_benchmark(const AeronConfigFile* yaml, CaptureBenchmarkConfig* config) {
	*config = (CaptureBenchmarkConfig) {
		.warmup_seconds = 1, .sample_seconds = 1, .samples = 7, .min_frames = 120, .frames_in_flight = 2
	};
	const AeronConfigNode* node = AeronConfigFile_GetNode(yaml, "benchmark");
	if (!node)
		return 1;
	if (AeronConfigNode_Type(node) != AERON_CONFIG_MAP) {
		fprintf(stderr, "benchmark must be a mapping\n");
		return 0;
	}
	for (size_t i = 0; i < AeronConfigNode_MapCount(node); ++i) {
		const char* key = AeronConfigNode_MapKeyAt(node, i);
		if (strcmp(key, "warmup_seconds") && strcmp(key, "sample_seconds") && strcmp(key, "samples") &&
			strcmp(key, "min_frames") && strcmp(key, "frames_in_flight") && strcmp(key, "real_time")) {
			fprintf(stderr, "Unknown benchmark setting: %s\n", key);
			return 0;
		}
	}
	const AeronConfigNode* real_time = AeronConfigFile_GetNode(yaml, "benchmark.real_time");
	if (real_time && AeronConfigNode_Type(real_time) != AERON_CONFIG_BOOL) {
		fprintf(stderr, "benchmark.real_time must be true or false\n");
		return 0;
	}
	config->real_time = real_time && AeronConfigNode_Bool(real_time, 0);
	return (!AeronConfigFile_GetNode(yaml, "benchmark.warmup_seconds") ||
			number(yaml, "benchmark.warmup_seconds", .1, 60, &config->warmup_seconds)) &&
		   (!AeronConfigFile_GetNode(yaml, "benchmark.sample_seconds") ||
			number(yaml, "benchmark.sample_seconds", .1, 60, &config->sample_seconds)) &&
		   (!AeronConfigFile_GetNode(yaml, "benchmark.samples") ||
			integer(yaml, "benchmark.samples", 3, 31, &config->samples)) &&
		   (!AeronConfigFile_GetNode(yaml, "benchmark.min_frames") ||
			integer(yaml, "benchmark.min_frames", 1, 100000, &config->min_frames)) &&
		   (!AeronConfigFile_GetNode(yaml, "benchmark.frames_in_flight") ||
			integer(yaml, "benchmark.frames_in_flight", 1, 4, &config->frames_in_flight));
}

int CaptureConfig_Load(const char* path, CaptureConfig* config) {
	AeronVfs* vfs = AeronVfs_Create(
		&(AeronVfsConfig) { .asset_root = ".", .resource_root = ".", .user_root = ".", .temp_root = "." });
	AeronConfigFile* yaml = NULL;
	AeronConfigError error = { 0 };
	if (!vfs || !AeronConfigFile_LoadYamlEx(vfs, AERON_VFS_ROOT_ASSET, path, &yaml, &error)) {
		fprintf(stderr, "Cannot load capture YAML: %s\n", error.message);
		AeronVfs_Destroy(vfs);
		return 0;
	}
	const char* keys[] = { "width",
						   "height",
						   "frames",
						   "reference_samples",
						   "quality",
						   "fps",
						   "pan_degrees_per_second",
						   "pan_direction_degrees",
						   "shutter",
						   "output_dir",
						   "asset_root",
						   "models",
						   "effect_dir",
						   "time",
						   "blast_mark",
						   "anim",
						   "fixture",
						   "msaa_samples",
						   "views",
						   "tonemap",
						   "agx_highlight",
						   "cull",
						   "backface_fill",
						   "screen_test",
						   "bloom",
						   "emissive_scale",
						   "exposure_ev100",
						   "benchmark",
						   "suns",
						   "lens_flare",
						   "game_scene",
						   "volume_effects",
						   "vertical_fov_degrees" };
	const AeronConfigNode* root = AeronConfigFile_Root(yaml);
	int ok = AeronConfigNode_Type(root) == AERON_CONFIG_MAP;
	for (size_t i = 0; ok && i < AeronConfigNode_MapCount(root); ++i) {
		const char* key = AeronConfigNode_MapKeyAt(root, i);
		size_t k;
		for (k = 0; k < sizeof keys / sizeof keys[0]; ++k)
			if (!strcmp(key, keys[k]))
				break;
		if (k == sizeof keys / sizeof keys[0]) {
			fprintf(stderr, "Unknown capture setting: %s\n", key);
			ok = 0;
		}
	}
	ok = ok && integer(yaml, "width", 64, 8192, &config->width) &&
		 integer(yaml, "height", 64, 8192, &config->height) &&
		 integer(yaml, "frames", 1, 4096, &config->frames) &&
		 integer(yaml, "reference_samples", 0, 256, &config->reference_samples) &&
		 integer(yaml, "quality", 0, 2, &config->quality) && number(yaml, "fps", 1, 1000, &config->fps) &&
		 number(yaml, "pan_degrees_per_second", -720, 720, &config->pan_speed) &&
		 number(yaml, "pan_direction_degrees", -360, 360, &config->pan_direction) &&
		 number(yaml, "shutter", 0, 1, &config->shutter);
	const char* output = AeronConfigFile_GetString(yaml, "output_dir", "");
	if (!copy_path(config->output_dir, sizeof config->output_dir, output)) {
		fprintf(stderr, "Invalid output_dir\n");
		ok = 0;
	}
	if (ok)
		ok = load_models(yaml, config) && load_effects(yaml, config) &&
			 load_benchmark(yaml, &config->benchmark) && load_lens_flare(yaml, &config->lens_flare) &&
			 load_suns(yaml, config) && load_game_scene(vfs, yaml, config) &&
			 load_volume_effects(yaml, config);
	config->vertical_fov_degrees = 60.0f;
	if (ok && AeronConfigFile_Has(yaml, "vertical_fov_degrees")) {
		double fov = 0;
		ok = number(yaml, "vertical_fov_degrees", 1, 170, &fov);
		config->vertical_fov_degrees = (float)fov;
	}
	if (ok && config->views > 1 &&
		(config->bloom_chart || config->bloom_enabled || config->reference_samples ||
		 config->game.temporal_mode != AERON_TEMPORAL_OFF)) {
		fprintf(stderr,
				"views above 1 needs reference_samples 0 and no bloom, bloom chart or temporal upscaling\n");
		ok = 0;
	}
	AeronConfigFile_Destroy(yaml);
	AeronVfs_Destroy(vfs);
	return ok;
}
