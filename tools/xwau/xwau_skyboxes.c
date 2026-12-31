#include "xwau_skyboxes.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "classic_radiance.h"
#include "util.h"
#include "xwau_clouds.h"
#include "xwau_config.h"
#include "xwau_cube_faces.h"
#include "xwau_hdr_cube.h"
#include "xwau_missions.h"

#define SKY_REGIONS 4
/* The game's limit on a hide or show list (XWA_ENV_BACKDROP_LIST_MAX). */
#define SKY_LIST_MAX 64
#define SKY_PI 3.14159265358979323846
/* Radiance in W/m^2/sr of a sky texel of 1, the environment's `intensity`.
 * XWA Upgrade's skyboxes are sRGB images with no unit. It sets how bright
 * the sky looks. */
#define SKY_RADIANCE 40.0f
/* The environment's diffuse_strength and specular_strength: how much the
 * sky lights the models, compared with how bright it is drawn. */
#define SKY_LIGHT_STRENGTH 0.5f
/* The game gives a mission's sun of intensity 1 this illuminance, in W/m^2. Keep
 * this equal to classic_lighting.illuminance in the game's remaster/config.yaml,
 * so that the sun of an HDR cube matches the suns of the other regions.
 * CLASSIC_ILLUMINANCE still has an older value of that setting. */
#define SKY_SUN_ILLUMINANCE 300.0f
/* The importer multiplies AmbientMin by this to get the ambient_fill in
 * W/m^2/sr. An AmbientMin of 1 is then as bright as a white surface that
 * faces a classic light of brightness 1. */
#define SKY_FILL_RADIANCE (CLASSIC_ILLUMINANCE / SKY_PI)
/* The importer limits the ambient_fill to this, in W/m^2/sr. A higher fill
 * would hide the light of the sky, and the models wouldn't take its colour.
 * Keep this equal to lighting.ambient_* in the game's remaster/config.yaml,
 * which lights the regions without an environment. */
#define SKY_FILL_MAX 3.0f

static const char* const kMissionDirs[] = { "Missions", "Melee", "Combat" };

/* The environment of the Death Star missions without [SkyBoxes]. It has no
 * sky and no directional light, so the light of the mission's backdrops
 * doesn't reach the inside of the Death Star. Its ambient fill is the one
 * the game uses where no environment gives one, so the Death Star keeps its
 * brightness. */
#define SKY_DEATH_STAR_ENVIRONMENT "openxwa.death_star"
#define SKY_DEATH_STAR_AMBIENT 5.9

/* Regions that have [Clouds] but no cube use this environment. It has no sky, no
 * cubes and no lights, so the region keeps the game's. */
#define SKY_NO_SKY_ENVIRONMENT "openxwa.no_sky"

/* The starfield images that the ddraw wrapper hides under a cube
 * (EffectsRenderer.cpp). */
static const uint16_t kStarfieldImages[][2] = {
	{ 6104, 0 }, { 6104, 5 }, { 6079, 2 }, { 6079, 3 }, { 6079, 4 }, { 6079, 5 }, { 6079, 6 }, { 6034, 3 },
	{ 6034, 4 }, { 6034, 5 }, { 6034, 6 }, { 6042, 1 }, { 6042, 2 }, { 6042, 3 }, { 6042, 4 }, { 6042, 5 },
	{ 6042, 6 }, { 6094, 1 }, { 6094, 2 }, { 6094, 3 }, { 6094, 4 }, { 6094, 5 }, { 6094, 6 }, { 6083, 2 },
	{ 6083, 3 }, { 6083, 5 }, { 6084, 1 }, { 6084, 2 }, { 6084, 4 }, { 6084, 6 },
};

/* ===== Rotation ========================================================= */

static void mat_mul(const double a[9], const double b[9], double out[9]) {
	for (int r = 0; r < 3; ++r)
		for (int c = 0; c < 3; ++c)
			out[r * 3 + c] = a[r * 3] * b[c] + a[r * 3 + 1] * b[3 + c] + a[r * 3 + 2] * b[6 + c];
}

/* Right-handed rotations by `degrees`, row-major, for column vectors. */
static void rot_axis(int axis, double degrees, double out[9]) {
	const double a = degrees * SKY_PI / 180.0, c = cos(a), s = sin(a);
	const double x[9] = { 1, 0, 0, 0, c, -s, 0, s, c };
	const double y[9] = { c, 0, s, 0, 1, 0, -s, 0, c };
	const double z[9] = { c, -s, 0, s, c, 0, 0, 0, 1 };
	memcpy(out, axis == 0 ? x : axis == 1 ? y : z, sizeof x);
}

void XwauSkyboxes_Rotation(const float xyz_degrees[3], bool overlay, float out_degrees[3]) {
	double rx[9], ry[9], rz[9], t[9], rot[9];
	rot_axis(0, xyz_degrees[0], rx);
	rot_axis(1, xyz_degrees[1], ry);
	rot_axis(2, xyz_degrees[2], rz);
	if (overlay) {
		mat_mul(rx, ry, t);
		mat_mul(t, rz, rot);
	} else {
		mat_mul(rz, ry, t);
		mat_mul(t, rx, rot);
	}
	/* Q = M Rot^T M, M = diag(1, 1, -1). */
	static const double m[3] = { 1.0, 1.0, -1.0 };
	double q[9];
	for (int r = 0; r < 3; ++r)
		for (int c = 0; c < 3; ++c)
			q[r * 3 + c] = m[r] * m[c] * rot[c * 3 + r];
	/* Q = Ry(yaw) Rx(pitch) Rz(roll): row 1 is (cos p sin r, cos p cos r,
	 * -sin p) and column 2 is (sin y cos p, -sin p, cos y cos p). */
	const double pitch = asin(fmax(-1.0, fmin(1.0, -q[5])));
	double yaw, roll;
	if (fabs(cos(pitch)) > 1e-6) {
		yaw = atan2(q[2], q[8]);
		roll = atan2(q[3], q[4]);
	} else {
		/* Pitch +-90: the roll folds into the yaw. */
		yaw = atan2(-q[6], q[0]);
		roll = 0.0;
	}
	const double angles[3] = { yaw, pitch, roll };
	for (int i = 0; i < 3; ++i) {
		const double d = angles[i] * 180.0 / SKY_PI;
		out_degrees[i] = fabs(d) < 1e-6 ? 0.0f : (float)d;
	}
}

/* ===== Reading [SkyBoxes] ================================================ */

typedef struct SkyFolder {
	char path[1024];   /* the folder found in the game folder */
	char key[128];     /* lower-case encoded name */
	bool sky, overlay; /* how the folder is used */
	bool hdr;          /* true for an HDR cube, which also sets `sun` */
	XwauHdrSun sun;
} SkyFolder;

/* Regions with the same settings share an environment. */
typedef struct SkySettings {
	size_t folder;
	float ambient_fill;
	long overlay;              /* overlay folder, or -1 */
	float overlay_rotation[3]; /* XWAU angles; 0 without an overlay */
	float light_strength;      /* used for diffuse_strength and specular_strength */
	float sun_intensity;       /* in W/m^2, or 0 to keep the mission's suns */
	bool sun_flare;
} SkySettings;

typedef struct SkyDefinition {
	SkySettings settings;
	char name[64];
} SkyDefinition;

typedef struct SkyRegion {
	long definition; /* -1: no cube */
	float rotation[3];
	bool overlay_without_sky;
	/* When has_cube_sun is set, the HDR cube's sun replaces the mission's suns.
	 * Like a mission's light, `cube_sun` is a colour multiplied by an
	 * intensity. */
	bool has_cube_sun;
	float cube_sun[3];
	float backdrop_light_scale;
	AeronEnvironmentFog fog; /* the region's [Clouds] */
} SkyRegion;

typedef struct SkyList {
	bool all;
	uint32_t images[SKY_LIST_MAX]; /* group << 16 | image */
	size_t count;
} SkyList;

typedef struct SkyMission {
	char key[256];   /* "missions/1b0m1fw.tie" */
	bool death_star; /* a Death Star mission without [SkyBoxes] */
	SkyRegion regions[SKY_REGIONS];
	SkyList disabled, enabled;
} SkyMission;

typedef struct SkyState {
	const char* game;
	const char* stock_game;
	SkyFolder* folders;
	size_t folder_count;
	SkyDefinition* definitions;
	size_t definition_count;
	SkyMission* missions;
	size_t mission_count;
	size_t death_star_count;
} SkyState;

/* The value of `key` read as std::stof reads it, or `fallback`. */
static float sky_float(const XwauLines* lines, const char* key, float fallback) {
	char value[128];
	float f;
	XwauLines_Value(lines, key, XWAU_RULES_CPP, value, sizeof value);
	return value[0] && Xwau_Stof(value, &f) ? f : fallback;
}

/* Whether the ddraw wrapper loads the cube folder `written`. */
static bool folder_loads(const char* game, const char* written, char* found, size_t cap) {
	char paths[6][XWAU_CUBE_FACE_PATH_MAX];
	return written[0] && Xwau_FindDir(game, written, found, cap) && XwauCubeFaces_Find(found, paths);
}

static bool list_has(const SkyList* list, uint32_t image) {
	for (size_t i = 0; i < list->count; ++i)
		if (list->images[i] == image)
			return true;
	return false;
}

static void list_add(SkyList* list, uint32_t image, const char* what, const char* base) {
	if (list_has(list, image))
		return;
	if (list->count == SKY_LIST_MAX) {
		ReportFatal(base, "[SkyBoxes]: %s has more than %d images, the most that the game takes", what,
					SKY_LIST_MAX);
		return;
	}
	list->images[list->count++] = image;
}

/* Reads DisabledBackdrops or EnabledBackdrops the way PopulateBackdropsMap
 * does. Tokens are separated by ';'. A token with '-' is an image, with each
 * side read by atoi. ALL or all means every image and ends the list. */
static void read_list(const XwauLines* lines, const char* key, const char* base, SkyList* out) {
	char value[2048];
	XwauLines_Value(lines, key, XWAU_RULES_CPP, value, sizeof value);
	for (char* token = value; token && *token;) {
		char* next = strchr(token, ';');
		if (next)
			*next++ = '\0';
		char* dash = strchr(token, '-');
		if (dash) {
			*dash = '\0';
			const int group = atoi(token);
			const int image = atoi(dash + 1);
			/* A number outside 0 to 65535 names no DAT image. */
			if (group >= 0 && group <= 0xFFFF && image >= 0 && image <= 0xFFFF)
				list_add(out, (uint32_t)group << 16 | (uint32_t)image, key, base);
		} else if (strcmp(token, "ALL") == 0 || strcmp(token, "all") == 0) {
			out->all = true;
			return;
		}
		/* XWAU ignores any other token. */
		token = next;
	}
}

/* Counts the mission keys that the ddraw wrapper reads but the importer
 * doesn't import. Keys that the wrapper doesn't read are ignored. */
static void report_unknown_keys(const XwauLines* lines) {
	static const char* const kPrefixes[] = { "AllRegions", "Region0", "Region1", "Region2", "Region3" };
	static const char* const kOthers[] = {
		"DisabledBackdrops",      "EnabledBackdrops",       "RenderMode",
		"HangarRotationX",        "HangarRotationY",        "HangarRotationZ",
		"HangarOverlayRotationX", "HangarOverlayRotationY", "HangarOverlayRotationZ"
	};
	for (size_t i = 0; i < lines->count; ++i) {
		char name[128];
		if (!Xwau_LineKey(lines->items[i], XWAU_RULES_CPP, name, sizeof name))
			continue;
		const char* other = NULL;
		for (size_t k = 0; !other && k < sizeof kOthers / sizeof kOthers[0]; ++k)
			if (Xwau_SameName(name, kOthers[k]))
				other = kOthers[k];
		/* The importer bakes its own reflection maps, at a fixed size. */
		for (size_t p = 0; !other && p < sizeof kPrefixes / sizeof kPrefixes[0]; ++p) {
			const size_t length = strlen(kPrefixes[p]);
			char prefix[16];
			if (strlen(name) < length)
				continue;
			snprintf(prefix, sizeof prefix, "%.*s", (int)length, name);
			if (!Xwau_SameName(prefix, kPrefixes[p]))
				continue;
			const char* key = NULL;
			if (Xwau_SameName(name + length, "ReflectionRes"))
				key = "ReflectionRes";
			else if (sky_float(lines, name, 1.0f) != 1.0f)
				key = Xwau_SameName(name + length, "IllumBoost")             ? "IllumBoost"
					  : Xwau_SameName(name + length, "HDRAmbientSaturation") ? "HDRAmbientSaturation"
																			 : NULL;
			if (key)
				ReportUnsupported("the [SkyBoxes] key %s%s", p == 0 ? "AllRegions" : "Region<N>", key);
			break;
		}
		if (other && (strcmp(other, "RenderMode") == 0 || strncmp(other, "Hangar", 6) == 0))
			ReportUnsupported("the [SkyBoxes] key %s", other);
	}
}

/* Return values of folder_index and definition_index that are not an index. */
enum { SKY_LEFT_OUT = -1, SKY_NO_MEMORY = -2 };

/* Whether a cube folder already has the name `key`. */
static bool folder_key_taken(const SkyState* st, const char* key) {
	for (size_t i = 0; i < st->folder_count; ++i)
		if (strcmp(st->folders[i].key, key) == 0)
			return true;
	return false;
}

/* Returns the index of the cube folder `found`, adds it when it is new, and
 * marks it as used for a sky or an overlay. The folder's name is the last
 * part of its path. If another folder already has that name, it gets _2,
 * _3 and so on. Environment names already use '.' for their own suffixes,
 * so the folder suffix uses '_'. A name that is too long makes the import
 * fail. */
static long folder_index(SkyState* st, const char* found, bool overlay, const char* base) {
	for (size_t i = 0; i < st->folder_count; ++i) {
		if (strcmp(st->folders[i].path, found) == 0) {
			st->folders[i].sky |= !overlay;
			st->folders[i].overlay |= overlay;
			return (long)i;
		}
	}
	const char* slash = strrchr(found, '/');
	const char* name = slash ? slash + 1 : found;
	char encoded[120], key[128];
	if (!Xwau_EncodeName(name, encoded, sizeof encoded)) {
		ReportFatal(base, "[SkyBoxes]: the cube folder name %s is too long", name);
		return SKY_LEFT_OUT;
	}
	snprintf(key, sizeof key, "%s", encoded);
	for (size_t n = 2; folder_key_taken(st, key); ++n)
		snprintf(key, sizeof key, "%s_%zu", encoded, n);
	if (!ArrayGrow((void**)&st->folders, st->folder_count, sizeof *st->folders))
		return SKY_NO_MEMORY;
	SkyFolder* f = &st->folders[st->folder_count];
	memset(f, 0, sizeof *f);
	snprintf(f->path, sizeof f->path, "%s", found);
	snprintf(f->key, sizeof f->key, "%s", key);
	f->sky = !overlay;
	f->overlay = overlay;
	char err[1400];
	const XwauHdrCube hdr = XwauHdrCube_Read(found, &f->sun, err, sizeof err);
	f->hdr = hdr == XWAU_HDR_CUBE_FOUND;
	if (hdr == XWAU_HDR_CUBE_BAD)
		Report(name, "the HDR cube is imported as an ordinary skybox, because %s", err);
	return (long)st->folder_count++;
}

static bool same_settings(const SkySettings* a, const SkySettings* b) {
	return a->folder == b->folder && a->ambient_fill == b->ambient_fill && a->overlay == b->overlay &&
		   memcmp(a->overlay_rotation, b->overlay_rotation, sizeof a->overlay_rotation) == 0 &&
		   a->light_strength == b->light_strength && a->sun_intensity == b->sun_intensity &&
		   a->sun_flare == b->sun_flare;
}

/* Returns the index of the environment with these settings, and adds it when it
 * is new. xwau_skyboxes.h explains the names. */
static long definition_index(SkyState* st, const SkySettings* settings, const char* base) {
	const size_t folder = settings->folder;
	const long overlay = settings->overlay;
	size_t same_name = 0;
	for (size_t i = 0; i < st->definition_count; ++i) {
		const SkySettings* other = &st->definitions[i].settings;
		if (other->folder != folder || other->overlay != overlay)
			continue;
		if (same_settings(other, settings))
			return (long)i;
		++same_name;
	}
	char base_name[300], name[64];
	snprintf(base_name, sizeof base_name, overlay < 0 ? "xwau.%s" : "xwau.%s.%s", st->folders[folder].key,
			 overlay < 0 ? "" : st->folders[overlay].key);
	const int length = same_name ? snprintf(name, sizeof name, "%s.%zu", base_name, same_name + 1)
								 : snprintf(name, sizeof name, "%s", base_name);
	if (length >= (int)sizeof name) {
		ReportFatal(base, "[SkyBoxes]: the environment name for %s is too long", st->folders[folder].path);
		return SKY_LEFT_OUT;
	}
	if (!ArrayGrow((void**)&st->definitions, st->definition_count, sizeof *st->definitions))
		return SKY_NO_MEMORY;
	SkyDefinition* d = &st->definitions[st->definition_count];
	d->settings = *settings;
	snprintf(d->name, sizeof d->name, "%s", name);
	return (long)st->definition_count++;
}

/* The flare keys apply to every cube, and the other keys only to HDR cubes. */
typedef struct SkyHdrKeys {
	float intensity, ambient_intensity, flare_size;
	bool sun_enabled, flare_enabled;
} SkyHdrKeys;

/* Reads the keys that start with `prefix`. A key that isn't set keeps the value
 * that `keys` already has. */
static void read_hdr_keys(const XwauLines* lines, const char* prefix, SkyHdrKeys* keys) {
	const struct {
		const char* name;
		float* value;
	} numbers[] = {
		{ "HDRIntensity", &keys->intensity },
		{ "HDRAmbientIntensity", &keys->ambient_intensity },
		{ "FlareSize", &keys->flare_size },
	};

	const struct {
		const char* name;
		bool* value;
	} switches[] = {
		{ "HDRSunEnabled", &keys->sun_enabled },
		{ "EnableFlare", &keys->flare_enabled },
	};

	char name[64];
	for (size_t i = 0; i < sizeof numbers / sizeof numbers[0]; ++i) {
		snprintf(name, sizeof name, "%s%s", prefix, numbers[i].name);
		const float value = sky_float(lines, name, *numbers[i].value);
		*numbers[i].value = isfinite(value) ? fmaxf(value, 0.0f) : *numbers[i].value;
	}
	for (size_t i = 0; i < sizeof switches / sizeof switches[0]; ++i) {
		long long value;
		snprintf(name, sizeof name, "%s%s", prefix, switches[i].name);
		if (XwauLines_Int(lines, XWAU_RULES_CPP, name, &value) == XWAU_VALUE_SET)
			*switches[i].value = value != 0;
	}
}

/* Limits `value` to what the game accepts, and reports it when it's too large. */
static float limit_value(float value, float limit, const char* what, const char* base) {
	if (value <= limit)
		return value;
	Report(base, "[SkyBoxes]: %s would be %g, so it is limited to %g", what, (double)value, (double)limit);
	return limit;
}

/* Converts the light and the sun of an HDR cube as the ddraw wrapper uses them
 * (PrimarySurface.cpp UpdateHDRSun), except for the ambient fill. */
static void read_hdr_light(const SkyState* st, const SkyHdrKeys* keys, const char* base,
						   SkySettings* settings, SkyRegion* region) {
	const XwauHdrSun* sun = &st->folders[settings->folder].sun;
	const float* c = sun->color;
	const float luminance = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
	/* XWAU divides light.dds by the luminance of the cube's sun, even when
	 * HDRSunEnabled is 0. Without a sun, it uses the values as they are. */
	const float scale = keys->intensity * SKY_SUN_ILLUMINANCE / (sun->present ? luminance : (float)SKY_PI);
	settings->light_strength = limit_value(scale * keys->ambient_intensity / SKY_RADIANCE,
										   AERON_ENV_MAX_CUBE_STRENGTH, "the light of an HDR cube", base);
	region->has_cube_sun = sun->present && keys->sun_enabled;
	if (region->has_cube_sun) {
		/* XWAU ignores AmbientMin here and adds a fixed ambient light, which
		 * makes the shadows too bright under a weak sun. The fill follows the
		 * brightness of the sun instead, so that the shadows are as dark as in
		 * the regions with a mission's sun. */
		settings->ambient_fill = SKY_FILL_MAX * fminf(keys->intensity, 1.0f);
		settings->sun_intensity = limit_value(scale * fmaxf(c[0], fmaxf(c[1], c[2])),
											  AERON_ENV_MAX_LIGHT_INTENSITY, "the sun of an HDR cube", base);
		settings->sun_flare = keys->flare_enabled && keys->flare_size > 0.0f;
		for (int i = 0; i < 3; ++i)
			region->cube_sun[i] = keys->intensity * c[i] / luminance;
	}
}

/* The AllRegions values that a region without its own cube uses. */
typedef struct SkyAllRegions {
	const char* found;         /* the cube folder, or NULL when it does not load */
	const char* overlay_found; /* the overlay folder, or NULL */
	float angles[3];           /* RotationX, Y and Z */
	float overlay_angles[3];   /* OverlayRotationX, Y and Z */
	SkyHdrKeys hdr;
} SkyAllRegions;

static void report_missing_folder(const char* written) {
	ReportRepeated("[SkyBoxes]: the cube folder %s is missing or doesn't have six faces, so it is "
				   "ignored, as in XWAU",
				   written);
}

/* Reads region `r`. The region uses its own cube folder when it loads,
 * otherwise the AllRegions one. The overlay follows the same rule. The
 * overlay angles are the region's when the region has its own cube, and the
 * AllRegions ones otherwise, as in PrimarySurface.cpp. Returns false when
 * out of memory. */
static bool read_region(SkyState* st, const XwauLines* lines, int r, const SkyAllRegions* all,
						const char* base, SkyRegion* region) {
	region->definition = -1;
	char key[16], written[512], found[1024], name[64];
	snprintf(key, sizeof key, "Region%d", r);
	XwauLines_Value(lines, key, XWAU_RULES_CPP, written, sizeof written);
	/* The wrapper ignores a folder that doesn't load. */
	const bool own = folder_loads(st->game, written, found, sizeof found);
	if (written[0] && !own)
		report_missing_folder(written);

	/* The wrapper tries the region's overlay only when Region<N> or
	 * Region<N>Illum is set. */
	char overlay[600], illum[600], own_overlay_found[1024];
	snprintf(name, sizeof name, "%sIllum", key);
	XwauLines_Value(lines, name, XWAU_RULES_CPP, illum, sizeof illum);
	snprintf(name, sizeof name, "%sOverlay", key);
	XwauLines_Value(lines, name, XWAU_RULES_CPP, overlay, sizeof overlay);
	if (!overlay[0] && written[0])
		snprintf(overlay, sizeof overlay, "%s_overlay", written);
	const bool own_overlay = (written[0] || illum[0]) &&
							 folder_loads(st->game, overlay, own_overlay_found, sizeof own_overlay_found);
	const char* overlay_found = own_overlay ? own_overlay_found : all->overlay_found;

	if (!own && !all->found) {
		region->overlay_without_sky = overlay_found != NULL;
		return true;
	}
	const long folder = folder_index(st, own ? found : all->found, false, base);
	if (folder < 0)
		return folder != SKY_NO_MEMORY;
	const bool hdr = st->folders[folder].hdr;
	const char* prefix = own ? key : "AllRegions";
	/* The importer doesn't convert these. Every ordinary sky lights the models
	 * with the same strength (SKY_LIGHT_STRENGTH), and with its own images
	 * instead of the Illum ones. XWAU ignores these keys for an HDR cube. */
	static const char* const kNotImported[] = { "Specular", "AmbientInt", "Illum" };
	for (size_t k = 0; !hdr && k < sizeof kNotImported / sizeof kNotImported[0]; ++k) {
		char value[600];
		snprintf(name, sizeof name, "%s%s", prefix, kNotImported[k]);
		XwauLines_Value(lines, name, XWAU_RULES_CPP, value, sizeof value);
		if (value[0])
			ReportUnsupported("the [SkyBoxes] key %s%s", own ? "Region<N>" : "AllRegions", kNotImported[k]);
	}
	snprintf(name, sizeof name, "%sAmbientMin", prefix);
	const float ambient_min = sky_float(lines, name, 0.01f);
	SkySettings settings = { .folder = (size_t)folder, .overlay = -1 };
	settings.light_strength = SKY_LIGHT_STRENGTH;
	settings.ambient_fill =
		ambient_min > 0.0f ? fminf(ambient_min * (float)SKY_FILL_RADIANCE, SKY_FILL_MAX) : 0.0f;
	for (int axis = 0; axis < 3; ++axis) {
		snprintf(name, sizeof name, "%sRotation%c", key, 'X' + axis);
		region->rotation[axis] = own ? sky_float(lines, name, 0.0f) : all->angles[axis];
	}
	for (int axis = 0; overlay_found && axis < 3; ++axis) {
		snprintf(name, sizeof name, "%sOverlayRotation%c", key, 'X' + axis);
		settings.overlay_rotation[axis] =
			own ? sky_float(lines, name, region->rotation[axis]) : all->overlay_angles[axis];
	}
	if (overlay_found && (settings.overlay = folder_index(st, overlay_found, true, base)) == SKY_NO_MEMORY)
		return false;
	SkyHdrKeys keys = all->hdr;
	if (own)
		read_hdr_keys(lines, key, &keys);
	if (hdr)
		read_hdr_light(st, &keys, base, &settings, region);
	if (keys.flare_size != 0.0f && keys.flare_size != 1.0f)
		ReportUnsupported("the [SkyBoxes] key FlareSize");
	if (!region->has_cube_sun && (!keys.flare_enabled || keys.flare_size == 0.0f))
		ReportUnsupported("the [SkyBoxes] keys EnableFlare and FlareSize for a mission's sun");
	const long definition = definition_index(st, &settings, base);
	if (definition == SKY_NO_MEMORY)
		return false;
	if (definition >= 0)
		region->definition = definition;
	return true;
}

/* Reads the [SkyBoxes] lines of mission `base` into the regions, hide list and
 * show list of `out`. Returns false when out of memory. */
static bool read_skyboxes(SkyState* st, const XwauLines* lines, const char* base, SkyMission* out) {
	report_unknown_keys(lines);
	read_list(lines, "DisabledBackdrops", base, &out->disabled);
	read_list(lines, "EnabledBackdrops", base, &out->enabled);

	char all_written[512], all_found[1024], overlay[600], overlay_found[1024];
	XwauLines_Value(lines, "AllRegions", XWAU_RULES_CPP, all_written, sizeof all_written);
	const bool all_loads = folder_loads(st->game, all_written, all_found, sizeof all_found);
	XwauLines_Value(lines, "AllRegionsOverlay", XWAU_RULES_CPP, overlay, sizeof overlay);
	if (!overlay[0] && all_written[0])
		snprintf(overlay, sizeof overlay, "%s_overlay", all_written);
	SkyAllRegions all = {
		.found = all_loads ? all_found : NULL,
		.overlay_found =
			folder_loads(st->game, overlay, overlay_found, sizeof overlay_found) ? overlay_found : NULL,
		.hdr = { .intensity = 1.0f,
				 .ambient_intensity = 1.0f,
				 .flare_size = 1.0f,
				 .sun_enabled = true,
				 .flare_enabled = true },
	};
	if (all_written[0] && !all_loads)
		report_missing_folder(all_written);
	read_hdr_keys(lines, "AllRegions", &all.hdr);
	for (int axis = 0; axis < 3; ++axis) {
		char name[64];
		snprintf(name, sizeof name, "AllRegionsRotation%c", 'X' + axis);
		all.angles[axis] = sky_float(lines, name, 0.0f);
		snprintf(name, sizeof name, "AllRegionsOverlayRotation%c", 'X' + axis);
		all.overlay_angles[axis] = sky_float(lines, name, all.angles[axis]);
	}
	bool ok = true;
	for (int r = 0; ok && r < SKY_REGIONS; ++r)
		ok = read_region(st, lines, r, &all, base, &out->regions[r]);
	return ok;
}

/* Reads the lights of the mission file `tie` and the [Clouds] lines into the
 * regions of `out`. Call it after read_skyboxes, because the sun of an HDR cube
 * changes the light of the clouds. Returns true when a region has clouds. */
static bool read_lights_and_clouds(const XwauLines* clouds, const char* tie, SkyMission* out) {
	bool has_clouds = false;
	size_t group_count = 0;
	XwauTieFlightGroup* groups = XwauTie_FlightGroups(tie, &group_count);
	for (int r = 0; r < SKY_REGIONS; ++r) {
		SkyRegion* region = &out->regions[r];
		XwauRegionLight light;
		XwauTie_RegionLight(groups, group_count, r, region->has_cube_sun ? region->cube_sun : NULL, &light);
		region->backdrop_light_scale = light.backdrop_scale;
		AeronEnvironmentFog fog;
		XwauClouds_Read(clouds, r, light.color, &fog);
		if (!fog.enabled)
			continue;
		/* Without a cube, the region uses SKY_NO_SKY_ENVIRONMENT, which keeps
		 * the lights of the backdrops. They must not light the inside of the
		 * Death Star (SKY_DEATH_STAR_ENVIRONMENT). */
		if (region->definition < 0 && XwauTie_MissionType(tie) == XWAU_TIE_MISSION_TYPE_DEATH_STAR) {
			ReportUnsupported("[Clouds] in a Death Star region without a skybox");
			continue;
		}
		XwauClouds_ReportKeys(clouds, r);
		region->fog = fog;
		has_clouds = true;
	}
	free(groups);
	return has_clouds;
}

/* Reads the [SkyBoxes] and [Clouds] sections of mission `dir`/`name`. Returns
 * false when out of memory. *found is false when the mission has no
 * [SkyBoxes] and no clouds. */
static bool read_mission(SkyState* st, const char* dir, const char* name, SkyMission* out, bool* found) {
	char base[256], rel[300], tie_rel[300], tie[1024], path[1024];
	*found = false;
	/* Leave out a mission that neither the mod nor the game has, before its
	   environments and folders are added. */
	if (!PathFormat(base, sizeof base, "%s/%s", dir, name) || !PathFormat(rel, sizeof rel, "%s.ini", base) ||
		!PathFormat(tie_rel, sizeof tie_rel, "%s.tie", base) ||
		(!Xwau_FindFile(st->game, tie_rel, tie, sizeof tie) &&
		 !Xwau_FindFile(st->stock_game, tie_rel, tie, sizeof tie)))
		return true;
	const char* ini = Xwau_FindFile(st->game, rel, path, sizeof path) ? path : NULL;
	XwauLines skyboxes = { 0 }, clouds = { 0 };
	bool ok = XwauLines_Read(ini, "SkyBoxes", XWAU_RULES_CPP, &skyboxes) &&
			  XwauLines_Read(ini, "Clouds", XWAU_RULES_CPP, &clouds);
	if (ok) {
		memset(out, 0, sizeof *out);
		char lower_dir[64];
		LowerCopy(lower_dir, sizeof lower_dir, dir);
		snprintf(out->key, sizeof out->key, "%s/%s.tie", lower_dir, name);
		for (int r = 0; r < SKY_REGIONS; ++r)
			out->regions[r].definition = -1;
		*found = skyboxes.count > 0;
		ok = !*found || read_skyboxes(st, &skyboxes, base, out);
	}
	if (ok && (*found || clouds.count > 0) && read_lights_and_clouds(&clouds, tie, out))
		*found = true;
	XwauLines_Free(&skyboxes);
	XwauLines_Free(&clouds);
	return ok;
}

static bool has_mission(const SkyState* st, const char* key) {
	for (size_t m = 0; m < st->mission_count; ++m)
		if (strcmp(st->missions[m].key, key) == 0)
			return true;
	return false;
}

/* Adds the Death Star missions of folder `dir` that the mod or the game has
 * and that have no [SkyBoxes]. The mod's .TIE is read when it has one.
 * Returns false when out of memory. */
static bool add_death_star_missions(SkyState* st, const char* dir) {
	const char* const installs[] = { st->game, st->stock_game };
	bool ok = true;
	for (size_t i = 0; ok && i < sizeof installs / sizeof installs[0]; ++i) {
		char folder[1024];
		if (!installs[i] || !Xwau_FindDir(installs[i], dir, folder, sizeof folder))
			continue;
		size_t count = 0;
		char** names = ListDir(folder, true, &count);
		for (size_t n = 0; ok && n < count; ++n) {
			if (!EndsWithNoCase(names[n], ".tie"))
				continue;
			char rel[300], tie[1024];
			SkyMission mission;
			memset(&mission, 0, sizeof mission);
			mission.death_star = true;
			char lower_dir[64], lower_name[256];
			LowerCopy(lower_dir, sizeof lower_dir, dir);
			LowerCopy(lower_name, sizeof lower_name, names[n]);
			snprintf(mission.key, sizeof mission.key, "%s/%s", lower_dir, lower_name);
			if (has_mission(st, mission.key) || !PathFormat(rel, sizeof rel, "%s/%s", dir, names[n]) ||
				(!Xwau_FindFile(st->game, rel, tie, sizeof tie) &&
				 !Xwau_FindFile(st->stock_game, rel, tie, sizeof tie)) ||
				XwauTie_MissionType(tie) != XWAU_TIE_MISSION_TYPE_DEATH_STAR)
				continue;
			ok = ArrayGrow((void**)&st->missions, st->mission_count, sizeof *st->missions);
			if (ok) {
				st->missions[st->mission_count++] = mission;
				++st->death_star_count;
			}
		}
		FreeList(names, count);
	}
	return ok;
}

/* ===== Writing =========================================================== */

static void write_images(TextBuffer* f, const char* key, const SkyList* const* lists, size_t list_count) {
	TextAppend(f, "          %s: [", key);
	size_t written = 0;
	for (size_t l = 0; l < list_count; ++l) {
		for (size_t i = 0; i < lists[l]->count; ++i) {
			if (written)
				TextAppend(f, "%s", written % 8 ? ", " : ",\n            ");
			TextAppend(f, "\"%u-%u\"", lists[l]->images[i] >> 16, lists[l]->images[i] & 0xFFFFu);
			++written;
		}
	}
	TextAppend(f, "]\n");
}

/* The hide list of a mission: the starfield images, then DisabledBackdrops. */
static void hide_list(const SkyMission* m, SkyList* out, const char* base) {
	memset(out, 0, sizeof *out);
	for (size_t i = 0; i < sizeof kStarfieldImages / sizeof kStarfieldImages[0]; ++i)
		list_add(out, (uint32_t)kStarfieldImages[i][0] << 16 | kStarfieldImages[i][1], "the hide list", base);
	for (size_t i = 0; i < m->disabled.count; ++i)
		list_add(out, m->disabled.images[i], "the hide list", base);
}

static void write_vec3(TextBuffer* f, const char* key, const double v[3]) {
	TextAppend(f, "        %s: [%.7g, %.7g, %.7g]\n", key, v[0], v[1], v[2]);
}

/* Writes the sun of an HDR cube. The sky image already shows it, so the game
 * doesn't draw it. */
static void write_sun(const SkySettings* settings, const XwauHdrSun* sun, TextBuffer* f) {
	const double brightest = fmax(sun->color[0], fmax(sun->color[1], sun->color[2]));
	/* The Z axis of XWAU's cube points the other way (xwau_cube_faces.h). */
	const double direction[3] = { sun->direction[0], sun->direction[1], -(double)sun->direction[2] };
	const double color[3] = { sun->color[0] / brightest, sun->color[1] / brightest,
							  sun->color[2] / brightest };
	const double radius = acos(fmax(1.0 - sun->solid_angle / (2.0 * SKY_PI), -1.0)) * 180.0 / SKY_PI;
	TextAppend(f, "    directional_lights:\n      - name: sun\n");
	write_vec3(f, "direction_cube", direction);
	write_vec3(f, "color_linear", color);
	TextAppend(f,
			   "        intensity: %.7g\n        primary: true\n        casts_shadows: true\n"
			   "        angular_radius_degrees: %.7g\n        lens_flare: %s\n        visual: none\n",
			   (double)settings->sun_intensity, fmax(0.01, fmin(radius, 5.0)),
			   settings->sun_flare ? "true" : "false");
}

/* Returns true when a region has clouds but no cube. */
static bool needs_no_sky_environment(const SkyState* st) {
	for (size_t m = 0; m < st->mission_count; ++m)
		for (int r = 0; r < SKY_REGIONS; ++r)
			if (st->missions[m].regions[r].definition < 0 && st->missions[m].regions[r].fog.enabled)
				return true;
	return false;
}

/* Writes the importer's environments into `f`, as entries of the
 * manifest's `environments` map. */
static void write_environments(const SkyState* st, TextBuffer* f) {
	if (st->death_star_count)
		TextAppend(f,
				   "  " SKY_DEATH_STAR_ENVIRONMENT ":\n"
				   "    intensity: 0\n"
				   "    ambient_fill: [%g, %g, %g]\n"
				   "    directional_lights: []\n",
				   SKY_DEATH_STAR_AMBIENT, SKY_DEATH_STAR_AMBIENT, SKY_DEATH_STAR_AMBIENT);
	if (needs_no_sky_environment(st))
		TextAppend(f,
				   "  " SKY_NO_SKY_ENVIRONMENT ":\n"
				   "    intensity: 0\n"
				   "    ambient_fill: [%g, %g, %g]\n",
				   (double)SKY_FILL_MAX, (double)SKY_FILL_MAX, (double)SKY_FILL_MAX);
	for (size_t i = 0; i < st->definition_count; ++i) {
		const SkySettings* d = &st->definitions[i].settings;
		const SkyFolder* folder = &st->folders[d->folder];
		const char* key = folder->key;
		const char* light = folder->hdr ? "/light" : "";
		TextAppend(f,
				   "  %s:\n"
				   "    intensity: %g\n"
				   "    radiance: \"flight/environments/xwau/%s/sky.ktx2\"\n"
				   "    diffuse: \"flight/environments/xwau/%s%s/diffuse.ktx2\"\n"
				   "    diffuse_strength: %g\n"
				   "    specular: \"flight/environments/xwau/%s%s/specular.ktx2\"\n"
				   "    specular_strength: %g\n"
				   "    ambient_fill: [%g, %g, %g]\n"
				   "    rotation_degrees: [0, 0, 0]\n",
				   st->definitions[i].name, (double)SKY_RADIANCE, key, key, light, (double)d->light_strength,
				   key, light, (double)d->light_strength, (double)d->ambient_fill, (double)d->ambient_fill,
				   (double)d->ambient_fill);
		if (d->sun_intensity > 0.0f)
			write_sun(d, &folder->sun, f);
		else
			TextAppend(f, "    directional_lights: []\n");
		if (d->overlay < 0)
			continue;
		TextAppend(f, "    overlay:\n      cube: \"flight/environments/xwau/%s/overlay.ktx2\"\n",
				   st->folders[d->overlay].key);
		if (d->overlay_rotation[0] != 0.0f || d->overlay_rotation[1] != 0.0f ||
			d->overlay_rotation[2] != 0.0f) {
			float degrees[3];
			XwauSkyboxes_Rotation(d->overlay_rotation, true, degrees);
			TextAppend(f, "      rotation_degrees: [%g, %g, %g]\n", (double)degrees[0], (double)degrees[1],
					   (double)degrees[2]);
		}
	}
}

/* Writes the importer's mission entries into `f`, as entries of the
 * manifest's `xwa.missions` map. */
static void write_missions(const SkyState* st, TextBuffer* f) {
	for (size_t m = 0; m < st->mission_count; ++m) {
		const SkyMission* mission = &st->missions[m];
		TextAppend(f, "    \"%s\":\n      regions:\n", mission->key);
		if (mission->death_star) {
			for (int r = 0; r < SKY_REGIONS; ++r)
				TextAppend(f, "        \"%d\": " SKY_DEATH_STAR_ENVIRONMENT "\n", r);
			continue;
		}
		SkyList hide;
		hide_list(mission, &hide, mission->key);
		for (int r = 0; r < SKY_REGIONS; ++r) {
			const SkyRegion* region = &mission->regions[r];
			if (region->definition < 0) {
				if (region->fog.enabled) {
					TextAppend(f, "        \"%d\":\n          environment: " SKY_NO_SKY_ENVIRONMENT "\n", r);
					XwauClouds_Write(&region->fog, f);
				} else
					TextAppend(f, "        \"%d\": none\n", r);
				continue;
			}
			TextAppend(f, "        \"%d\":\n          environment: %s\n", r,
					   st->definitions[region->definition].name);
			if (region->rotation[0] != 0.0f || region->rotation[1] != 0.0f || region->rotation[2] != 0.0f) {
				float degrees[3];
				XwauSkyboxes_Rotation(region->rotation, false, degrees);
				TextAppend(f, "          rotation_degrees: [%g, %g, %g]\n", (double)degrees[0],
						   (double)degrees[1], (double)degrees[2]);
			}
			TextAppend(f, "          backdrops: keep\n          backdrop_light_scale: %g\n",
					   (double)region->backdrop_light_scale);
			/* In XWAU, the backdrops don't add to the soft light of an HDR cube. */
			if (st->folders[st->definitions[region->definition].settings.folder].hdr)
				TextAppend(f, "          captured_lighting: false\n");
			if (region->has_cube_sun)
				TextAppend(f, "          backdrop_suns: replace\n");
			if (region->fog.enabled)
				XwauClouds_Write(&region->fog, f);
			/* EnabledBackdrops = ALL turns hiding off. */
			if (mission->enabled.all) {
				TextAppend(f, "          show_backdrops: all\n");
				continue;
			}
			if (mission->disabled.all) {
				TextAppend(f, "          hide_backdrops: all\n");
			} else {
				const SkyList* lists[] = { &hide };
				write_images(f, "hide_backdrops", lists, 1);
			}
			if (mission->enabled.count) {
				const SkyList* lists[] = { &mission->enabled };
				write_images(f, "show_backdrops", lists, 1);
			}
			TextAppend(f, "          hidden_backdrop_lights: remove\n");
		}
	}
}

/* ===== Updating the manifest ============================================ */

/* Writes the manifest `path` with the importer's `environments` and
 * `xwa.missions` entries. */
static bool write_manifest(const char* path, const char* environments, const char* missions) {
	TextBuffer text = { 0 };
	TextAppend(&text, "# Made by the OpenXWA mod importer.\n");
	TextAppend(&text, environments[0] ? "environments:\n%s" : "environments: {}\n%s", environments);
	TextAppend(&text, missions[0] ? "xwa:\n  missions:\n%s" : "xwa:\n  missions: {}\n%s", missions);
	const bool ok = !text.failed && text.text && WriteWholeFile(path, text.text, text.length);
	if (!ok)
		Report(path, text.failed ? "out of memory" : "cannot write");
	free(text.text);
	return ok;
}

static bool write_folders(const SkyState* st, const char* path) {
	FILE* f = fopen(path, "wb");
	if (!f) {
		Report(path, "cannot write");
		return false;
	}
	for (size_t i = 0; i < st->folder_count; ++i) {
		const SkyFolder* folder = &st->folders[i];
		if (folder->sky)
			fprintf(f, "%s\t%s\txwau.%s\tflight/environments/xwau/%s\n", folder->hdr ? "hdr_sky" : "sky",
					folder->path, folder->key, folder->key);
		if (folder->sky && folder->hdr)
			fprintf(f, "hdr_light\t%s\t-\tflight/environments/xwau/%s/light\n", folder->path, folder->key);
		if (folder->overlay)
			fprintf(f, "overlay\t%s\t-\tflight/environments/xwau/%s\n", folder->path, folder->key);
	}
	const bool ok = !ferror(f);
	if (fclose(f) != 0 || !ok) {
		Report(path, "cannot write");
		return false;
	}
	return true;
}

bool XwauSkyboxes_Write(const char* game, const char* stock_game, const char* manifest, const char* folders) {
	SkyState st = { .game = game, .stock_game = stock_game };
	bool ok = true;
	for (size_t d = 0; ok && d < sizeof kMissionDirs / sizeof kMissionDirs[0]; ++d) {
		XwauLines names;
		ok = XwauMissions_Names(game, kMissionDirs[d], &names);
		for (size_t n = 0; ok && n < names.count; ++n) {
			SkyMission mission;
			bool found = false;
			ok = read_mission(&st, kMissionDirs[d], names.items[n], &mission, &found);
			if (!ok || !found)
				continue;
			ok = ArrayGrow((void**)&st.missions, st.mission_count, sizeof *st.missions);
			if (ok)
				st.missions[st.mission_count++] = mission;
		}
		XwauLines_Free(&names);
	}
	for (size_t d = 0; ok && d < sizeof kMissionDirs / sizeof kMissionDirs[0]; ++d)
		ok = add_death_star_missions(&st, kMissionDirs[d]);
	size_t with_sky = 0, without = 0, overlays = 0, with_clouds = 0;
	for (size_t m = 0; m < st.mission_count; ++m) {
		if (st.missions[m].death_star)
			continue;
		for (int r = 0; r < SKY_REGIONS; ++r) {
			const SkyRegion* region = &st.missions[m].regions[r];
			with_sky += region->definition >= 0;
			without += region->definition < 0;
			with_clouds += region->fog.enabled;
			overlays += region->definition >= 0 && st.definitions[region->definition].settings.overlay >= 0;
			if (region->overlay_without_sky)
				ReportUnsupported("a [SkyBoxes] overlay in a region without a cube");
		}
	}
	if (!ok)
		Report(NULL, "out of memory (skyboxes)");
	TextBuffer environments = { 0 }, missions = { 0 };
	if (ok) {
		write_environments(&st, &environments);
		write_missions(&st, &missions);
		if (environments.failed || missions.failed) {
			Report(NULL, "out of memory (skyboxes)");
			ok = false;
		}
	}
	ok = ok &&
		 write_manifest(manifest, environments.text ? environments.text : "",
						missions.text ? missions.text : "") &&
		 write_folders(&st, folders);
	free(environments.text);
	free(missions.text);
	if (ok) {
		ReportDetail(
			NULL,
			"wrote %s: %zu missions, %zu regions with a sky and %zu without, %zu environments for %zu "
			"cube folders",
			manifest, st.mission_count - st.death_star_count, with_sky, without, st.definition_count,
			st.folder_count);
		if (st.death_star_count)
			ReportDetail(NULL,
						 "%zu Death Star missions use " SKY_DEATH_STAR_ENVIRONMENT
						 ", without the light of their backdrops",
						 st.death_star_count);
		if (overlays)
			ReportDetail(NULL, "%zu regions have an overlay", overlays);
		if (with_clouds)
			ReportDetail(NULL, "%zu regions have clouds", with_clouds);
	}
	free(st.folders);
	free(st.definitions);
	free(st.missions);
	return ok;
}
