/*
 * Tests the hook file rules that the XWAU readers reproduce (xwau_config.h),
 * the skin selection (xwau_skins.h), the skybox conversion (xwau_skyboxes.h),
 * the cloud conversion (xwau_clouds.h),
 * the model settings (xwau_craft.h), the text overrides (xwau_text.h), the
 * object type and craft type files (xwau_objects.h), the files copied into
 * the mod folder's game/ folder (xwau_game_files.h), the mission files
 * (xwau_mission_files.h), the flight settings (xwau_flight_settings.h), the
 * [mission_tie] lines (xwau_mission_tie.h), the model files (xwau_model.h)
 * and the sections of hook_weapon_lock. The inputs are fixed texts and
 * folders written to a scratch folder. The test is built with the tools as
 * xwau_rules_test. It prints each check and exits with a non-zero status
 * when a check fails.
 */

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aeron/byte_order.h"
#include "classic_radiance.h"
#include "envmap.h"
#include "opt.h"
#include "png_write.h"
#include "util.h"
#include "xwau_clouds.h"
#include "xwau_config.h"
#include "xwau_craft.h"
#include "xwau_cube_faces.h"
#include "xwau_flight_settings.h"
#include "xwau_game_files.h"
#include "xwau_gunner_seats.h"
#include "xwau_hangars.h"
#include "xwau_hdr_cube.h"
#include "xwau_hyperspace.h"
#include "xwau_mission_files.h"
#include "xwau_mission_sounds.h"
#include "xwau_mission_tie.h"
#include "xwau_missions.h"
#include "xwau_model.h"
#include "xwau_object_limits.h"
#include "xwau_objects.h"
#include "xwau_skins.h"
#include "xwau_skyboxes.h"
#include "xwau_sound_banks.h"
#include "xwau_stats_profiles.h"
#include "xwau_text.h"
#include "xwau_warhead_pools.h"
#include "xwau_weapon_lock.h"
#include "xwau_weapon_stats.h"

static int g_failures;

/* Names for the writers. Object types are named type_<n>. The other lists
   use the game's real names. */
static char g_objectTypeText[XWAU_GAME_OBJECT_TYPES][16];
static const char* g_objectTypeNames[XWAU_GAME_OBJECT_TYPES];
static const char* const kWarheads[] = { "space_bomb",         "heavy_rocket",     "missile",   "torpedo",
										 "advanced_missile",   "advanced_torpedo", "mag_pulse", "ion_pulse",
										 "advanced_mag_pulse", "cluster_bomb" };
static const char* const kGenus[] = { "fighter",  "transport", "utility", "freighter",
									  "starship", "platform",  NULL,      "projectile" };
static const char* const kFamily[] = {
	"craft", "weapon", "object", "debris", "sprite", "explosion", "scenery"
};
static const char* const kFlags[] = { "player_targetable",
									  "ai_targetable",
									  "nav_buoy",
									  "hardware_only",
									  NULL,
									  "single_mip",
									  NULL,
									  "static_object",
									  "animated_sprite",
									  "animation_loops",
									  "color_key_border",
									  "float_hardpoints",
									  "spins",
									  "collision_face_groups",
									  "color_key",
									  "alpha" };
static const char* const kCategories[] = { "fighter",
										   "light_transport",
										   "utility",
										   "container",
										   "heavy_transport",
										   "starship",
										   "station",
										   "weapon_emplacement",
										   "mine",
										   "satellite_buoy",
										   "droid" };
static const char* const kCategoryTexts[] = { "Fighter",
											  "Shuttle/Light Transport",
											  "Utility Craft",
											  "Container",
											  "Freighter/Heavy Transport",
											  "Starship",
											  "Station",
											  "Weapon emplacement",
											  "Mine",
											  "Satellite/Buoy",
											  "Droid" };
static const char* const kLaserKinds[] = { "none",   "laser_cannon",      "ion_cannon", NULL,
										   "turret", "long_range_turret", "slow_turret" };
static const char* const kHardpointKinds[] = { "none", "laser", "warhead" };
static const char* const kRanks[] = { "novice", "officer", "veteran", "ace", "top_ace", "super_ace" };
static const char* const kDifficulties[] = { "easy", "medium", "hard" };
static const char* const kReticleSlots[] = { NULL,
											 NULL,
											 NULL,
											 NULL,
											 NULL,
											 "laser",
											 "laser_in_range",
											 "warhead",
											 "warhead_lock",
											 "cannon_ready",
											 "cannon",
											 NULL,
											 NULL,
											 NULL,
											 NULL,
											 "threats.laser_mode.laser",
											 "threats.laser_mode.turret",
											 "threats.laser_mode.beam",
											 "threats.laser_mode.warhead",
											 "threats.warhead_mode.laser",
											 "threats.warhead_mode.turret",
											 "threats.warhead_mode.beam",
											 "threats.warhead_mode.warhead" };
static const char* const kWeaponGroups[] = { "rebel_laser",          "rebel_laser_turbo", "imperial_laser",
											 "imperial_laser_turbo", "ion_cannon",        "ion_cannon_turbo",
											 "turbolaser_red",       "turbolaser_green",  "turbolaser_ion",
											 "custom_weapon" };
static const char* const kHudAreas[] = {
	"left_sensor",       "right_sensor",      "shields",        "beam",
	"target_and_lasers", "left_text_box",     "right_text_box", "top_left",
	"top_right",         "text_radio_system", "text_command"
};
static const char* kScreenSources[57];
static XwauNames g_names;
static const uint16_t kStockHullIcons[] = { 0, 100, 200, 300 };
static const uint8_t kStockHardpointKinds[40] = { 0, 1, 1, 1 };
/* The stock projectile tables of the tests. The fake exe holds them too. */
static const XwauProjectileTables kStockProjectiles = {
	.lifetime_seconds = { 1, 1, 1, 1, 1, 2, 40, 25, 3, 3 },
	.lifetime_fractions = { 0, 0x8000, 0, 0x8000, 0x8000 },
};
/* The stock formations of the tests are all 0, as the fake exe's are. */
static const int16_t kStockFormationPositions[3][XWAU_GAME_FORMATIONS * XWAU_GAME_FORMATION_SLOTS];
static const int16_t kStockFormationDivisors[XWAU_GAME_FORMATIONS];
static XwauStockValues g_stock = {
	.hull_icons = kStockHullIcons,
	.hull_icon_count = 4,
	.map_icons = kStockHullIcons,
	.map_icon_count = 4,
	.hardpoint_kinds = kStockHardpointKinds,
	.hardpoint_kind_count = 40,
	.projectiles = &kStockProjectiles,
	.formation_positions = { kStockFormationPositions[0], kStockFormationPositions[1],
							 kStockFormationPositions[2] },
	.formation_divisors = kStockFormationDivisors,
};

static XwauNameList list_of(const char* const* names, size_t count) {
	return (XwauNameList) { names, 0, (int)count };
}

static void init_names(void) {
	for (int t = 0; t < XWAU_GAME_OBJECT_TYPES; ++t) {
		snprintf(g_objectTypeText[t], sizeof g_objectTypeText[t], "type_%d", t);
		g_objectTypeNames[t] = g_objectTypeText[t];
	}
	for (int i = 0; i < 57; ++i)
		kScreenSources[i] = i >= 27 && i <= 29 ? NULL : "screen";
	g_names = (XwauNames) {
		.object_types = { g_objectTypeNames, 0, XWAU_GAME_OBJECT_TYPES },
		.weapon_types = { g_objectTypeNames + 280, 280, 28 },
		.warheads = { kWarheads, 1, sizeof kWarheads / sizeof kWarheads[0] },
		.genus = list_of(kGenus, sizeof kGenus / sizeof kGenus[0]),
		.family = list_of(kFamily, sizeof kFamily / sizeof kFamily[0]),
		.object_type_flags = list_of(kFlags, sizeof kFlags / sizeof kFlags[0]),
		.settable_object_type_flags = 0x0001 | 0x0002 | 0x0004 | 0x0080 | 0x0800 | 0x1000 | 0x2000,
		.ship_list_categories = list_of(kCategories, sizeof kCategories / sizeof kCategories[0]),
		.ship_list_category_texts = list_of(kCategoryTexts, sizeof kCategoryTexts / sizeof kCategoryTexts[0]),
		.laser_kinds = list_of(kLaserKinds, sizeof kLaserKinds / sizeof kLaserKinds[0]),
		.hardpoint_kinds = list_of(kHardpointKinds, sizeof kHardpointKinds / sizeof kHardpointKinds[0]),
		.ranks = list_of(kRanks, sizeof kRanks / sizeof kRanks[0]),
		.difficulties = list_of(kDifficulties, sizeof kDifficulties / sizeof kDifficulties[0]),
		.reticle_slots = list_of(kReticleSlots, sizeof kReticleSlots / sizeof kReticleSlots[0]),
		.sound_weapon_groups = list_of(kWeaponGroups, sizeof kWeaponGroups / sizeof kWeaponGroups[0]),
		.screen_sources = { kScreenSources, 0, 57 },
		.hud_areas = list_of(kHudAreas, sizeof kHudAreas / sizeof kHudAreas[0]),
	};
}

/* How many design pixels make one 640x480 unit in the importer's frontend
   files. */
static const int kDesignScale[2] = { 4, 3 };

static void check(int ok, const char* what) {
	printf("%s %s\n", ok ? "ok" : "FAILED", what);
	g_failures += !ok;
}

static void write_file(const char* path, const char* text) {
	FILE* f = fopen(path, "wb");
	if (f) {
		fputs(text, f);
		fclose(f);
	}
}

/* ---- Rules ------------------------------------------------------------------ */

static void test_rules(const char* scratch) {
	long long v = 0;
	check(Xwau_Stoi(" -12x", &v) && v == -12, "stoi: sign and digits up to another character");
	check(!Xwau_Stoi("x1", &v) && !Xwau_Stoi("99999999999", &v), "stoi: no digits, or out of range");
	check(Xwau_StoiAuto("0x1F", &v) && v == 31 && Xwau_StoiAuto("010", &v) && v == 8 &&
			  Xwau_StoiAuto("08", &v) && v == 0,
		  "stoi(text, 0, 0): hexadecimal, octal");

	XwauLines tokens;
	Xwau_Tokenize(" 1, ;2 ;,,3", XWAU_RULES_CPP, &tokens);
	check(tokens.count == 4 && strcmp(tokens.items[1], "") == 0 && strcmp(tokens.items[2], "2") == 0 &&
			  strcmp(tokens.items[3], "3") == 0,
		  "C++ tokens: a token of spaces is kept as an empty one, and empty text between separators is "
		  "skipped");
	XwauLines_Free(&tokens);
	Xwau_Tokenize("Ace;", XWAU_RULES_CS, &tokens);
	check(tokens.count == 2 && tokens.items[1][0] == 0, "C# tokens: empty ones kept");
	XwauLines_Free(&tokens);

	char encoded[64];
	check(Xwau_EncodeName("Con-L+K", encoded, sizeof encoded) && strcmp(encoded, "con.2dl.2bk") == 0,
		  "names encoded as tags");

	char path[1024], value[64];
	snprintf(path, sizeof path, "%s/rules.ini", scratch);
	write_file(path, "; comment\n[CockpitPov;]\nCockpitPovX = 1\n[cockpitpov]\n  CockpitPovX=2  \n"
					 "cockpitpovx = 3\n[Other]\nCockpitPovX = 4\n");
	XwauLines lines;
	XwauLines_Read(path, "CockpitPov", XWAU_RULES_CPP, &lines);
	XwauLines_Value(&lines, "COCKPITPOVX", XWAU_RULES_CPP, value, sizeof value);
	check(lines.count == 2 && strcmp(value, "2") == 0,
		  "section names match whole and in any case ([CockpitPov;] differs), and the first key wins");
	XwauLines_Free(&lines);

	snprintf(path, sizeof path, "%s/cs.txt", scratch);
	write_file(path, "\xa0Opt\x85=\xa0"
					 "Ace\xa0\rB = 1\r\nC = 2");
	XwauLines_Read(path, "", XWAU_RULES_CS, &lines);
	XwauLines_Value(&lines, "opt", XWAU_RULES_CS, value, sizeof value);
	check(lines.count == 3 && strcmp(value, "Ace") == 0, "C#: U+0085 and U+00A0 trimmed, lines end at CR");
	XwauLines_Free(&lines);
	XwauLines_Read(path, "", XWAU_RULES_CPP, &lines);
	check(lines.count == 2, "C++: lines end at LF only");
	XwauLines_Free(&lines);
}

/* ---- Sections ----------------------------------------------------------------- */

static void test_sections(const char* scratch) {
	char game[1024], path[1300];
	snprintf(game, sizeof game, "%s/sec_game", scratch);
	snprintf(path, sizeof path, "%s/FlightModels/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels/Awing.ini", game);
	write_file(path, "[WarheadLock]\nLockTime = 300\nlocktime = 400\nBad = x1\nBig = 99999999999\n"
					 "Ratio = 1.5f\nOther = 2\n[Shield]\nRate = 3\n");
	XwauSection s;
	check(XwauSection_ReadModel(game, "Awing", "WarheadLock", XWAU_RULES_CPP, &s) && s.lines.count == 6 &&
			  strstr(s.source, "Awing.ini [WarheadLock]"),
		  "sections: a model's section comes from its .ini without a .txt file");
	long long v = 0;
	float f = 0.0f;
	check(XwauSection_Int(&s, "LOCKTIME", &v) == XWAU_VALUE_SET && v == 300,
		  "sections: the first line of a key wins, in any case");
	check(XwauSection_Int(&s, "Bad", &v) == XWAU_VALUE_BAD &&
			  XwauSection_Int(&s, "Big", &v) == XWAU_VALUE_BAD &&
			  XwauSection_Int(&s, "None", &v) == XWAU_VALUE_MISSING && XwauSection_IntOr(&s, "Bad", 7) == 7,
		  "sections: a value that isn't an int is bad, and a missing key is missing");
	check(XwauSection_Float(&s, "Ratio", &f) == XWAU_VALUE_SET && f == 1.5f, "sections: floats as std::stof");
	char key[64];
	check(XwauSection_KeyAt(&s, 0, key, sizeof key) && strcmp(key, "LockTime") == 0 &&
			  !XwauSection_KeyAt(&s, 1, key, sizeof key),
		  "sections: a key that an earlier line has isn't listed again");
	XwauSection_Free(&s);
	snprintf(path, sizeof path, "%s/FlightModels/AwingWarheadLock.txt", game);
	write_file(path, "; comment\nLockTime = 500\n");
	check(XwauSection_ReadModel(game, "awing", "WarheadLock", XWAU_RULES_CPP, &s) &&
			  XwauSection_IntOr(&s, "LockTime", 0) == 500 && strstr(s.source, "AwingWarheadLock.txt"),
		  "sections: the model's .txt file wins over its .ini");
	XwauSection_Free(&s);
	snprintf(path, sizeof path, "%s/FlightModels/default.ini", game);
	write_file(path, "[Jamming]\nA = 1\n");
	check(XwauSection_ReadGlobal(game, "Jamming", XWAU_RULES_CPP, &s) && XwauSection_IntOr(&s, "a", 0) == 1,
		  "sections: a global section comes from default.ini");
	XwauSection_Free(&s);
	snprintf(path, sizeof path, "%s/FlightModels/Missions/m1.ini", game);
	write_file(path, "[Objects]\nB = 2\n");
	check(XwauSection_ReadMission(game, "FlightModels/Missions/m1", "Objects", XWAU_RULES_CPP, &s) &&
			  XwauSection_IntOr(&s, "B", 0) == 2,
		  "sections: a mission's section comes from its .ini");
	XwauSection_Free(&s);
	snprintf(path, sizeof path, "%s/Hooks.ini", game);
	write_file(path, "[hook_x]\nC = 3\n");
	check(XwauSection_ReadHook(game, "hook_x", &s) && XwauSection_IntOr(&s, "C", 0) == 3 &&
			  strstr(s.source, "Hooks.ini [hook_x]"),
		  "sections: a hook's settings come from Hooks.ini without its .cfg file");
	XwauSection_Free(&s);
	snprintf(path, sizeof path, "%s/hook_x.cfg", game);
	write_file(path, "C = 4\n");
	check(XwauSection_ReadHook(game, "hook_x", &s) && XwauSection_IntOr(&s, "C", 0) == 4,
		  "sections: a hook's .cfg file wins over Hooks.ini");
	XwauSection_Free(&s);
	check(XwauSection_ReadModel(game, "Missing", "X", XWAU_RULES_CPP, &s) && !s.lines.count && !s.source[0],
		  "sections: no files give no lines");
	XwauSection_Free(&s);

	snprintf(path, sizeof path, "%s/hook_x.dll", game);
	write_file(path, "MZ FeatureA");
	check(Xwau_DllHasText(game, "HOOK_X.dll", "FeatureA") &&
			  !Xwau_DllHasText(game, "hook_x.dll", "FeatureB") &&
			  !Xwau_DllHasText(game, "hook_y.dll", "FeatureA"),
		  "hooks: a DLL's feature is found from its strings, and a missing DLL has none");
	Xwau_SetFolderCache(true);
	check(Xwau_DllHasText(game, "hook_x.dll", "FeatureA") && Xwau_DllHasText(game, "hook_x.dll", "Feature") &&
			  !Xwau_DllHasText(game, "hook_x.dll", "FeatureB"),
		  "hooks: the folder cache keeps the DLL for the next checks");
	Xwau_SetFolderCache(false);
}

/* ---- Skins ------------------------------------------------------------------ */

/* A test case: the global skin lines, the OPT's skins, its state count and
 * the expected default markings. In `skins`, "" puts a file directly in the
 * skin folder, and a NULL first entry means no skin folder. In `expected`,
 * NULL means unskinned, and nothing is expected when there is no variant. */
typedef struct Case {
	const char* what;
	const char* lines;
	const char* model;
	const char* const skins[8];
	int states;
	int markings; /* expected count, -1 for no variant */
	const char* const expected[8];
} Case;

#define DEFAULTS { "", "default_0", "default_1", "default_2", "default_3", "ace", "jake", NULL }

static const Case kCases[] = {
	{ "Default_i fallback",
	  "",
	  "Awing",
	  DEFAULTS,
	  1,
	  4,
	  { "default_0", "default_1", "default_2", "default_3" } },
	{ "Default when Default_i is missing",
	  "",
	  "Opt",
	  { "default", "default_0" },
	  2,
	  2,
	  { "default_0", "State 1 + default" } },
	{ "base + fgc",
	  "Awing = Ace\nAwing_fgc_1 = Jake\n",
	  "Awing",
	  DEFAULTS,
	  1,
	  4,
	  { "ace", "ace + jake", "ace", "ace" } },
	{ "fgc alone",
	  "Awing_fgc_0 = Ace\n",
	  "Awing",
	  DEFAULTS,
	  1,
	  4,
	  { "ace", "default_1", "default_2", "default_3" } },
	{ "count from fgc",
	  "Opt_fgc_5 = Ace\n",
	  "Opt",
	  { "ace" },
	  1,
	  6,
	  { NULL, NULL, NULL, NULL, NULL, "ace" } },
	{ "count from states",
	  "Opt = Ace\n",
	  "Opt",
	  { "ace" },
	  3,
	  3,
	  { "ace", "State 1 + ace", "State 2 + ace" } },
	{ "count from Default_N",
	  "",
	  "Opt",
	  { "default_6" },
	  1,
	  7,
	  { NULL, NULL, NULL, NULL, NULL, NULL, "default_6" } },
	{ "only fgc lines skin", "Opt_fgc_1 = Ace\n", "Opt", { "ace" }, 1, 2, { NULL, "ace" } },
	{ "no skin folder", "Opt = Ace\n", "Opt", { NULL }, 1, -1, { NULL } },
	{ "no skin exists", "Opt = Ace\n", "Opt", { "readme" }, 1, -1, { NULL } },
	{ "nothing selects a skin", "", "Opt", { "ace" }, 1, -1, { NULL } },
	{ "missing skins dropped", "Opt = Ace, Gone\n", "Opt", { "ace" }, 1, 1, { "ace" } },
	{ "an empty list is unskinned", "Opt = Gone\n", "Opt", { "ace" }, 1, -1, { NULL } },
	{ "an empty token keeps the list", "Opt_fgc_0 = Gone;\n", "Opt", { "default_0" }, 1, -1, { NULL } },
	{ "opacity",
	  "Opt = Ace-50, Jake-150, Ace-x, Jake-100, Ace-+7, Jake- 20\n",
	  "Opt",
	  { "ace", "jake" },
	  1,
	  1,
	  { "ace 50% + jake + ace + jake + ace 7% + jake 20%" } },
	{ "opacity overflow", "Opt = Ace-99999999999\n", "Opt", { "ace" }, 1, 1, { "ace" } },
	{ "case-insensitive keys",
	  "XWING = Ace\nxwing_FGC_1 = Jake\n",
	  "Xwing",
	  DEFAULTS,
	  1,
	  4,
	  { "ace", "ace + jake", "ace", "ace" } },
	{ "the first key wins", "Opt = Ace\nOPT = Jake\n", "Opt", { "ace", "jake" }, 1, 1, { "ace" } },
	{ "state", "Opt_fgc_3 = Ace\n", "Opt", { "ace" }, 2, 4, { NULL, NULL, NULL, "ace" } },
};

static void test_skins(const char* scratch) {
	for (size_t c = 0; c < sizeof kCases / sizeof kCases[0]; ++c) {
		const Case* k = &kCases[c];
		char root[1024], dir[1100], path[1300];
		snprintf(root, sizeof root, "%s/skins%zu", scratch, c);
		snprintf(dir, sizeof dir, "%s/FlightModels", root);
		MakeDirs(dir);
		snprintf(path, sizeof path, "%s/Skins.txt", dir);
		write_file(path, k->lines);
		for (size_t s = 0; s < 8 && k->skins[s]; ++s) {
			if (!k->skins[s][0]) {
				snprintf(path, sizeof path, "%s/Skins/%s", dir, k->model);
				MakeDirs(path);
				snprintf(path, sizeof path, "%s/Skins/%s/readme.txt", dir, k->model);
			} else if (strcmp(k->skins[s], "readme") == 0) {
				snprintf(path, sizeof path, "%s/Skins/%s/empty", dir, k->model);
				MakeDirs(path);
				continue;
			} else {
				snprintf(path, sizeof path, "%s/Skins/%s/%s", dir, k->model, k->skins[s]);
				MakeDirs(path);
				snprintf(path, sizeof path, "%s/Skins/%s/%s/a.txt", dir, k->model, k->skins[s]);
			}
			write_file(path, "x");
		}
		XwauMissions* missions = XwauMissions_Load(root, false);
		/* An OPT with one face group that has `states` states and no texture. */
		opt_face_group_t group = { 0 };
		group.state_count = k->states;
		opt_lod_t lod = { 0 };
		opt_mesh_t mesh = { 0 };
		lod.group_count = 1;
		lod.groups = &group;
		mesh.lod_count = 1;
		mesh.lods = &lod;
		opt_file_t opt = { 0 };
		opt.mesh_count = 1;
		opt.meshes = &mesh;
		XwauSkins skins;
		int ok = missions && XwauSkins_Resolve(root, missions, k->model, &opt, "test", &skins);
		if (ok && k->markings < 0) {
			ok = skins.skins.variant_count == 0;
		} else if (ok) {
			/* Compare the default markings. Unskinned values are NULL. */
			ok = skins.skins.markings_count == (size_t)k->markings;
			for (int i = 0; ok && i < k->markings; ++i) {
				const char* got = skins.markings[i];
				ok = got && k->expected[i] ? strcmp(got, k->expected[i]) == 0 : !got && !k->expected[i];
			}
		}
		check(ok, k->what);
		XwauSkins_Free(&skins);
		XwauMissions_Free(missions);
	}
}

/* ---- Skyboxes ---------------------------------------------------------------- */

static void mat_mul(const double a[9], const double b[9], double out[9]) {
	for (int r = 0; r < 3; ++r)
		for (int c = 0; c < 3; ++c)
			out[r * 3 + c] = a[r * 3] * b[c] + a[r * 3 + 1] * b[3 + c] + a[r * 3 + 2] * b[6 + c];
}

static void rotation(int axis, double degrees, double out[9]) {
	const double a = degrees * 3.14159265358979323846 / 180.0, c = cos(a), s = sin(a);
	const double m[3][9] = { { 1, 0, 0, 0, c, -s, 0, s, c },
							 { c, 0, s, 0, 1, 0, -s, 0, c },
							 { c, -s, 0, s, c, 0, 0, 0, 1 } };
	memcpy(out, m[axis], sizeof m[axis]);
}

/* The converted [yaw, pitch, roll] must give XWAU's M Rot^T M as
 * Ry(yaw) Rx(pitch) Rz(roll), with Rot = Rz Ry Rx for a sky and Rx Ry Rz for
 * an overlay (xwau_skyboxes_plan.md, 4.2). */
static void test_skybox_rotation(void) {
	uint32_t seed = 7;
	double worst = 0.0;
	for (int i = 0; i < 2000; ++i) {
		float xyz[3];
		for (int k = 0; k < 3; ++k) {
			seed = seed * 1664525u + 1013904223u;
			xyz[k] = (float)(seed >> 8) / (float)(1u << 24) * 720.0f - 360.0f;
		}
		if (i < 4) /* pitch +-90 */
			xyz[0] = i < 2 ? 90.0f : -90.0f;
		const bool overlay = i % 2 != 0;
		double rx[9], ry[9], rz[9], t[9], rot[9];
		rotation(0, xyz[0], rx);
		rotation(1, xyz[1], ry);
		rotation(2, xyz[2], rz);
		mat_mul(overlay ? rx : rz, ry, t);
		mat_mul(t, overlay ? rz : rx, rot);
		const double m[3] = { 1.0, 1.0, -1.0 };
		float ypr[3];
		XwauSkyboxes_Rotation(xyz, overlay, ypr);
		double y[9], x[9], z[9], q[9];
		rotation(1, ypr[0], y);
		rotation(0, ypr[1], x);
		rotation(2, ypr[2], z);
		mat_mul(y, x, t);
		mat_mul(t, z, q);
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				worst = fmax(worst, fabs(q[r * 3 + c] - m[r] * m[c] * rot[c * 3 + r]));
	}
	printf("skybox rotation: largest difference %.3g\n", worst);
	check(worst < 1e-4, "skybox rotations give XWAU's cube orientation");
}

/* Whether `text` occurs in the mission entry that starts at `entry` and ends
 * at `next`. */
static bool in_entry(const char* entry, const char* next, const char* text) {
	const char* found = strstr(entry, text);
	return found && found < next;
}

static void make_cube_folder(const char* root, const char* name, int files) {
	char dir[1200], path[1400];
	snprintf(dir, sizeof dir, "%s/Effects/CubeMaps/%s", root, name);
	MakeDirs(dir);
	for (int f = 0; f < files; ++f) {
		snprintf(path, sizeof path, "%s/%s.%d.jpg", dir, name, f);
		write_file(path, "");
	}
}

/* Reads a cube folder of random faces, and checks that OpenXWA's cube read
 * at a direction d gives XWAU's cube read at M d, with M = diag(1, 1, -1). */
static void test_cube_faces(const char* scratch) {
	enum { SIZE = 16, DIRECTIONS = 4096 };

	char dir[1200], path[1400];
	snprintf(dir, sizeof dir, "%s/cube_faces", scratch);
	MakeDirs(dir);
	uint32_t seed = 1;
	uint8_t* xwau[6];
	EnvCube expected, converted;
	bool ok = envmap_cube_alloc(&expected, SIZE, 1) && envmap_cube_alloc(&converted, SIZE, 1);
	for (int face = 0; face < 6; ++face) {
		xwau[face] = (uint8_t*)malloc(SIZE * SIZE * 4);
		for (int i = 0; i < SIZE * SIZE * 4; ++i) {
			seed = seed * 1664525u + 1013904223u;
			xwau[face][i] = i % 4 == 3 ? 255 : (uint8_t)(seed >> 24);
		}
		for (int i = 0; ok && i < SIZE * SIZE; ++i)
			for (int c = 0; c < 3; ++c)
				expected.faces[0][face][i * 3 + c] = xwau[face][i * 4 + c] / 255.0f;
		snprintf(path, sizeof path, "%s/sky_%d.png", dir, face);
		write_png_rgba(path, SIZE, SIZE, xwau[face]);
	}
	XwauCubeFaces faces;
	char err[512] = "";
	ok = ok && XwauCubeFaces_Read(dir, &faces, err, sizeof err) && faces.size == SIZE;
	for (int face = 0; ok && face < 6; ++face)
		for (int i = 0; i < SIZE * SIZE; ++i)
			for (int c = 0; c < 3; ++c)
				converted.faces[0][face][i * 3 + c] = faces.rgba[face][i * 4 + c] / 255.0f;
	double worst = 0.0;
	int different = 0;
	for (int i = 0; ok && i < DIRECTIONS; ++i) {
		float d[3];
		for (int k = 0; k < 3; ++k) {
			seed = seed * 1664525u + 1013904223u;
			d[k] = (float)(seed >> 8) / (float)(1u << 23) - 1.0f;
		}
		const float m[3] = { d[0], d[1], -d[2] };
		float a[3], b[3], c[3];
		envmap_sample(&converted, d, 0.0f, a);
		envmap_sample(&expected, m, 0.0f, b);
		envmap_sample(&expected, d, 0.0f, c);
		for (int k = 0; k < 3; ++k) {
			worst = fmax(worst, fabs((double)a[k] - b[k]));
			different += fabsf(a[k] - c[k]) > 1e-3f;
		}
	}
	/* The cube must not look the same from d and from M d, or the check
	   would prove nothing. */
	check(ok && worst <= 1e-5 && different > 0, "cube faces: XWAU's faces are renamed and mirrored");
	if (ok)
		XwauCubeFaces_Free(&faces);

	/* A seventh file whose name has no digit before its last '.', such as
	   TFTC's Coruscant-Twilight.2.sun.jpg, has key 0. Face 0 comes first in
	   name order, so ddraw ignores it. */
	snprintf(path, sizeof path, "%s/sky_2.sun.png", dir);
	write_png_rgba(path, SIZE, SIZE, xwau[2]);
	ok = XwauCubeFaces_Read(dir, &faces, err, sizeof err);
	check(ok, "cube faces: an extra file with key 0 after face 0 is ignored, as ddraw does");
	if (ok)
		XwauCubeFaces_Free(&faces);
	remove(path);

	snprintf(path, sizeof path, "%s/sky_5.png", dir);
	remove(path);
	check(!XwauCubeFaces_Read(dir, &faces, err, sizeof err) && strstr(err, "six faces"),
		  "cube faces: a folder without six faces is rejected");
	write_png_rgba(path, SIZE, SIZE, xwau[5]);
	snprintf(path, sizeof path, "%s/sky_4.png", dir);
	char other[1400];
	snprintf(other, sizeof other, "%s/sky.png", dir);
	rename(path, other);
	check(!XwauCubeFaces_Read(dir, &faces, err, sizeof err) && strstr(err, "six faces"),
		  "cube faces: a file without a face digit in place of face 4 is rejected");
	for (int face = 0; face < 6; ++face)
		free(xwau[face]);
	envmap_cube_free(&expected);
	envmap_cube_free(&converted);
}

/* Whether the environment `name` of `manifest` holds `text`. */
static bool definition_has(const char* manifest, const char* name, const char* text) {
	char header[128];
	snprintf(header, sizeof header, "\n  %s:\n", name);
	const char* entry = strstr(manifest, header);
	if (!entry)
		return false;
	const char* next = strstr(entry + strlen(header), "\n  xwau.");
	const char* end = strstr(entry, "\nxwa:");
	return in_entry(entry, next && (!end || next < end) ? next : end, text);
}

/* The overlay lines of a definition whose overlay has XWAU angles `xyz`. */
static void overlay_lines(const char* folder, const float xyz[3], char* out, size_t size) {
	int written = snprintf(
		out, size, "    overlay:\n      cube: \"flight/environments/xwau/%s/overlay.ktx2\"\n", folder);
	if (xyz[0] != 0.0f || xyz[1] != 0.0f || xyz[2] != 0.0f) {
		float ypr[3];
		XwauSkyboxes_Rotation(xyz, true, ypr);
		snprintf(out + written, size - (size_t)written, "      rotation_degrees: [%g, %g, %g]\n",
				 (double)ypr[0], (double)ypr[1], (double)ypr[2]);
	}
}

static void test_skyboxes(const char* scratch) {
	char game[1024], stock[1024], dir[1200], path[1300];
	snprintf(game, sizeof game, "%s/sky_game", scratch);
	snprintf(stock, sizeof stock, "%s/sky_stock", scratch);
	make_cube_folder(game, "Alpha", 6);
	make_cube_folder(game, "Beta", 6);
	make_cube_folder(game, "Gamma", 5); /* does not load */
	make_cube_folder(game, "Delta", 6);
	make_cube_folder(game, "Delta_overlay", 6);
	make_cube_folder(game, "Rocks", 6);
	make_cube_folder(game, "Epsilon", 6);
	snprintf(dir, sizeof dir, "%s/Missions", game);
	MakeDirs(dir);
	snprintf(dir, sizeof dir, "%s/Missions", stock);
	MakeDirs(dir);
	static const char* const kMissions[][2] = {
		{ "m1",
		  "[SkyBoxes]\nDisabledBackdrops = 9001-1100;All;6025-1\nAllRegions = Effects\\CubeMaps\\Alpha\n"
		  "AllRegionsAmbientMin = 0.03abc\nAllRegionsRotationY = 5\nRegion0 = Effects\\CubeMaps\\Beta\n"
		  "Region0AmbientMin = 0.05\nRegion1 = Effects\\CubeMaps\\Gamma\nAllRegionsTypo = 1\n" },
		{ "m2", "[SkyBoxes]\nAllRegions = Effects\\CubeMaps\\Gamma\n" },
		{ "m3", "[SkyBoxes]\nEnabledBackdrops = all\nAllRegions = Effects\\CubeMaps\\Alpha\n"
				"AllRegionsAmbientMin = 0.03\nAllRegionsAmbientInt = 0.3\n" },
		/* Regions 0 and 3 use AllRegions and its default overlay Delta_overlay;
		 * region 3's own overlay is not tried without Region3. Region 1 has
		 * its own overlay, region 2 the AllRegions one with its own angles. */
		{ "m4", "[SkyBoxes]\nAllRegions = Effects\\CubeMaps\\Delta\nAllRegionsRotationX = 10\n"
				"Region1 = Effects\\CubeMaps\\Beta\nRegion1Overlay = Effects\\CubeMaps\\Rocks\n"
				"Region1RotationZ = 20\nRegion1OverlayRotationY = 30\nRegion2 = Effects\\CubeMaps\\Beta\n"
				"Region3Overlay = Effects\\CubeMaps\\Rocks\n" },
		{ "m5",
		  "[SkyBoxes]\nRegion0 = Effects\\CubeMaps\\Gamma\nRegion0Overlay = Effects\\CubeMaps\\Rocks\n" },
	};
	for (size_t m = 0; m < sizeof kMissions / sizeof kMissions[0]; ++m) {
		snprintf(path, sizeof path, "%s/Missions/%s.ini", game, kMissions[m][0]);
		write_file(path, kMissions[m][1]);
		snprintf(path, sizeof path, "%s/Missions/%s.tie", stock, kMissions[m][0]);
		write_file(path, "");
	}
	/* m6 is only in the mod, and m7 is in neither. */
	snprintf(path, sizeof path, "%s/Missions/m6.ini", game);
	write_file(path, "[SkyBoxes]\nAllRegions = Effects\\CubeMaps\\Alpha\nAllRegionsAmbientMin = 0.7\n"
					 "Region1 = Effects\\CubeMaps\\Alpha\nRegion1AmbientMin = 5\n"
					 "Region2 = Effects\\CubeMaps\\Epsilon\nRegion2AmbientMin = -1\n");
	snprintf(path, sizeof path, "%s/Missions/m6.tie", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/Missions/m7.ini", game);
	write_file(path, "[SkyBoxes]\nAllRegions = Effects\\CubeMaps\\Alpha\n");
	/* DS1 is a Death Star mission without [SkyBoxes] that only the game has. */
	static uint8_t death_star[0x23AD];
	death_star[0x23AC] = 5;
	snprintf(path, sizeof path, "%s/Missions/DS1.TIE", stock);
	WriteWholeFile(path, death_star, sizeof death_star);
	char manifest[1200], folders[1200];
	snprintf(manifest, sizeof manifest, "%s/sky.yaml", scratch);
	snprintf(folders, sizeof folders, "%s/sky_folders.txt", scratch);
	check(XwauSkyboxes_Write(game, stock, manifest, folders), "skyboxes written");
	size_t size = 0;
	char* text = ReadWholeFile(manifest, &size);
	char* list = ReadWholeFile(folders, &size);
	const char* m1 = text ? strstr(text, "\"missions/m1.tie\"") : NULL;
	const char* m2 = text ? strstr(text, "\"missions/m2.tie\"") : NULL;
	const char* m3 = text ? strstr(text, "\"missions/m3.tie\"") : NULL;
	const char* m4 = text ? strstr(text, "\"missions/m4.tie\"") : NULL;
	const char* m5 = text ? strstr(text, "\"missions/m5.tie\"") : NULL;
	check(m1 && m2 && m3 && m4 && m5, "skyboxes: one entry per mission");
	check(text &&
			  strstr(text, "  openxwa.death_star:\n    intensity: 0\n    ambient_fill: [5.9, 5.9, 5.9]\n"
						   "    directional_lights: []\n") &&
			  strstr(text, "\"missions/ds1.tie\":\n      regions:\n        \"0\": openxwa.death_star\n"
						   "        \"1\": openxwa.death_star\n        \"2\": openxwa.death_star\n"
						   "        \"3\": openxwa.death_star\n") &&
			  !strstr(text, "\"missions/m1.tie\":\n      regions:\n        \"0\": openxwa"),
		  "skyboxes: a Death Star mission without [SkyBoxes] has no directional light");
	check(text && strstr(text, "\"missions/m6.tie\"") && !strstr(text, "\"missions/m7.tie\""),
		  "skyboxes: a mission that only the mod has is kept, one that neither has is left out");
	if (m4 && m5) {
		char lines[256];
		static const float kAll[3] = { 10, 0, 0 }, kRegion1[3] = { 0, 30, 20 }, kNone[3] = { 0, 0, 0 };
		overlay_lines("delta_overlay", kAll, lines, sizeof lines);
		check(definition_has(text, "xwau.delta.delta_overlay", lines) &&
				  strstr(m4, "\"0\":\n          environment: xwau.delta.delta_overlay\n") &&
				  strstr(m4, "\"3\":\n          environment: xwau.delta.delta_overlay\n"),
			  "skyboxes: AllRegions has its default overlay, with the AllRegions angles");
		overlay_lines("rocks", kRegion1, lines, sizeof lines);
		check(definition_has(text, "xwau.beta.rocks", lines) &&
				  strstr(m4, "\"1\":\n          environment: xwau.beta.rocks\n"),
			  "skyboxes: a region's own overlay, with angles defaulting to the region's");
		overlay_lines("delta_overlay", kNone, lines, sizeof lines);
		check(definition_has(text, "xwau.beta.delta_overlay", lines) &&
				  !definition_has(text, "xwau.beta.delta_overlay", "      rotation_degrees") &&
				  strstr(m4, "\"2\":\n          environment: xwau.beta.delta_overlay\n") &&
				  !definition_has(text, "xwau.beta", "overlay:"),
			  "skyboxes: a region with its own cube takes the AllRegions overlay with its own angles");
		check(strstr(m5, "\"0\": none\n") != NULL, "skyboxes: an overlay without a cube is left out");
	}
	if (m1 && m2 && m3 && m4) {
		/* An AmbientMin of 1 is as bright as a white surface that faces a classic
		 * light of brightness 1. */
		const float fill = 0.05f * CLASSIC_ILLUMINANCE / 3.14159265f;
		char fill_line[100];
		snprintf(fill_line, sizeof fill_line, "ambient_fill: [%g, %g, %g]", (double)fill, (double)fill,
				 (double)fill);
		check(definition_has(text, "xwau.beta", fill_line),
			  "skyboxes: a region with its own folder takes its own AmbientMin");
		const float all_fill = 0.03f * CLASSIC_ILLUMINANCE / 3.14159265f;
		snprintf(fill_line, sizeof fill_line, "ambient_fill: [%g, %g, %g]", (double)all_fill,
				 (double)all_fill, (double)all_fill);
		check(definition_has(text, "xwau.alpha", fill_line),
			  "skyboxes: AllRegions values read as stof reads them, and AmbientInt is left out");
		check(definition_has(text, "xwau.alpha.2", "ambient_fill: [3, 3, 3]") &&
				  !strstr(text, "xwau.alpha.3"),
			  "skyboxes: a high AmbientMin is limited, and limited values share an environment");
		check(definition_has(text, "xwau.epsilon", "ambient_fill: [0, 0, 0]"),
			  "skyboxes: a negative AmbientMin gives no fill");
		check(
			strstr(m1, "\"1\":\n          environment: xwau.alpha\n          rotation_degrees: [5, 0, 0]") &&
				strstr(m1, "\"0\":\n          environment: xwau.beta\n          backdrops: keep\n"
						   "          backdrop_light_scale: 0.25\n"),
			"skyboxes: a region whose folder does not load uses AllRegions, with its rotation");
		check(strstr(m1, "\"6104-0\"") && strstr(m1, "\"9001-1100\"") && strstr(m1, "\"6025-1\"") &&
				  !in_entry(m1, m2, "show_backdrops"),
			  "skyboxes: hidden images are the starfield ones and DisabledBackdrops, 'All' is ignored");
		check(strstr(m2, "\"0\": none\n        \"1\": none") != NULL, "skyboxes: no folder loads, no sky");
		check(in_entry(m3, m4, "show_backdrops: all") && !in_entry(m3, m4, "hide_backdrops"),
			  "skyboxes: EnabledBackdrops = all turns hiding off");
		check(in_entry(m1, m2, "hidden_backdrop_lights: remove") &&
				  !in_entry(m3, m4, "hidden_backdrop_lights"),
			  "skyboxes: hidden backdrops lose their lights, and nothing is removed when all are shown");
	}
	check(list && strstr(list, "/Effects/CubeMaps/Alpha\txwau.alpha\tflight/environments/xwau/alpha\n") &&
			  strncmp(list, "sky\t", 4) == 0 && strstr(list, "\nsky\t") && strstr(list, "\txwau.beta\t") &&
			  !strstr(list, "gamma") && strstr(list, "\noverlay\t") &&
			  strstr(list, "/Effects/CubeMaps/Rocks\t-\tflight/environments/xwau/rocks\n") &&
			  !strstr(list, "\txwau.rocks"),
		  "skyboxes: the folder list names the sky and overlay folders that load");
	free(text);
	free(list);
}

/* ---- Clouds -------------------------------------------------------------------- */

static bool is_close(double value, double expected) {
	return fabs(value - expected) <= 0.0006 * fmax(1.0, fabs(expected));
}

static bool is_close3(const float v[3], double x, double y, double z) {
	return is_close(v[0], x) && is_close(v[1], y) && is_close(v[2], z);
}

/* Reads region `region` of the [Clouds] section `text`, in a white light of
 * intensity 1. */
static AeronEnvironmentFog read_fog(const char* scratch, const char* text, int region) {
	const float light[3] = { 1.0f, 1.0f, 1.0f };
	char path[1100];
	snprintf(path, sizeof path, "%s/clouds.ini", scratch);
	write_file(path, text);
	XwauLines lines = { 0 };
	AeronEnvironmentFog fog;
	XwauLines_Read(path, "Clouds", XWAU_RULES_CPP, &lines);
	XwauClouds_Read(&lines, region, light, &fog);
	XwauLines_Free(&lines);
	return fog;
}

static void test_clouds(const char* scratch) {
	/* XWAU's defaults: Coverage 0.35 and Softness 0.15. */
	static const char kAll[] = "[Clouds]\nAllRegionsEnabled = 1\nAllRegionsColor = 1\nAllRegionsSize = 500\n"
							   "AllRegionsFadeStart = 300\nAllRegionsFadeEnd = 100\n"
							   "AllRegionsUpperMinOpacity = 0.04\nAllRegionsUpperCoverage = 0.35\n"
							   "Region1Size = 1000\nRegion1Color = 0.5, 0.5\nRegion1FadeAxis = 0, 0, 0\n"
							   "Region2Enabled = 0\nRegion3Coverage = 0\nRegion3UpperCoverage = 0\n"
							   "Region3FadeAxis = 1, 0, 2\n";
	AeronEnvironmentFog fog = read_fog(scratch, kAll, 0);
	check(fog.enabled && fog.clouds.size_m == 500.0f && is_close(fog.clouds.coverage, 0.275) &&
			  is_close3(fog.color_linear, 1, 1, 1) && is_close(fog.intensity, 20) && fog.lights == 1.0f,
		  "clouds: a region takes the AllRegions values, then XWAU's defaults");
	check(fog.layer.side == AERON_ENV_FOG_LAYER_BELOW && fog.layer.altitude_m == 300.0 &&
			  fog.layer.fade_m == 200.0f && is_close(fog.layer.visibility_m, 7338.5) &&
			  fog.layer.clouds_coverage == fog.clouds.coverage &&
			  fog.layer.clouds_opacity == fog.clouds.opacity,
		  "clouds: a FadeEnd below FadeStart changes the fog below, with the same formulas");
	fog = read_fog(scratch, kAll, 1);
	check(fog.clouds.size_m == 1000.0f && is_close3(fog.color_linear, 1, 1, 1) &&
			  is_close3(fog.layer.up, 0, 0, 1),
		  "clouds: a region's own value wins, two numbers aren't a colour, and an axis of 0 is up");
	check(!read_fog(scratch, kAll, 2).enabled, "clouds: a region turns off AllRegionsEnabled");
	fog = read_fog(scratch, kAll, 3);
	check(fog.enabled && !fog.clouds.enabled && is_close3(fog.layer.up, 1, 0, 2),
		  "clouds: a fog without clouds, and a tilted axis");
	fog = read_fog(scratch,
				   "[Clouds]\nRegion0Enabled = 1\nRegion0Color = 0\nRegion0Size = 1\n"
				   "Region0Range = 1e9\nRegion0Opacity = 1\nRegion0MinOpacity = 1\n"
				   "Region0DynamicLightStrength = 1e6\nRegion0Drift = -5000\n",
				   0);
	check(is_close3(fog.color_linear, 0, 0, 0) && fog.intensity == 0.0f && fog.clouds.size_m == 10.0f &&
			  fog.clouds.range_m == 1000000.0f && is_close(fog.clouds.opacity, 0.602) &&
			  fog.visibility_m >= 1.0f && fog.lights == 100.0f &&
			  is_close3(fog.clouds.drift_mps, -1000, -1000, -1000),
		  "clouds: values outside the game's limits are clamped");
}

/* A backdrop of a test .TIE that is a light: its name is its colour, and its
 * cargo is its intensity. */
typedef struct TieLight {
	int region, backdrop;
	const char *name, *cargo;
} TieLight;

static void write_tie_lights(const char* path, const TieLight* lights, size_t count) {
	enum {
		kHeader = 0x23F0,
		kFlightGroup = 0xE3E,
		kCargo = 0x28,
		kCraft = 0x6B,
		kRegion = 0xDAA,
		kBackdrop = 0xE12
	};

	const size_t size = kHeader + count * kFlightGroup;
	unsigned char* data = (unsigned char*)calloc(1, size);
	if (!data)
		return;
	data[2] = (unsigned char)count;
	for (size_t i = 0; i < count; ++i) {
		unsigned char* group = data + kHeader + i * kFlightGroup;
		memcpy(group, lights[i].name, strlen(lights[i].name));
		memcpy(group + kCargo, lights[i].cargo, strlen(lights[i].cargo));
		group[kCraft] = 183;
		group[kRegion] = (unsigned char)lights[i].region;
		group[kBackdrop] = (unsigned char)lights[i].backdrop;
	}
	WriteWholeFile(path, data, size);
	free(data);
}

/* The whole conversion of [Clouds], from the mission's files to the manifest. */
static void test_cloud_regions(const char* scratch) {
	char game[1024], path[1300], manifest[1200], folders[1200];
	snprintf(game, sizeof game, "%s/cloud_game", scratch);
	make_cube_folder(game, "Alpha", 6);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	static const char* const kMissions[][2] = {
		{ "c1", "[SkyBoxes]\nRegion1 = Effects\\CubeMaps\\Alpha\nRegion2 = Effects\\CubeMaps\\Alpha\n"
				"EnabledBackdrops = all\n[Clouds]\nRegion0Enabled = 1\nRegion1Enabled = 1\n"
				"Region1FadeStart = 50\nRegion1FadeEnd = 250\n" },
		{ "c2", "[Clouds]\nAllRegionsEnabled = 1\n" },
	};
	for (size_t m = 0; m < sizeof kMissions / sizeof kMissions[0]; ++m) {
		snprintf(path, sizeof path, "%s/Missions/%s.ini", game, kMissions[m][0]);
		write_file(path, kMissions[m][1]);
		snprintf(path, sizeof path, "%s/Missions/%s.tie", game, kMissions[m][0]);
		write_file(path, "");
	}
	/* Region 1 has a sun and a planet. The planet's light counts for a quarter,
	 * and its intensity counts as 1. */
	static const TieLight kLights[] = { { 1, 92, "1.0 0.5 0.0", "0.7" },
										{ 1, 2, "1.0 0.5 0.0", "4.0" },
										{ 2, 2, "0.0 0.0 1.0", "1.0" } };
	snprintf(path, sizeof path, "%s/Missions/c1.tie", game);
	write_tie_lights(path, kLights, sizeof kLights / sizeof kLights[0]);
	snprintf(manifest, sizeof manifest, "%s/clouds.yaml", scratch);
	snprintf(folders, sizeof folders, "%s/cloud_folders.txt", scratch);
	check(XwauSkyboxes_Write(game, NULL, manifest, folders), "clouds: the manifest is written");
	size_t size = 0;
	char* text = ReadWholeFile(manifest, &size);
	const char* region1 = text ? strstr(text, "        \"1\":\n          environment: xwau.alpha\n") : NULL;
	const char* region2 = region1 ? strstr(region1, "        \"2\":\n") : NULL;
	check(region2 && in_entry(region1, region2, "          fog:\n") &&
			  in_entry(region1, region2, "          show_backdrops: all\n") &&
			  !in_entry(region2, strstr(region2, "missions/c2.tie"), "fog:"),
		  "clouds: a region with clouds and a skybox has a fog, and one without clouds has none");
	/* 20 * (0.7 + 0.25) */
	check(region2 &&
			  in_entry(region1, region2, "            color: [1, 0.5, 0]\n            intensity: 19\n"),
		  "clouds: the fog has the colour and the strength of its own region's lights");
	check(region2 &&
			  in_entry(region1, region2,
					   "            above:\n              altitude: 50\n              fade: 200\n"
					   "              visibility: none\n") &&
			  in_entry(region1, region2, "            up: [0, 0, 1]\n"),
		  "clouds: the fog is written with its layer");
	/* The only light of region 2 isn't a sun, so XWAU uses it as the sun. */
	check(region2 && in_entry(region1, region2, "backdrop_light_scale: 0.25\n") &&
			  in_entry(region2, strstr(region2, "missions/c2.tie"), "backdrop_light_scale: 1\n"),
		  "skyboxes: the light of a region without a sun isn't dimmed");
	const char* c2 = text ? strstr(text, "missions/c2.tie") : NULL;
	check(c2 && strstr(text, "  openxwa.no_sky:\n    intensity: 0\n    ambient_fill: [3, 3, 3]\n") &&
			  in_entry(text, c2, "        \"0\":\n          environment: openxwa.no_sky\n          fog:\n") &&
			  strstr(c2, "        \"3\":\n          environment: openxwa.no_sky\n          fog:\n"),
		  "clouds: a region or a mission without a skybox has a fog too");
	free(text);
}

/* ---- HDR cubes ------------------------------------------------------------------ */

enum { HDR_SIZE = 16 };

/* Writes a light.dds. In each pixel, red is the face number, green the column
 * and blue the row. */
static void write_light_dds(const char* path) {
	enum { kHeader = 148, kTexels = 6 * HDR_SIZE * HDR_SIZE };

	static const uint16_t kHalf[16] = { 0,      0x3C00, 0x4000, 0x4200, 0x4400, 0x4500, 0x4600, 0x4700,
										0x4800, 0x4880, 0x4900, 0x4980, 0x4A00, 0x4A80, 0x4B00, 0x4B80 };
	static unsigned char data[kHeader + kTexels * 8];
	memcpy(data, "DDS ", 4);
	memcpy(data + 84, "DX10", 4);
	data[12] = data[16] = HDR_SIZE;
	data[28] = 1;
	data[128] = 10;
	for (int i = 0; i < kTexels; ++i) {
		const int channels[3] = { i / (HDR_SIZE * HDR_SIZE), i % HDR_SIZE, i / HDR_SIZE % HDR_SIZE };
		for (int c = 0; c < 3; ++c) {
			data[kHeader + i * 8 + c * 2] = (unsigned char)(kHalf[channels[c]] & 0xFF);
			data[kHeader + i * 8 + c * 2 + 1] = (unsigned char)(kHalf[channels[c]] >> 8);
		}
	}
	WriteWholeFile(path, data, sizeof data);
}

static void test_hdr_cubes(const char* scratch) {
	char game[1024], dir[1100], path[1300], manifest[1200], folders[1200], err[512];
	snprintf(game, sizeof game, "%s/hdr_game", scratch);
	make_cube_folder(game, "Dawn", 6);
	make_cube_folder(game, "NoLight", 6);
	snprintf(path, sizeof path, "%s/Effects/CubeMaps/NoLight/hdr", game);
	MakeDirs(path);
	snprintf(dir, sizeof dir, "%s/Effects/CubeMaps/Dawn", game);
	snprintf(path, sizeof path, "%s/hdr", dir);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/hdr/light.txt", dir);
	write_file(path, "; light\nhas_sun = 1\nsun_dir = 0.6, 0.0, 0.8\nsun_color = 4.0, 2.0, 0.0\n"
					 "sun_solid_angle = 0.001\nsun_energy_fraction = 0.5\n"
					 "sky_sh0 = 1, 1, 1\nsky_sh1 = 0, 0, 0\nsky_sh2 = 0, 0, 0\nsky_sh3 = 0, 0, 0\n"
					 "sky_sh4 = 0, 0, 0\nsky_sh5 = 0, 0, 0\nsky_sh6 = 0, 0, 0\nsky_sh7 = 0, 0, 0\n"
					 "sky_sh8 = 0, 0, 0\n");
	snprintf(path, sizeof path, "%s/hdr/light.dds", dir);
	write_light_dds(path);

	/* XWAU's +Z face (4) becomes the -Z face (5), mirrored left to right. */
	XwauHdrLight light;
	const bool read = XwauHdrCube_ReadLight(dir, &light, err, sizeof err);
	check(read && light.size == HDR_SIZE && light.rgb[5][0] == 4.0f && light.rgb[5][1] == 15.0f &&
			  light.rgb[5][2] == 0.0f && light.rgb[5][(3 * HDR_SIZE + 2) * 3 + 1] == 13.0f &&
			  light.rgb[5][(3 * HDR_SIZE + 2) * 3 + 2] == 3.0f,
		  "HDR cubes: light.dds is read into OpenXWA's face layout");
	if (read)
		XwauHdrCube_FreeLight(&light);

	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/Missions/h.ini", game);
	write_file(path,
			   "[SkyBoxes]\nAllRegions = Effects\\CubeMaps\\Dawn\nAllRegionsHDRIntensity = 0.5\n"
			   "AllRegionsHDRAmbientSaturation = 2\nRegion1 = Effects\\CubeMaps\\Dawn\n"
			   "Region1HDRSunEnabled = 0\nRegion1AmbientMin = 0\nRegion2 = Effects\\CubeMaps\\NoLight\n");
	snprintf(path, sizeof path, "%s/Missions/h.tie", game);
	write_file(path, "");
	snprintf(manifest, sizeof manifest, "%s/hdr.yaml", scratch);
	snprintf(folders, sizeof folders, "%s/hdr_folders.txt", scratch);
	check(XwauSkyboxes_Write(game, NULL, manifest, folders), "HDR cubes: the manifest is written");
	size_t size = 0;
	char* text = ReadWholeFile(manifest, &size);
	char* list = ReadWholeFile(folders, &size);
	/* The sun's luminance is 0.2126 * 4 + 0.7152 * 2 = 2.2808. Its light is
	 * 0.5 * 300 * 4 / 2.2808, and the strength is 0.5 * 300 / 2.2808 / 40. */
	check(
		text &&
			definition_has(text, "xwau.dawn",
						   "    directional_lights:\n      - name: sun\n"
						   "        direction_cube: [0.6, 0, -0.8]\n        color_linear: [1, 0.5, 0]\n"
						   "        intensity: 263.0656\n") &&
			definition_has(text, "xwau.dawn", "        visual: none\n") &&
			definition_has(text, "xwau.dawn", "/dawn/light/diffuse.ktx2\"\n    diffuse_strength: 1.64416\n"),
		"HDR cubes: the sun and the light have the brightness of a mission's sun");
	check(text && definition_has(text, "xwau.dawn.2", "directional_lights: []") &&
			  definition_has(text, "xwau.dawn.2", "diffuse_strength: 1.64416\n") &&
			  definition_has(text, "xwau.nolight", "/nolight/diffuse.ktx2"),
		  "HDR cubes: a sun that is turned off isn't written, and a cube without light files is ordinary");
	check(text && definition_has(text, "xwau.dawn", "ambient_fill: [1.5, 1.5, 1.5]") &&
			  definition_has(text, "xwau.dawn.2", "ambient_fill: [0, 0, 0]"),
		  "HDR cubes: the ambient fill follows the cube's sun, or AmbientMin without it");
	const char* r0 = text ? strstr(text, "        \"0\":\n") : NULL;
	const char* r1 = r0 ? strstr(r0, "        \"1\":\n") : NULL;
	const char* r2 = r1 ? strstr(r1, "        \"2\":\n") : NULL;
	const char* r3 = r2 ? strstr(r2, "        \"3\":\n") : NULL;
	check(r3 && in_entry(r0, r1, "captured_lighting: false") && in_entry(r0, r1, "backdrop_suns: replace") &&
			  in_entry(r1, r2, "captured_lighting: false") && !in_entry(r1, r2, "backdrop_suns") &&
			  !in_entry(r2, r3, "captured_lighting"),
		  "HDR cubes: a region uses the cube's light, and its sun when it's on");
	check(list && strstr(list, "hdr_sky\t") == list && strstr(list, "\nhdr_light\t") &&
			  strstr(list, "/Dawn\t-\tflight/environments/xwau/dawn/light\n") && strstr(list, "\nsky\t") &&
			  strstr(list, "/NoLight\txwau.nolight\t"),
		  "HDR cubes: the folder list has the sky and its light");
	free(text);
	free(list);
}

/* ---- Craft settings ----------------------------------------------------------- */

static void test_craft(const char* scratch) {
	check(XwauCraft_HudColor(0.1f, 0.1f, 0.5f) == 0xff19197fu &&
			  XwauCraft_HudColor(1.0f, 0.0f, 0.36f) == 0xffff005bu,
		  "HUD colours: 0.1 becomes 0x19, and the products are truncated");

	char path[1024], txt[1024];
	XwauCraftHud hud;
	snprintf(path, sizeof path, "%s/colors.ini", scratch);
	write_file(path, "[HUDColor]\n;HUDInnerColor = 0.1, 0.1, 0.1\nHUDBorderColor = 0.2, 0.2\n"
					 "[hudcolor]\nHUDInnerColor = 0.3, 0.3, 0.3\n");
	memset(&hud, 0, sizeof hud);
	XwauCraft_ReadHudColors(path, &hud);
	check(!hud.has_inner && !hud.has_border,
		  "HUD colours: commented lines, two numbers and a lower-case [hudcolor] set nothing");
	write_file(path, "[Size]\n[HUDColor]  ; colours\nHUDInnerColor = 0.1, 0.1, 0.1\n"
					 "hudinnercolor = 1, 1, 1\nHUDBorderColor=0.5, 0.5, 0.5\n");
	memset(&hud, 0, sizeof hud);
	XwauCraft_ReadHudColors(path, &hud);
	check(hud.has_inner && hud.inner == 0xffffffffu && !hud.has_border,
		  "HUD colours: the last value wins, keys in any case, and key=value without spaces is ignored");

	snprintf(path, sizeof path, "%s/Model.ini", scratch);
	snprintf(txt, sizeof txt, "%s/ModelReticle.txt", scratch);
	write_file(path, "[Reticle]\nReticle_5 = 9\nReticle_6 = 136 ;lock\nReticle_7 = -1\nReticle_8 = x\n");
	memset(&hud, 0, sizeof hud);
	XwauCraft_ReadReticle(NULL, path, &hud);
	check(hud.has_reticle[5] && hud.reticle[5] == 9 && hud.has_reticle[6] && hud.reticle[6] == 136 &&
			  !hud.has_reticle[7] && !hud.has_reticle[8] && !hud.has_reticle[9],
		  "reticle: a comment after the value, -1 and a value that isn't a number");
	write_file(txt, "; comment\nReticle_5 = 7\n");
	memset(&hud, 0, sizeof hud);
	XwauCraft_ReadReticle(txt, path, &hud);
	check(hud.has_reticle[5] && hud.reticle[5] == 7 && !hud.has_reticle[6],
		  "reticle: <model>Reticle.txt is read instead of the [Reticle] section");

	XwauCraftEngineGlows glows;
	write_file(path, "[EngineGlows]\n0, 1, -1\n1;100;-1\n2, 5\n0, 50, -1\n3, -1, 40\n4, x, 1\n"
					 "300, 1, 1\n5, 0, 0\n0x6, 1, 1\n");
	memset(&glows, 0, sizeof glows);
	XwauCraft_ReadEngineGlows(NULL, path, &glows);
	check(glows.has[0] && glows.min_percent[0] == 1 && glows.min_mglt[0] == 0 && glows.min_percent[1] == 100,
		  "engine glows: ',' and ';' separate the values, -1 is no limit, and the first line of a glow wins");
	check(!glows.has[2] && glows.min_mglt[3] == 40 && glows.min_percent[3] == 0 && !glows.has[4],
		  "engine glows: a short line and a value that isn't a number are skipped");
	check(glows.has[5] && glows.min_percent[5] == 0 && glows.min_mglt[5] == 0 && glows.min_percent[6] == 1 &&
			  glows.min_mglt[6] == 1,
		  "engine glows: 0 is no limit, and a hexadecimal glow is read");
	snprintf(txt, sizeof txt, "%s/ModelEngineGlows.txt", scratch);
	write_file(txt, "; comment\n2, 1, -1\n");
	memset(&glows, 0, sizeof glows);
	XwauCraft_ReadEngineGlows(txt, path, &glows);
	check(glows.has[2] && !glows.has[0],
		  "engine glows: <model>EngineGlows.txt is read instead of the section");

	uint32_t hex = 0;
	check(Xwau_StoulHex(" 0x1F;x", &hex) && hex == 0x1f && Xwau_StoulHex("-1", &hex) && hex == 0xffffffffu &&
			  !Xwau_StoulHex("1FFFFFFFF", &hex) && !Xwau_StoulHex("z", &hex),
		  "colours: std::stoul in base 16, with 0x, a sign and 32 bits");
	check(XwauCraft_ImpactColor(0x80ff0000u) == 0xff0000 && XwauCraft_ImpactColor(0xff040204u) == 0 &&
			  XwauCraft_ImpactColor(0xff050000u) == 0x050000,
		  "impact colours: the alpha is dropped, and 0 when the RGB565 value is 0");
	XwauCraftWeapons* weapons = (XwauCraftWeapons*)calloc(1, sizeof *weapons);
	write_file(path, "[WeaponColor]\n//FLIGHTGROUP 0 = RED\nWeaponColor = 0\t\t;0 = Default\n"
					 "WeaponColor282 = 1\nweaponcolor282 = 5\nWeaponColor284 = -1\nWeaponColor285 = 0x2\n"
					 "WeaponImpactColor_3100 = BF5FD6FF\t\t;Light Blue\nWeaponImpactColor_3200 = 0\n"
					 "WeaponImpactColor280 = 0x80FF0000\nWeaponImpactColor281 = 0\n"
					 "WeaponImpactColor283 = 00000003\nEnergyBarColorLaserHigh = FFFF0000\n"
					 "EnergyBarColorIonLow = zz\nWeaponColor_fg1_ = 3\nWeaponColor_fg1_284 = 1\n"
					 "WeaponImpactColor_3300_fg1_ = 0\nWeaponImpactColor_fg1_280 = BFFFE700\n"
					 "EnergyBarColorLaserHigh_fg1_ = FFFFFF00\nWeaponLightColor280 = FF0000\n"
					 "WeaponLightColor_fg2_280 = FFE700\nWeaponColor_fg07_ = 4\n");
	XwauCraft_ReadWeapons(NULL, path, weapons);
	const XwauCraftWeaponColors* colors = &weapons->colors;
	check(colors->has_default && colors->default_variant == 0 && colors->variant[2] == 1 &&
			  !colors->has_variant[4] && colors->variant[5] == 2,
		  "weapon colours: WeaponColor = 0 is a value, the first key wins, and -1 isn't set");
	check(colors->impact[4] == 0x5fd6ff && colors->impact[16] == 0x5fd6ff && colors->impact[0] == 0xff0000 &&
			  colors->has_impact[1] && colors->impact[1] == 0 && colors->has_impact[3] &&
			  colors->impact[3] == 0 && !colors->has_impact[2],
		  "weapon colours: the groups are expanded, a group set to 0 is the stock mark, and a weapon's own "
		  "colour wins");
	check(colors->has_bar[XWAU_CRAFT_LASER_HIGH] && colors->bar[XWAU_CRAFT_LASER_HIGH] == 0xffff0000u &&
			  !colors->has_bar[XWAU_CRAFT_ION_LOW],
		  "weapon colours: the energy bars, and a value that isn't a number");
	const XwauCraftWeaponColors* fg1 = &weapons->by_markings[1];
	check(weapons->has_markings[1] && fg1->default_variant == 3 && fg1->variant[4] == 1 &&
			  fg1->impact[0] == 0xffe700 && !fg1->has_impact[2] &&
			  fg1->bar[XWAU_CRAFT_LASER_HIGH] == 0xffffff00u,
		  "weapon colours: the _fg1_ keys, where a group set to 0 isn't set");
	check(!weapons->has_markings[2] && !weapons->has_markings[7],
		  "weapon colours: markings with only light colours, and _fg07_");
	check(weapons->switch_by_iff == -1, "weapon switch: not set without WeaponSwitchBasedOnIff");
	write_file(path, "[WeaponColor]\nWeaponSwitchBasedOnIff = 2\t;1 = Based on IFF color\n");
	memset(weapons, 0, sizeof *weapons);
	XwauCraft_ReadWeapons(NULL, path, weapons);
	check(weapons->switch_by_iff == 1, "weapon switch: a value other than 0 and -1 turns it on");
	write_file(path, "[WeaponColor]\nWeaponSwitchBasedOnIff = -1\n");
	memset(weapons, 0, sizeof *weapons);
	XwauCraft_ReadWeapons(NULL, path, weapons);
	check(weapons->switch_by_iff == -1, "weapon switch: -1 is the global value");
	free(weapons);

	uint16_t* list = NULL;
	size_t count = 0;
	snprintf(path, sizeof path, "%s/IconList.txt", scratch);
	write_file(path, "0\n; comment\n\n100\t\t;X-wing\n  200\n");
	check(XwauCraft_ReadIconList(path, &list, &count) && count == 3 && list[1] == 100 && list[2] == 200,
		  "icon lists: comment and empty lines aren't counted");
	free(list);

	char root[1024], out[1024], models[1100];
	snprintf(root, sizeof root, "%s/xwau", scratch);
	snprintf(models, sizeof models, "%s/FlightModels", root);
	snprintf(out, sizeof out, "%s/out", scratch);
	MakeDirs(models);
	snprintf(path, sizeof path, "%s/Awing.ini", models);
	write_file(path, "[Reticle]\nReticle_5 = 135\n[HUDColor]\nHUDInnerColor = 0.1, 0.1, 0.5\n");
	snprintf(path, sizeof path, "%s/Empty.ini", models);
	write_file(path, "[Size]\nX = 1\n");
	snprintf(path, sizeof path, "%s/Isd.ini", models);
	write_file(path, "[EngineGlows]\n0, 1, -1\n6, 100, 30\n7, -1, -1\n");
	snprintf(path, sizeof path, "%s/Slave.ini", models);
	write_file(path, "[WeaponColor]\nWeaponColor = 0\nWeaponColor282 = 1\nWeaponImpactColor280 = FF0000\n"
					 "WeaponColor_fg1_ = 3\nEnergyBarColorIonHigh_fg1_ = FF0000FF\n");
	snprintf(path, sizeof path, "%s/Corvette.ini", models);
	write_file(path, "[WeaponColor]\nWeaponSwitchBasedOnIff = 0\n");
	snprintf(path, sizeof path, "%s/NoIniEngineGlows.txt", models);
	write_file(path, "1, -1, 20\n");
	snprintf(path, sizeof path, "%s/HullIconList.txt", root);
	write_file(path, "0\n100\n500\n");
	snprintf(path, sizeof path, "%s/ddraw.cfg", root);
	write_file(path, "; Radar2DRendererEnabled = 0\nRadar2DRendererEnabled = 1\n");
	check(XwauCraft_Write(root, out, &g_names, &g_stock, NULL, NULL), "craft: the files are written");
	size_t size = 0;
	snprintf(path, sizeof path, "%s/models/awing.yaml", out);
	char* text = ReadWholeFile(path, &size);
	check(text && strstr(text, "  reticle:\n    laser: 135\n") && strstr(text, "colors: {inner: 0xff19197f}"),
		  "craft: awing.yaml has the reticle and the inner colour");
	free(text);
	snprintf(path, sizeof path, "%s/models/isd.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && !strstr(text, "hud:") &&
			  strstr(text, "engine_glows:\n  0: {min_speed_percent: 1}\n"
						   "  6: {min_speed_percent: 100, min_speed_mglt: 30}\n") &&
			  !strstr(text, "  7:"),
		  "craft: isd.yaml has the engine glows with a limit, and no hud group");
	free(text);
	snprintf(path, sizeof path, "%s/models/slave.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "weapons:\n  colors:\n    variant: {default: 0, type_282: 1}\n"
							   "    impact: {type_280: 0xff0000}\n  by_markings:\n    1:\n"
							   "      variant: {default: 3}\n      energy_bars: {ion_high: 0xff0000ff}\n"),
		  "craft: slave.yaml has the weapon colours and the changes for markings 1");
	free(text);
	snprintf(path, sizeof path, "%s/models/corvette.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "weapons:\n  switch_by_iff: none\n") && !strstr(text, "colors"),
		  "craft: corvette.yaml has the weapon switch alone");
	free(text);
	snprintf(path, sizeof path, "%s/models/noini.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "  1: {min_speed_mglt: 20}"),
		  "craft: <model>EngineGlows.txt counts for a model without an INI file");
	free(text);
	snprintf(path, sizeof path, "%s/models/empty.yaml", out);
	check(!IsFile(path), "craft: no file for a model without settings");
	snprintf(path, sizeof path, "%s/hud.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "hull_icons:\n  type_2: 5\n") && !strstr(text, "map_icons"),
		  "craft: hud.yaml has the hull icons that differ from stock as image numbers, and no map icons "
		  "when their file is missing");
	check(text && strstr(text, "target_boxes:\n  line_width: 3\n") &&
			  strstr(text, "radar:\n  blip_size: 4\n  target_size: 8\n"),
		  "craft: hud.yaml has the target boxes and the radar of Radar2DRendererEnabled");
	free(text);
}

/* ---- Model files ------------------------------------------------------------ */

/* Returns the members of set `name`, or NULL when the model has no such set. */
static const uint32_t* model_set(const XwauModel* model, const char* name) {
	for (size_t i = 0; i < model->set_count; ++i)
		if (strcmp(model->sets[i].name, name) == 0)
			return model->sets[i].members;
	return NULL;
}

/* Returns whether the model has an articulation of `component` in `group`
   (any group when NULL) with `behavior` (any when NULL). */
static bool model_articulation(const XwauModel* model, uint32_t component, const char* group,
							   const char* behavior) {
	for (size_t i = 0; i < model->articulation_count; ++i) {
		const OptGltfComponentArticulation* a = &model->articulations[i];
		if (a->component == component && (!group || strcmp(a->group, group) == 0) &&
			(!behavior || strcmp(a->behavior, behavior) == 0))
			return true;
	}
	return false;
}

/* Returns whether the model has the setting `name` with a value of 1. */
static bool model_setting(const XwauModel* model, const char* name) {
	for (size_t i = 0; i < model->setting_count; ++i)
		if (strcmp(model->settings[i].name, name) == 0)
			return model->settings[i].value == 1;
	return false;
}

/* Returns whether `members` holds exactly the meshes of `meshes`. */
static bool set_is(const uint32_t* members, const int* meshes, size_t count) {
	uint32_t expected[8] = { 0 };
	for (size_t i = 0; i < count; ++i)
		expected[meshes[i] / 32] |= 1u << (meshes[i] % 32);
	return members && memcmp(members, expected, sizeof expected) == 0;
}

static void test_model(const char* scratch) {
	char game[1024], models[1100], path[1200];
	snprintf(game, sizeof game, "%s/model_game", scratch);
	snprintf(models, sizeof models, "%s/FlightModels", game);
	MakeDirs(models);
	snprintf(path, sizeof path, "%s/Fields.ini", models);
	write_file(path, "[MeshesCollisions]\nMeshCollision_3 = 0 ;Hangar Forcefield\nMeshCollision_3 = 1\n"
					 "MeshCollision_7 = 0x0\nMeshCollision_8 = x\n;MeshCollision_9 = 0\n"
					 "[ObjectProfiles]\nDefault = 1\nTargetableMeshes = 0; 3,4 , x, 300, 5\n"
					 "TargetableMeshes = 9\n");
	snprintf(path, sizeof path, "%s/AllOff.ini", models);
	write_file(path, "[MeshesCollisions]\nMeshCollision = 0\nMeshCollision_5 = 1\n");
	snprintf(path, sizeof path, "%s/Text.ini", models);
	write_file(path,
			   "[MeshesCollisions]\nMeshCollision_4 = 0\n[ObjectProfiles]\nTargetableMeshes = 300, x\n");
	snprintf(path, sizeof path, "%s/TextMeshesCollisions.txt", models);
	write_file(path, "MeshCollision_2 = 0\n");
	snprintf(path, sizeof path, "%s/Plain.ini", models);
	write_file(path, "[Size]\nX = 1\n[ObjectProfiles]\nTargetableMeshes =\n");

	XwauMissions* missions = XwauMissions_Load(game, false);
	XwauModel* model = (XwauModel*)malloc(sizeof *model);
	check(missions && model, "models: setup");
	if (!missions || !model) {
		XwauMissions_Free(missions);
		free(model);
		return;
	}

	check(XwauModel_Read(game, missions, "Fields", model, NULL), "models: Fields is read");
	const int fields_off[] = { 3, 7 };
	check(set_is(model_set(model, "collision.off"), fields_off, 2),
		  "collisions: the first MeshCollision_3 wins, 0x0 is 0, and a commented line or a value that "
		  "isn't a number changes nothing");
	const int fields_target[] = { 0, 3, 4, 5 };
	check(set_is(model_set(model, "targetable"), fields_target, 4),
		  "targetable: tokens are split on ',' and ';', the first key wins, and bad tokens are dropped");
	const int fields_profile[] = { 1 };
	check(set_is(model_set(model, "hidden_by_profile.default"), fields_profile, 1),
		  "targetable: TargetableMeshes isn't a profile");

	check(XwauModel_Read(game, missions, "AllOff", model, NULL), "models: AllOff is read");
	int all_off[254];
	size_t all_count = 0;
	for (int mesh = 0; mesh <= 254; ++mesh)
		if (mesh != 5)
			all_off[all_count++] = mesh;
	check(set_is(model_set(model, "collision.off"), all_off, all_count),
		  "collisions: MeshCollision is the default of every mesh");

	check(XwauModel_Read(game, missions, "Text", model, NULL), "models: Text is read");
	const int text_off[] = { 2 };
	check(set_is(model_set(model, "collision.off"), text_off, 1),
		  "collisions: <model>MeshesCollisions.txt is read instead of the section");
	check(!model_set(model, "targetable"), "targetable: no set when no listed mesh can be used");

	check(XwauModel_Read(game, missions, "Plain", model, NULL), "models: Plain is read");
	check(!model_set(model, "collision.off") && !model_set(model, "targetable"),
		  "models: no sets without the sections, or with an empty TargetableMeshes");
	check(!model->has_pilot_lines && model->articulation_count == 0, "pilot: no lines without the section");

	/* hook_pilot: behaviors 0 to 2 are crew, 3 to 5 hangar droid parts. */
	snprintf(path, sizeof path, "%s/Droid.ini", models);
	write_file(path, "[Pilot]\n3, 32, 2, 2\n1, 0, 0, 4\n2, 99, 300, 5\n4, 0, 0, 3\n7, 0, 0, 6\n");
	check(XwauModel_Read(game, missions, "Droid", model, NULL), "models: Droid is read");
	check(model->has_pilot_lines, "pilot: the section has lines");
	check(model_articulation(model, 3, "crew", "random_pause") && model_setting(model, "crew.always_animate"),
		  "pilot: behavior 2 moves the crew");
	check(model_articulation(model, 1, "hangar_droid", "swing") &&
			  model_articulation(model, 2, "hangar_droid", "spin") &&
			  model_articulation(model, 4, "hangar_droid", "nod"),
		  "pilot: behaviors 3 to 5 are hangar droid parts, whatever their angle and speed");
	check(!model_articulation(model, 7, NULL, NULL), "pilot: behavior 6 isn't converted");
	check(model->articulation_count == 4, "pilot: one articulation for each converted line");
	check(model->articulations[1].component == 1 && model->articulations[2].component == 2 &&
			  model->articulations[3].component == 4,
		  "pilot: the droid parts keep the list's order");

	snprintf(path, sizeof path, "%s/Empty.ini", models);
	write_file(path, "[Pilot]\nEmpty\n");
	check(XwauModel_Read(game, missions, "Empty", model, NULL), "models: Empty is read");
	check(model->has_pilot_lines && model->articulation_count == 0,
		  "pilot: a line that isn't a mesh line still counts as a line");

	check(XwauModel_Read(game, missions, "Plain", model, NULL) &&
			  XwauModel_AddStockDroidParts(model, 311, NULL) && model->articulation_count == 1 &&
			  model_articulation(model, 3, "hangar_droid", "nod"),
		  "pilot: the stock HangarDroid nods 3");
	check(XwauModel_Read(game, missions, "Plain", model, NULL) &&
			  XwauModel_AddStockDroidParts(model, 312, NULL) && model->articulation_count == 2 &&
			  model_articulation(model, 1, "hangar_droid", "swing") &&
			  model_articulation(model, 2, "hangar_droid", "spin"),
		  "pilot: the stock HangarDroid2 swings 1 and spins 2");
	check(XwauModel_Read(game, missions, "Plain", model, NULL) &&
			  XwauModel_AddStockDroidParts(model, 489, NULL) && model->articulation_count == 0,
		  "pilot: the hook has no parts for the other types");

	XwauMissions_Free(missions);
	free(model);
}

/* ---- Text overrides ----------------------------------------------------------- */

static void test_text(const char* scratch) {
	char stock[1024], mod[1024], path[1100], out[1100];
	snprintf(stock, sizeof stock, "%s/text_stock", scratch);
	snprintf(mod, sizeof mod, "%s/text_mod", scratch);
	snprintf(out, sizeof out, "%s/text_out/strings.yaml", scratch);
	MakeDirs(stock);
	MakeDirs(mod);
	snprintf(path, sizeof path, "%s/STRINGS.TXT", stock);
	write_file(path, "// comment\r\n!MSG_ARMED!\\03Lasers armed\r\n!KSPEC_A!m:A-wing\r\n!SAME!Same\r\n");
	snprintf(path, sizeof path, "%s/Strings.txt", mod);
	write_file(path,
			   "// other comment\r\n!msg_armed!\\03Primary cannons armed\r\n!KSPEC_A!m:Pilot's \xe9 A\r\n"
			   "!SAME!Same\r\n!EXTRA!Extra\r\n");
	snprintf(path, sizeof path, "%s/SHIPLIST.TXT", stock);
	write_file(path, "!SPECIES_1!Xwing,Fighter,\t\t6 ,9 \r\n!SPECIES_2!Ywing\r\n");
	snprintf(path, sizeof path, "%s/SHIPLIST.TXT", mod);
	write_file(path, "!SPECIES_2!Ywing\r\n!SPECIES_1!X-wing,Fighter,\t\t6, 9 \r\n");
	snprintf(path, sizeof path, "%s/FRONTTXT.TXT", stock);
	write_file(path, "!STR_STATS!Pilot Statistics\n");
	snprintf(path, sizeof path, "%s/SPECDESC.TXT", stock);
	write_file(path, "!SPEC_1_NAME!X-wing\n!SPEC_186_NAME!*Sullust\n!SPEC_183_NAME!*Old\n");
	snprintf(path, sizeof path, "%s/SPECDESC.TXT", mod);
	write_file(path, "!SPEC_1_NAME!X-wing\n!SPEC_186_NAME!U-Wing\n!SPEC_183_NAME!New\n");

	check(XwauText_Write(mod, stock, out, NULL), "text: strings.yaml is written without FRONTTXT.TXT");
	size_t size = 0;
	char* text = ReadWholeFile(out, &size);
	check(text && strstr(text, "  msg_armed: '\\03Primary cannons armed'\n"),
		  "text: IDs match in upper or lower case, and backslashes stay as they are");
	check(text && strstr(text, "  KSPEC_A: 'm:Pilot''s \xc3\xa9 A'\n"),
		  "text: quotes are doubled, and Latin-1 is written as UTF-8");
	check(text && !strstr(text, "SAME") && !strstr(text, "EXTRA"),
		  "text: no entry for a text that didn't change, or for an ID that only the mod has");
	check(text && strstr(text, "  SPECIES_1: 'X-wing,Fighter,\t\t6, 9 '\n"),
		  "text: tabs and the spaces at the end are kept");
	check(text && strstr(text, "  SPEC_183_NAME: 'New'\n") && !strstr(text, "SPEC_186"),
		  "text: no tech room text for a craft type that the stock game has no craft for");
	free(text);

	snprintf(path, sizeof path, "%s/STRINGS.TXT", stock);
	remove(path);
	check(!XwauText_Write(mod, stock, out, NULL) && !IsFile(out),
		  "text: nothing is written when a stock file is missing");
}

/* ---- Object files ------------------------------------------------------------ */

/* A small XWINGALLIANCE.EXE: a PE file whose sections hold the addresses
   that the importer reads, and nothing else. */
typedef struct FakeExe {
	unsigned char* data;
	size_t size;
} FakeExe;

static const struct {
	unsigned address, size;
} g_fakeSections[] = {
	{ 0x402000, 0x1000 },  /* the turret patch */
	{ 0x404000, 0x1000 },  /* the ejection patches */
	{ 0x408000, 0x1000 },  /* TFTC-C's engine wash patch */
	{ 0x40E000, 0x1000 },  /* TFTC-C's Mag Pulse patch */
	{ 0x412000, 0x1000 },  /* TFTC-C's splash damage patch */
	{ 0x41B000, 0x1000 },  /* the two-launcher patch */
	{ 0x41C000, 0x1000 },  /* the beam test */
	{ 0x43D000, 0x1000 },  /* three sound switches */
	{ 0x458000, 0x2000 },  /* the hangar launch switch */
	{ 0x490000, 0x1000 },  /* TFTC-C's AI shield patch */
	{ 0x4A6000, 0x4000 },  /* TFTC-C's AI patches and the AI warhead patch */
	{ 0x4E1000, 0x1000 },  /* the jamming patch */
	{ 0x4FA000, 0x3000 },  /* TFTC-C's player turn rate and convergence patches */
	{ 0x579000, 0x1000 },  /* the skirmish ejection patch */
	{ 0x5B0000, 0x50000 }, /* the craft type table, the craft records and the object type table */
};

#define FAKE_SECTIONS (sizeof g_fakeSections / sizeof g_fakeSections[0])

static unsigned char* fake_at(FakeExe* exe, unsigned address) {
	size_t raw = 0x400;
	for (size_t i = 0; i < FAKE_SECTIONS; ++i) {
		if (address >= g_fakeSections[i].address &&
			address < g_fakeSections[i].address + g_fakeSections[i].size)
			return exe->data + raw + (address - g_fakeSections[i].address);
		raw += g_fakeSections[i].size;
	}
	return NULL;
}

static void put32(unsigned char* p, unsigned value) {
	Aeron_WriteU16Le(p, value & 0xFFFF);
	Aeron_WriteU16Le(p + 2, value >> 16);
}

/* Writes the bytes at the addresses of the patches that become rules.
   `shared` applies the three patches that TFTC's and XWAU 2025's exes both
   have, and `tftc_only` the three that only TFTC's has: no pilots, no pods,
   and AI warheads that mark their target when they hit. */
static void fake_rule_patches(FakeExe* exe, bool shared, bool tftc_only) {
	static const struct {
		unsigned address;
		size_t size;
		bool tftcOnly;
		unsigned char stock[8], patched[8];
	} parts[] = {
		{ 0x4042F4, 6, true, { 0x38, 0x1D, 0x18, 0x33, 0x77, 0x00 }, { 0xEB, 0xEB, 0x90, 0x90, 0x90, 0x90 } },
		{ 0x40434B, 5, true, { 0xE8, 0xC0, 0x0A, 0x09, 0x00 }, { 0xEB, 0x94, 0x90, 0x90, 0x90 } },
		{ 0x404481,
		  7,
		  false,
		  { 0x8A, 0x0C, 0x45, 0xF1, 0xDC, 0x80, 0x00 },
		  { 0xB1, 0x09, 0x90, 0x90, 0x90, 0x90, 0x90 } },
		{ 0x404693,
		  6,
		  false,
		  { 0x8A, 0x81, 0x98, 0x00, 0x00, 0x00 },
		  { 0xB0, 0x09, 0x90, 0x90, 0x90, 0x90 } },
		{ 0x404EEB,
		  6,
		  false,
		  { 0x0F, 0x87, 0xF4, 0x00, 0x00, 0x00 },
		  { 0x90, 0xE9, 0xF4, 0x00, 0x00, 0x00 } },
		{ 0x5797B6,
		  8,
		  false,
		  { 0xC6, 0x84, 0x29, 0xC9, 0x0D, 0x00, 0x00, 0x16 },
		  { 0xC6, 0x84, 0x29, 0xC9, 0x0D, 0x00, 0x00, 0x00 } },
		{ 0x4A82E2,
		  8,
		  true,
		  { 0xC6, 0x84, 0x19, 0x8C, 0x01, 0x00, 0x00, 0x01 },
		  { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 } },
		{ 0x4E184A, 6, true, { 0x81, 0xF9, 0x00, 0x80, 0x02, 0x00 }, { 0x81, 0xF9, 0xFF, 0xFF, 0x00, 0x00 } },
		{ 0x41BC0E, 2, true, { 0x1F, 0x01 }, { 0x24, 0x01 } },
		{ 0x40215A, 2, false, { 0xA8, 0x01 }, { 0xEB, 0x27 } },
	};

	for (size_t i = 0; i < sizeof parts / sizeof parts[0]; ++i) {
		const bool apply = parts[i].tftcOnly ? tftc_only : shared;
		memcpy(fake_at(exe, parts[i].address), apply ? parts[i].patched : parts[i].stock, parts[i].size);
	}
}

/* Writes the stock or patched bytes of the patches that only TFTC-C's exe
   has. */
static void fake_classic_patches(FakeExe* exe, bool apply) {
	static const struct {
		unsigned address;
		size_t size;
		const char *stock, *patched;
	} parts[] = {
		{ 0x4A820A, 2, "\x75\x18", "\xEB\x18" },
		{ 0x4A9069, 6, "\x0F\x85\xE1\x00\x00\x00", "\x90\xE9\xE1\x00\x00\x00" },
		{ 0x4A624B, 6, "\x0F\x84\xAE\x01\x00\x00", "\xE9\xAF\x01\x00\x00\x90" },
		{ 0x412280, 3, "\x83\xEC\x40", "\xC3\x90\x90" },
		{ 0x40EA21, 2, "\x74\x65", "\xEB\x65" },
		{ 0x408E91, 6, "\x0F\x8E\x83\x00\x00\x00", "\xE9\x84\x00\x00\x00\x90" },
		{ 0x490499, 3, "\xC1\xE0\x02", "\xC1\xE0\x01" },
		{ 0x4A6A9C, 12, "\x66\x48\x66\xF7\xD8\x1B\xC0\x24\xA0\x83\xC0\x64",
		  "\xB8\x04\x00\x00\x00\xEB\x05\x90\x90\x90\x90\x90" },
		{ 0x4A6AB6, 12, "\x66\x48\x66\xF7\xD8\x1B\xC0\x24\xFB\x83\xC0\x08",
		  "\xB8\x03\x00\x00\x00\xEB\x05\x90\x90\x90\x90\x90" },
		{ 0x4A6AD0, 12, "\x66\x48\x66\xF7\xD8\x1B\xC0\x24\xFE\x83\xC0\x04",
		  "\xB8\x02\x00\x00\x00\xEB\x05\x90\x90\x90\x90\x90" },
		{ 0x4FA660, 7, "\x66\x3D\x55\x55\x73\x09\x8D", "\xB9\xFF\xFF\x00\x00\xEB\x1E" },
		{ 0x4FA70E, 5, "\xBF\x04\x00\x00\x00", "\xBF\x00\x00\x00\x00" },
		{ 0x4FA713, 2, "\x2B\xF8", "\x90\x90" },
		{ 0x4A784B, 7, "\x8A\x84\x40\x8D\xB4\x5B\x00", "\xB0\x00\x90\x90\x90\x90\x90" },
		{ 0x4FC0D3, 7, "\x8A\x84\x40\x8D\xB4\x5B\x00", "\xB0\x00\x90\x90\x90\x90\x90" },
		{ 0x41BA49, 2, "\x74\x0E", "\xEB\x0E" },
	};

	for (size_t i = 0; i < sizeof parts / sizeof parts[0]; ++i)
		memcpy(fake_at(exe, parts[i].address), apply ? parts[i].patched : parts[i].stock, parts[i].size);
}

/* Writes `tables` at the addresses of the projectile tables. */
static void fake_projectiles(FakeExe* exe, const XwauProjectileTables* t) {
	for (int i = 0; i < XWAU_GAME_PROJECTILE_TYPES; ++i) {
		put32(fake_at(exe, 0x5B64B8 + 4 * (unsigned)i), (unsigned)t->damage[i]);
		Aeron_WriteU16Le(fake_at(exe, 0x5B6528 + 2 * (unsigned)i), t->speed[i]);
		Aeron_WriteU16Le(fake_at(exe, 0x5B6560 + 2 * (unsigned)i), t->lifetime_seconds[i]);
		Aeron_WriteU16Le(fake_at(exe, 0x5B6598 + 2 * (unsigned)i), t->lifetime_fractions[i]);
		Aeron_WriteU16Le(fake_at(exe, 0x5B65D0 + 2 * (unsigned)i), (unsigned)(uint16_t)t->launch_offset[i]);
		*fake_at(exe, 0x5B6608 + (unsigned)i) = t->warhead_class[i];
		Aeron_WriteU16Le(fake_at(exe, 0x5B6628 + 2 * (unsigned)i), t->score[i]);
		*fake_at(exe, 0x5B6660 + (unsigned)i) = t->side[i];
		Aeron_WriteU16Le(fake_at(exe, 0x5B6680 + 2 * (unsigned)i), t->side_model[i]);
		*fake_at(exe, 0x5B6770 + (unsigned)i) = t->homing_profile[i];
	}
	for (int i = 0; i < XWAU_GAME_HOMING_RATES; ++i) {
		Aeron_WriteU16Le(fake_at(exe, 0x5B6790 + 2 * (unsigned)i), t->homing_turn_rates[i]);
		Aeron_WriteU16Le(fake_at(exe, 0x5B67E8 + 2 * (unsigned)i), t->homing_speed_rates[i]);
	}
}

static void fake_exe_init(FakeExe* exe) {
	exe->size = 0x400;
	for (size_t i = 0; i < FAKE_SECTIONS; ++i)
		exe->size += g_fakeSections[i].size;
	exe->data = calloc(1, exe->size);
	unsigned char* d = exe->data;
	d[0] = 'M';
	d[1] = 'Z';
	put32(d + 0x3C, 0x40);
	memcpy(d + 0x40, "PE\0\0", 4);
	Aeron_WriteU16Le(d + 0x40 + 6, (unsigned)FAKE_SECTIONS);
	Aeron_WriteU16Le(d + 0x40 + 20, 224);
	put32(d + 0x40 + 24 + 28, 0x400000);
	size_t raw = 0x400;
	for (size_t i = 0; i < FAKE_SECTIONS; ++i) {
		unsigned char* section = d + 0x40 + 24 + 224 + 40 * i;
		put32(section + 8, g_fakeSections[i].size);
		put32(section + 12, g_fakeSections[i].address - 0x400000);
		put32(section + 16, g_fakeSections[i].size);
		put32(section + 20, (unsigned)raw);
		raw += g_fakeSections[i].size;
	}
	/* The sound switches: `jmp [table + case * 4]`, every object type on case 9
	   and the TIE Fighter (5) on case 4. */
	static const unsigned cases[4] = { 0x43D458, 0x43D4F8, 0x43DCC4, 0x459678 };
	static const unsigned jumps[4] = { 0x43D117, 0x43D359, 0x43DA0C, 0x458E81 };
	static const unsigned jump_tables[4] = { 0x43D800, 0x43D840, 0x43D880, 0x459800 };
	for (int s = 0; s < 4; ++s) {
		unsigned char* jump = fake_at(exe, jumps[s]);
		jump[0] = 0xFF;
		jump[1] = 0x24;
		jump[2] = 0x85;
		put32(jump + 3, jump_tables[s]);
		memset(fake_at(exe, cases[s]), 9, 65);
		fake_at(exe, cases[s])[5 - 1] = 4;
	}
	/* The stock beam test's `jz`. */
	fake_at(exe, 0x41C6BF)[0] = 0x74;
	fake_at(exe, 0x41C6BF)[1] = 0x1E;
	/* Every object type has no list row. */
	for (int t = 0; t < 557; ++t)
		Aeron_WriteU16Le(fake_at(exe, 0x5FB240 + 24 * t + 20), 0xFFFF);
	fake_rule_patches(exe, false, false);
	fake_classic_patches(exe, false);
	fake_projectiles(exe, &kStockProjectiles);
}

/* Gives object type `t` row `row` of Spacecraft0.LST and craft record `record`. */
static void fake_type(FakeExe* exe, int t, int row, int record) {
	unsigned char* type = fake_at(exe, 0x5FB240 + 24 * t);
	type[0] = 0x02;
	Aeron_WriteU16Le(type + 18, (unsigned)record);
	Aeron_WriteU16Le(type + 20, 0);
	Aeron_WriteU16Le(type + 22, (unsigned)row);
}

/* Gives object type `t` row `row` of Equipment0.LST and no craft record. */
static void fake_equipment(FakeExe* exe, int t, int row) {
	fake_type(exe, t, row, 0xFFFF);
	Aeron_WriteU16Le(fake_at(exe, 0x5FB240 + 24 * t + 20), 1);
}

static void fake_exe_write(FakeExe* exe, const char* root) {
	char path[1100];
	snprintf(path, sizeof path, "%s/XWINGALLIANCE.EXE", root);
	WriteWholeFile(path, exe->data, exe->size);
	free(exe->data);
}

/* Writes STRINGS.TXT with the three species tables, and `long_1` as the long
   name of species record 1. */
static void write_strings(const char* root, const char* long_1) {
	char path[1100], line[128];
	snprintf(path, sizeof path, "%s/STRINGS.TXT", root);
	FILE* f = fopen(path, "wb");
	fputs("// species\r\n!KLASTBUOYSTRING!Buoy\r\n", f);
	static const char* const suffixes[3] = { "", "_PLURAL", "_SHORT" };
	for (int table = 0; table < 3; ++table)
		for (int i = 0; i < 221; ++i) {
			if (i == 0)
				snprintf(line, sizeof line, "!KSPECXW%s!%sX-wing", suffixes[table], table ? "" : "m:");
			else if (i == 1 && table == 0)
				snprintf(line, sizeof line, "!KSPEC%d!%s", i, long_1);
			else
				snprintf(line, sizeof line, "!KSPEC%d%s!%sCraft %d", i, suffixes[table],
						 table ? "" : "m:", i);
			fprintf(f, "%s\r\n", line);
		}
	fclose(f);
}

static void test_objects(const char* scratch) {
	char stock[1024], mod[1024], path[1100], out[1100];
	snprintf(stock, sizeof stock, "%s/objects_stock", scratch);
	snprintf(mod, sizeof mod, "%s/objects_mod", scratch);
	snprintf(out, sizeof out, "%s/objects_out", scratch);
	const char* roots[2] = { stock, mod };
	for (int i = 0; i < 2; ++i) {
		snprintf(path, sizeof path, "%s/FlightModels", roots[i]);
		MakeDirs(path);
		snprintf(path, sizeof path, "%s/FlightModels/Equipment0.LST", roots[i]);
		write_file(path, i == 0
							 ? "FlightModels\\Laser.opt\r\nFlightModels\\LaserRebelTurbo.opt\r\n"
							 : "FlightModels\\Laser.opt\r\nFlightModels\\LaserRebelTurbo.opt\r\n"
							   "FlightModels\\RebelTurboShort.opt\r\nFlightModels\\AuxTurboLaser307.opt\r\n");
	}
	snprintf(path, sizeof path, "%s/FlightModels/Spacecraft0.LST", stock);
	write_file(
		path,
		"FlightModels\\XWING.opt\r\n\r\nFlightModels\\Booster.opt\r\nFlightModels\\CorvetteExplode.opt\r\n"
		"FlightModels\\Bwing.opt\r\n");
	snprintf(path, sizeof path, "%s/FlightModels/Spacecraft0.LST", mod);
	write_file(path, "FlightModels\\Xwing.opt\r\nFlightModels\\TieAdvancedx1.opt\r\n"
					 "FlightModels\\CalamariHomeOne.opt\r\nFlightModels\\Bwing.opt\r\n");

	FakeExe exes[2];
	for (int i = 0; i < 2; ++i) {
		fake_exe_init(&exes[i]);
		/* Object types 1 and 2 are on the beam test; 70 and 71 aren't. */
		fake_type(&exes[i], 1, 0, 0);                        /* X-wing */
		fake_type(&exes[i], 2, 1, 1);                        /* Booster, then TIE Advanced x1 */
		fake_type(&exes[i], 70, 2, 2);                       /* CorvetteExplode */
		fake_type(&exes[i], 71, 3, 3);                       /* B-wing */
		fake_at(&exes[i], 0x5FB240 + 24 * 71 + 1)[0] = 0x81; /* not in Death Star missions */
		Aeron_WriteU16Le(fake_at(&exes[i], 0x5B0F70 + 2 * 7), 2);
		Aeron_WriteU16Le(fake_at(&exes[i], 0x5B0F70 + 2 * 9), 70);
		fake_equipment(&exes[i], 288, 1); /* two turbolasers on the same row */
		fake_equipment(&exes[i], 297, 1);
		fake_equipment(&exes[i], 280, 0); /* a laser that the mod doesn't change */
	}
	FakeExe* m = &exes[1];
	fake_at(m, 0x5FB240 + 24 * 71 + 1)[0] = 0x01; /* the B-wing loads in every mission */
	fake_at(m, 0x5FB240 + 24 * 2 + 1)[0] = 0x20;  /* type 2 only loads in Death Star missions */
	fake_equipment(m, 288, 2);                    /* both move to a new row */
	fake_equipment(m, 297, 2);
	/* A new projectile in free slot 307, with the flags of the stock lasers:
	   an OPT model that every mission loads. */
	fake_equipment(m, 307, 3);
	fake_at(m, 0x5FB240 + 24 * 307)[0] = 0x03;
	fake_at(m, 0x5FB240 + 24 * 307 + 1)[0] = 0x09;
	fake_type(m, 33, 2, 32); /* a new craft in a free slot, on the renamed row */
	fake_type(m, 34, 4, 33); /* a free slot on a row that the list doesn't have */
	Aeron_WriteU16Le(fake_at(m, 0x5B0F70 + 2 * 200), 33);
	Aeron_WriteU16Le(fake_at(m, 0x5B0F70 + 2 * 201), 34);
	put32(fake_at(m, 0x5BB480 + 987 * 0 + 21), 999); /* the X-wing's hull */
	Aeron_WriteU16Le(fake_at(m, 0x5FB240 + 24 * 71 + 16), 0x843);
	Aeron_WriteU16Le(fake_at(m, 0x5BB480 + 987 * 3 + 306), 280); /* the B-wing's first laser group */
	put32(fake_at(m, 0x5BB480 + 987 * 3 + 324), 1000);
	Aeron_WriteU16Le(fake_at(m, 0x5BB480 + 987 * 1 + 306), 282); /* the TIE Advanced x1's first laser group */
	fake_at(m, 0x5BB480 + 987 * 1 + 318)[0] = 2;
	memcpy(fake_at(m, 0x5BB480 + 987 * 1 + 50), "TieAdvancedX1", 13);
	static const unsigned cases[4] = { 0x43D458, 0x43D4F8, 0x43DCC4, 0x459678 };
	for (int s = 0; s < 4; ++s)
		fake_at(m, cases[s])[2 - 1] = 4; /* object type 2 sounds like the TIE Fighter */
	fake_at(m, 0x41C6BF)[0] = 0xEB;
	fake_at(m, 0x41C6BF)[1] = 0x29;
	fake_exe_write(&exes[0], stock);
	fake_exe_write(&exes[1], mod);

	snprintf(path, sizeof path, "%s/FlightModels/BWING.ini", mod);
	write_file(path, "[Size]\nX = 1\n[ExeCraftValues]\nGameOptions_IsHardpointsMirroring = 0\n"
					 "LaserTypeId1 = 283\nLaserSequence1 = 0x5\t; hexadecimal\nLaserSequence2 = 9\n"
					 "WarheadTypeId0 = 286\n"
					 "CounterMeasuresCount = x\nAIHitsTakenToEvade = 3\n");
	write_strings(stock, "m:Craft 1");
	write_strings(mod, "m:TIE Advanced x1");
	snprintf(path, sizeof path, "%s/SHIPLIST.TXT", stock);
	write_file(path,
			   "!SPECIES_7!*Booster,Fighter,Nonflyable,Unknown,NoSkirmish,\t\t1,2,3,4,5,6,7,8\r\n"
			   "!SPECIES_9!B-wing,Fighter,Flyable,Known,Skirmish,\t\t1,2,3,4,5,6,7,8\r\n"
			   "!SPECIES_200!*DontUseMe,Planet/asteroid,Nonflyable,Known,NoSkirmish,\t1,2,3,4,5,6,7,8\r\n"
			   "!SPECIES_201!*DontUseMe,Planet/asteroid,Nonflyable,Known,NoSkirmish,\t1,2,3,4,5,6,7,8\r\n");
	snprintf(path, sizeof path, "%s/SHIPLIST.TXT", mod);
	write_file(
		path,
		"!SPECIES_7!TIE Advanced x1,Fighter,GunnerFlyable,Known,Skirmish,\t\t1,2,3,4, 651, 246,681,279\r\n"
		"!SPECIES_9!B-wing A,Fighter,Flyable,Known,Skirmish,\t\t1,2,3,4,5,6,7,8\r\n"
		"!SPECIES_200!Home One,Starship,Nonflyable,Known,Skirmish,\t1,2,3,4,5,6,7,8\r\n"
		"!SPECIES_201!Nothing,Starship,Nonflyable,Known,Skirmish,\t1,2,3,4,5,6,7,8\r\n");
	snprintf(path, sizeof path, "%s/SPECDESC.TXT", stock);
	write_file(path, "!SPEC_7_NAME!Booster\r\n!SPEC_7_CREW!0\r\n");
	snprintf(path, sizeof path, "%s/SPECDESC.TXT", mod);
	write_file(path, "!SPEC_7_NAME!TIE Advanced x1\r\n!SPEC_7_CREW!0\r\n");
	snprintf(path, sizeof path, "%s/FRONTTXT.TXT", stock);
	write_file(path, "!STR_A!A\r\n");

	XwauTextIds moved = { 0 };
	char strings[1200];
	snprintf(strings, sizeof strings, "%s/strings.yaml", out);
	XwauGameTables* stock_tables = XwauGameTables_Load(stock);
	XwauGameTables* mod_tables = XwauGameTables_Load(mod);
	check(stock_tables && mod_tables && XwauObjects_Rename(mod, stock, stock_tables, mod_tables, &g_names) &&
			  XwauObjects_Write(mod, stock, stock_tables, mod_tables, &g_names, out, &moved) &&
			  XwauText_Write(mod, stock, strings, &moved),
		  "objects: the object type files, the craft type files and strings.yaml are written");
	const char* imported[XWAU_GAME_OBJECT_TYPES];
	check(stock_tables && mod_tables && XwauObjects_ImportedModels(stock_tables, mod_tables, imported) &&
			  strcmp(imported[70], "corvetteexplode") == 0 && strcmp(imported[33], "calamarihomeone") == 0 &&
			  strcmp(imported[2], "tieadvancedx1") == 0 && strcmp(imported[34], "") == 0,
		  "objects: the imported models keep the stock model of a row that the mod renames for a new craft");
	XwauGameTables_Free(mod_tables);
	XwauGameTables_Free(stock_tables);
	XwauObjects_FreeRenames(&g_names);

	size_t size = 0;
	snprintf(path, sizeof path, "%s/object_types/tieadvancedx1.yaml", out);
	char* text = ReadWholeFile(path, &size);
	check(text && strstr(text, "object_type: type_2\nname: tie_advanced_x1\nmodel: tieadvancedx1\n"),
		  "objects: a row that the mod renames gives `model`, and the slot is renamed after the mod's ship "
		  "list");
	check(text && strstr(text, "\nmissions: death_star\n"),
		  "objects: an object type that the mod only loads in Death Star missions gets missions: death_star");
	check(text &&
			  strstr(text, "    - {type: type_282, count: 2, kind: none, range_m: 0, cooldown_ms: 0}\n") &&
			  strstr(text, "  cockpit_name: 'TieAdvancedX1'\n") && strstr(text, "sounds_like: type_5\n"),
		  "objects: the laser groups, the cockpit name and the engine sound case");
	check(text && strstr(text, "names: {long: 'TIE Advanced x1', gender: m}\n") && !strstr(text, "ship_list"),
		  "objects: the species name of the craft record goes into `names`, and the craft type's texts don't "
		  "go into the object type file");
	free(text);
	snprintf(path, sizeof path, "%s/craft_types/tie_advanced_x1.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "craft_type: 7\nobject_type: tie_advanced_x1  # tieadvancedx1\n") &&
			  strstr(text, "ship_list: {name: 'TIE Advanced x1', category: fighter, flyable: gunner, "
						   "known: true, skirmish: true, hidden: false, icon: [651, 246, 681, 279]}\n") &&
			  strstr(text, "tech_room: {name: 'TIE Advanced x1'}\n"),
		  "objects: the craft type file has the object type with its model, the ship list line and the tech "
		  "room text, and is named after the ship list name");
	free(text);
	snprintf(path, sizeof path, "%s/craft_types/b_wing_a.yaml", out);
	text = ReadWholeFile(path, &size);
	check(
		text &&
			strstr(text,
				   "craft_type: 9\nobject_type: b_wing_a  # corvetteexplode\nship_list: {name: 'B-wing A'"),
		"objects: a craft type gets a file for a changed ship list line even when its object type has none");
	free(text);
	snprintf(path, sizeof path, "%s/object_types/xwing.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && !strstr(text, "model:") && strstr(text, "  hull: 999\n") &&
			  strstr(text, "beam_allowed: true\n"),
		  "objects: a change of case isn't a new model; the hull and the beam");
	free(text);
	snprintf(path, sizeof path, "%s/object_types/bwing.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "object_type: type_71\nflags: [player_targetable, ai_targetable]\n"),
		  "objects: [ExeCraftValues] sets the object type's flags, and the file lists the flags that are on");
	check(text && strstr(text, "\nmissions: all\n"),
		  "objects: an object type that the mod lets load in Death Star missions gets missions: all");
	check(
		text && strstr(text, "  ai_hits_to_evade: 3\n") && !strstr(text, "countermeasures") &&
			strstr(
				text,
				"  lasers:\n    - {type: type_280, count: 0, kind: none, range_m: 24.414, cooldown_ms: 0}\n"
				"    - {type: type_283, count: 0, kind: long_range_turret, range_m: 0, cooldown_ms: 0}\n") &&
			strstr(text, "  warheads:\n    - {type: type_286, count: 0, capacity: 0}\n"),
		"objects: [ExeCraftValues] sets the craft record; missing keys and values that aren't numbers keep "
		"the record's values");
	check(text &&
			  strstr(text, "    - {type: none, count: 0, kind: slow_turret, range_m: 0, cooldown_ms: 0}\n"),
		  "objects: a turret kind above 6 is slow_turret");
	free(text);
	snprintf(path, sizeof path, "%s/object_types/corvetteexplode.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "object_type: type_70\nname: b_wing_a\n") && !strstr(text, "model:"),
		  "objects: a row renamed for a new craft keeps the stock model, and the object type file only "
		  "renames the slot after the mod's ship list name");
	free(text);
	snprintf(path, sizeof path, "%s/object_types/calamarihomeone.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "object_type: type_33\nname: home_one\nmodel: calamarihomeone\n"),
		  "objects: a free slot that the mod fills gets its model and is renamed after the mod's ship "
		  "list name");
	free(text);
	snprintf(path, sizeof path, "%s/craft_types/home_one.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "craft_type: 200\nobject_type: home_one  # calamarihomeone\n") &&
			  strstr(text, "ship_list: {name: 'Home One', category: starship, flyable: false"),
		  "objects: the craft type of a new craft gets a file with its object type and its ship list line");
	free(text);
	snprintf(path, sizeof path, "%s/object_types/rebelturboshort_297.yaml", out);
	text = ReadWholeFile(path, &size);
	check(
		text && strstr(text, "object_type: type_297\nmodel: rebelturboshort\nlist: equipment\n"),
		"objects: an equipment type that the mod moves to another model gets `model` and `list: equipment`, "
		"and two types with one model get a file each");
	free(text);
	snprintf(path, sizeof path, "%s/object_types/auxturbolaser307.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "\nmodel: auxturbolaser307\nlist: equipment\n") &&
			  strstr(text, "\nalways_loaded: true\n"),
		  "objects: a free slot that the mod turns into a projectile gets its model and always_loaded: true");
	free(text);
	snprintf(path, sizeof path, "%s/object_types", out);
	size_t count = 0;
	char** names = ListDir(path, true, &count);
	check(count == 8, "objects: a free slot that the mod gives an empty row gets no file, and neither does "
					  "an equipment type that the mod doesn't change");
	FreeList(names, count);
	snprintf(path, sizeof path, "%s/craft_types", out);
	names = ListDir(path, true, &count);
	check(count == 3, "objects: a craft type whose object type loads nothing gets no file");
	FreeList(names, count);
	text = ReadWholeFile(strings, &size);
	check(
		text && !strstr(text, "SPECIES_9") && !strstr(text, "SPECIES_7") && !strstr(text, "SPEC_7_") &&
			!strstr(text, "KSPEC1:") && !strstr(text, "SPECIES_200") && !strstr(text, "SPECIES_201"),
		"objects: the texts in the object type and craft type files aren't in strings.yaml, and neither are "
		"the texts of a craft type without a craft");
	free(text);
	XwauTextIds_Free(&moved);
}

/* ---- Game files and mission files ----------------------------------------------- */

/* ---- Hangars ----------------------------------------------------------------- */

static void test_hangars(const char* scratch) {
	char game[1024], mod[1024], path[1100];
	snprintf(game, sizeof game, "%s/hangars_game", scratch);
	snprintf(mod, sizeof mod, "%s/hangars_mod", scratch);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/flight/models", mod);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/flight/models/frigate.glb", mod);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/FlightModels/Spacecraft0.LST", game);
	write_file(path, "FlightModels\\Xwing.opt\r\n");
	snprintf(path, sizeof path, "%s/FlightModels/Equipment0.LST", game);
	write_file(path, "FlightModels\\HangarMonitor.opt\r\nFlightModels\\HangarCrane.opt\r\n");
	FakeExe exe;
	fake_exe_init(&exe);
	fake_type(&exe, 1, 0, 0);
	fake_equipment(&exe, 314, 0);
	fake_equipment(&exe, 309, 1);
	fake_exe_write(&exe, game);

	snprintf(path, sizeof path, "%s/FlightModels/default.ini", game);
	write_file(path, "[HangarObjects]\nLoadDroids = 0\nShuttleModelIndex = 0\nShuttlePositionX = 2048\n"
					 "ShuttlePositionY = -4096\nHangarIff = -1\nPlayerFloorInvertedModelIndices = 1, 2\n"
					 "[HangarMap]\n314, 0, 100, 200, 2147483647, 16384, 0\n"
					 "309, 3, 4096, 0, -409, 32768, 0, NoPilot, 1\n"
					 "[HangarCamera]\nKey1_X = 4096\n");
	snprintf(path, sizeof path, "%s/FlightModels/Frigate.ini", game);
	write_file(path, "[HangarObjects]\nLoadDroid1 = 1\nShuttlePositionX = 0\n"
					 "[HangarObjects1]\nDroid2PositionZ = 409\n");
	/* A ship that the mod doesn't load, with a hangar model that isn't
	   converted. */
	snprintf(path, sizeof path, "%s/FlightModels/Cruiser.ini", game);
	write_file(path, "[HangarObjects]\nLoadDroids = 0\n");
	snprintf(path, sizeof path, "%s/FlightModels/Cruiser.opt", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/FlightModels/CruiserHangar.opt", game);
	write_file(path, "");

	ClearReportFatal();
	XwauGameTables* stock = XwauGameTables_Load(game);
	check(stock && XwauHangars_Write(game, stock, &g_names, NULL, mod), "hangars: hangars.yaml is written");
	XwauGameTables_Free(stock);
	check(ReportFatalMessage() && strstr(ReportFatalMessage(), "ShuttlePositionX and ShuttlePositionY"),
		  "hangars: a layer that sets only part of a position makes the import fail");
	ClearReportFatal();

	size_t size = 0;
	snprintf(path, sizeof path, "%s/flight/hangars.yaml", mod);
	char* text = ReadWholeFile(path, &size);
	check(text &&
			  strstr(text, "default:\n  hangar:\n    markings: command_ship\n  shuttle:\n    type: default\n"
						   "    position_m: [50, -100]\n"),
		  "hangars: the keys become settings in metres, and model index 0 is the stock shuttle");
	check(text && strstr(text, "  droids:\n    - {enabled: false}\n    - {enabled: false}\n"),
		  "hangars: LoadDroids turns both droids off");
	check(text && strstr(text, "    inverted_floor_crafts: [type_1]\n"),
		  "hangars: model indices become object types, and an index without a model is dropped");
	check(text &&
			  strstr(text,
					 "  crane_arm: {type: type_309, markings: 3, position_m: [100, 0, -9.985], "
					 "heading_degrees: 180, profile: \"NoPilot\", floor: inverted}\n"
					 "  parked:\n    - {type: type_314, position_m: [2.441, 4.883], heading_degrees: 90}\n"),
		  "hangars: the second map line is the crane arm, and a z of 2147483647 puts an object on the floor");
	check(text && strstr(text, "  cameras:\n    key_1: [100, 0, 0]\n    key_2: [0, 0, 0]\n"),
		  "hangars: a camera section gives every key that the hook reads");
	check(text && strstr(text, "  frigate:\n    droids:\n      - {enabled: false}\n    by_iff:\n      1:\n"
							   "        droids:\n          - {}\n          - {height_m: 9.985}\n"),
		  "hangars: a droid's own key is combined with the key for both droids of the layers below");
	check(text && !strstr(text, "  cruiser:\n"),
		  "hangars: a ship whose model isn't converted is left out, and its hangar model isn't needed");
	free(text);
}

static bool same_file(const char* path, const char* text) {
	size_t size = 0;
	char* data = ReadWholeFile(path, &size);
	const bool same = data && size == strlen(text) && memcmp(data, text, size) == 0;
	free(data);
	return same;
}

static void test_decimals(const char* scratch) {
	char path[1300];
	snprintf(path, sizeof path, "%s/decimals", scratch);
	FILE* f = fopen(path, "wb");
	if (f) {
		for (int steps = 512; steps <= 1536; steps += 512) {
			Xwau_WriteUnit(f, XWAU_UNIT_DEGREES, steps);
			fputc(' ', f);
		}
		Xwau_WriteDecimal(f, -0.0001);
		fclose(f);
	}
	check(same_file(path, "2.812 5.625 8.438 0"),
		  "decimals: a value halfway between two decimals is rounded to the even one on every system");
}

static void test_game_files(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300];
	snprintf(game, sizeof game, "%s/files_game", scratch);
	snprintf(stock, sizeof stock, "%s/files_stock", scratch);
	snprintf(out, sizeof out, "%s/files_out", scratch);
	static const char* const kDirs[] = { "files_game/Missions",
										 "files_game/Combat",
										 "files_game/Wave/FRONTEND/B1M1",
										 "files_game/Wave/Other",
										 "files_game/FRONTRES/Cutscene",
										 "files_stock/MISSIONS",
										 "files_stock/WAVE/FRONTEND",
										 "files_stock/FrontRes/CUTSCENE",
										 "files_game/Wave/FE_HIGH_RES",
										 "files_stock/WAVE/FE_HIGH_RES",
										 "files_game/Wave/Custom",
										 "files_stock/WAVE/MISSIONVOICE",
										 "files_game/Music",
										 "files_stock/MUSIC" };
	for (size_t i = 0; i < sizeof kDirs / sizeof kDirs[0]; ++i) {
		snprintf(path, sizeof path, "%s/%s", scratch, kDirs[i]);
		MakeDirs(path);
	}
	static const char* const kFiles[][2] = {
		{ "files_game/Missions/a.tie", "mod a" },
		{ "files_game/Missions/MISSION.LST", "same list" },
		{ "files_game/Missions/Email.txt", "mod email" },
		{ "files_game/Missions/a.ini", "settings" },
		{ "files_game/Combat/c.TIE", "mod c" },
		{ "files_game/Wave/FRONTEND/same.wav", "same voice" },
		{ "files_game/Wave/FRONTEND/B1M1/new.wav", "new voice" },
		{ "files_game/Wave/FRONTEND/changed.wav", "mod voice" },
		{ "files_game/Wave/Other/x.wav", "other sound" },
		{ "files_game/FRONTRES/Cutscene/cutscene.txt", "same table" },
		{ "files_stock/MISSIONS/A.TIE", "stock a" },
		{ "files_stock/MISSIONS/mission.lst", "same list" },
		{ "files_stock/MISSIONS/EMAIL.TXT", "stock email" },
		{ "files_stock/WAVE/FRONTEND/SAME.WAV", "same voice" },
		{ "files_stock/WAVE/FRONTEND/CHANGED.WAV", "stock voice" },
		{ "files_stock/FrontRes/CUTSCENE/CUTSCENE.TXT", "same table" },
		{ "files_game/Wave/SfxBlastNew.lst", "mod list" },
		{ "files_stock/WAVE/SFXBLASTNEW.LST", "stock list" },
		{ "files_game/Wave/OverDrive.lst", "new list" },
		{ "files_game/Wave/FE_HIGH_RES/Alarm.wav", "mod sound" },
		{ "files_stock/WAVE/FE_HIGH_RES/ALARM.WAV", "stock sound" },
		{ "files_game/hook_engine_sound.dll", "" },
		{ "files_game/Missions/b.ini",
		  "[Sounds]\nWave\\FE_High_Res\\Alarm.wav = Wave\\Custom\\Evacuate.wav\n" },
		{ "files_game/Wave/Custom/Evacuate.wav", "evacuate" },
		{ "files_game/Wave/Custom/Unused.wav", "not loaded" },
		{ "files_stock/WAVE/FRONTEND/GONE.WAV", "removed voice" },
		{ "files_stock/WAVE/FRONTEND/.hidden", "not a game file" },
		{ "files_stock/WAVE/MISSIONVOICE/V.WAV", "voice of a folder the mod lacks" },
		{ "files_game/Music/FrWin.IMC", "mod music" },
		{ "files_stock/MUSIC/FRWIN.IMC", "stock music" },
		{ "files_game/Music/StRival.IMC", "same music" },
		{ "files_stock/MUSIC/STRIVAL.IMC", "same music" },
		{ "files_game/Music/Extra.IMC", "music the game doesn't play" },
	};
	for (size_t i = 0; i < sizeof kFiles / sizeof kFiles[0]; ++i) {
		snprintf(path, sizeof path, "%s/%s", scratch, kFiles[i][0]);
		write_file(path, kFiles[i][1]);
	}
	check(XwauGameFiles_Copy(game, stock, out), "game files: copied");
	snprintf(path, sizeof path, "%s/Missions/a.tie", out);
	const bool tie = same_file(path, "mod a");
	snprintf(path, sizeof path, "%s/Combat/c.TIE", out);
	check(tie && same_file(path, "mod c"), "game files: every .tie is copied, from each mission folder");
	snprintf(path, sizeof path, "%s/Missions/Email.txt", out);
	const bool email = same_file(path, "mod email");
	snprintf(path, sizeof path, "%s/Missions/MISSION.LST", out);
	const bool list = IsFile(path);
	snprintf(path, sizeof path, "%s/FRONTRES/Cutscene/cutscene.txt", out);
	check(email && !list && !IsFile(path),
		  "game files: a list is copied only when it differs from the stock one");
	snprintf(path, sizeof path, "%s/Missions/a.ini", out);
	check(!IsFile(path), "game files: the mission settings aren't copied");
	snprintf(path, sizeof path, "%s/Wave/FRONTEND/B1M1/new.wav", out);
	const bool added = same_file(path, "new voice");
	snprintf(path, sizeof path, "%s/Wave/FRONTEND/changed.wav", out);
	const bool changed = same_file(path, "mod voice");
	snprintf(path, sizeof path, "%s/Wave/FRONTEND/same.wav", out);
	const bool same = IsFile(path);
	snprintf(path, sizeof path, "%s/Wave/Other/x.wav", out);
	check(added && changed && !same && !IsFile(path),
		  "game files: only the voices that are new or changed are copied, and no folder the game lacks");
	snprintf(path, sizeof path, "%s/Wave/SfxBlastNew.lst", out);
	const bool blast = same_file(path, "mod list");
	snprintf(path, sizeof path, "%s/Wave/FE_HIGH_RES/Alarm.wav", out);
	const bool alarm = same_file(path, "mod sound");
	snprintf(path, sizeof path, "%s/Wave/OverDrive.lst", out);
	check(blast && alarm && !IsFile(path),
		  "game files: the changed stock sounds and lists are copied, and no file the game lacks");
	snprintf(path, sizeof path, "%s/Music/FrWin.IMC", out);
	const bool music = same_file(path, "mod music");
	snprintf(path, sizeof path, "%s/Music/StRival.IMC", out);
	const bool same_music = IsFile(path);
	snprintf(path, sizeof path, "%s/Music/Extra.IMC", out);
	check(music && !same_music && !IsFile(path), "game files: only the changed stock music files are copied");
	snprintf(path, sizeof path, "%s/Wave/Custom/Evacuate.wav", out);
	const bool target = same_file(path, "evacuate");
	snprintf(path, sizeof path, "%s/Wave/Custom/Unused.wav", out);
	check(target && !IsFile(path), "game files: the files of the missions' sound replacements are copied");
	snprintf(path, sizeof path, "%s/files.yaml", out);
	size_t removed_size = 0;
	char* removed = ReadWholeFile(path, &removed_size);
	check(removed && strcmp(removed, "# Made by the OpenXWA mod importer.\n"
									 "# The original game files that the installation doesn't have.\n"
									 "removed:\n  - \"Wave/FRONTEND/GONE.WAV\"\n"
									 "  - \"Wave/MISSIONVOICE/V.WAV\"\n") == 0,
		  "game files: the stock sounds that the mod doesn't have are removed, also in folders it doesn't "
		  "have");
	free(removed);

	/* A mission's sound replacements. */
	snprintf(path, sizeof path, "%s/WAVE/HANGARVOICESFX.LST", stock);
	write_file(path, "Rebel_Pilot8/G4P8001.wav\r\nRebel_Pilot8/G4P8024.wav\r\n");
	snprintf(path, sizeof path, "%s/Missions/b.ini", game);
	write_file(path, "[Sounds]\n; comment\nWave\\FE_High_Res\\Alarm.wav = Wave\\Custom\\Evacuate.wav\n"
					 "wave\\fe_high_res\\ALARM.WAV = Wave\\Custom\\Unused.wav\n"
					 "Wave\\FE_High_Res\\Other.wav = Wave\\Custom\\Missing.wav\n"
					 "Wave\\Rebel_Pilot8\\G4P8024.wav = Wave\\Custom\\Evacuate.wav\n");
	XwauMissionSounds sounds;
	check(XwauMissionSounds_Read(game, stock, "Missions/b", true, &sounds) && sounds.count == 1 &&
			  strcmp(sounds.items[0].to, "Wave\\Custom\\Evacuate.wav") == 0,
		  "mission sounds: the first line of a path wins; a missing file and a hangar voice are left out");
	snprintf(path, sizeof path, "%s/mission_sounds.yaml", scratch);
	FILE* f = fopen(path, "wb");
	if (f) {
		XwauMissionSounds_Write(f, &sounds);
		fclose(f);
	}
	size_t size = 0;
	char* text = ReadWholeFile(path, &size);
	check(text && strcmp(text, "sounds:\n  - [\"Wave/FE_High_Res/Alarm.wav\", "
							   "\"Wave/Custom/Evacuate.wav\"]\n") == 0,
		  "mission sounds: the mission file's list");
	free(text);
	XwauMissionSounds_Free(&sounds);
}

/* Writes a .TIE file with `count` flight groups, named `names`, of craft
 * types `crafts`, with 2 craft in each wave. */
static void write_tie(const char* path, size_t count, const char* const* names, const int* crafts) {
	enum { kHeader = 0x23F0, kFlightGroup = 0xE3E, kCraft = 0x6B, kCraftCount = 0x6C };

	const size_t size = kHeader + count * kFlightGroup;
	unsigned char* data = (unsigned char*)calloc(1, size);
	if (!data)
		return;
	data[2] = (unsigned char)count;
	for (size_t i = 0; i < count; ++i) {
		memcpy(data + kHeader + i * kFlightGroup, names[i], strlen(names[i]));
		data[kHeader + i * kFlightGroup + kCraft] = (unsigned char)crafts[i];
		data[kHeader + i * kFlightGroup + kCraftCount] = 2;
	}
	WriteWholeFile(path, data, size);
	free(data);
}

static void test_stock_tour(const char* scratch) {
	char game[1024], stock[1024], path[1300];
	snprintf(game, sizeof game, "%s/tour_game", scratch);
	snprintf(stock, sizeof stock, "%s/tour_stock", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/MISSIONS", stock);
	MakeDirs(path);
	check(XwauGameFiles_HasStockTour(game, stock),
		  "stock tour: an installation without a mission list has it");

	snprintf(path, sizeof path, "%s/MISSIONS/MISSION.LST", stock);
	write_file(path, "//\r\n!BATTLE_0_HEADER![Prologue]\r\n//\r\n"
					 "0\r\n1B0M1FW.tie\r\n!MISSION_0_DESC!Transport Operations\r\n"
					 "1\r\n* 1B0M2FW.tie\r\n!MISSION_1_DESC!Weapons\r\n"
					 "//\r\n!BATTLE_1_HEADER![Battle 1]\r\n//\r\n"
					 "7\r\n* 1B1M1.tie\r\n!MISSION_7_DESC!Strike\r\n");
	snprintf(path, sizeof path, "%s/Missions/Mission.lst", game);
	write_file(path, "//\n[Prologue, renamed]\n"
					 "0\n1b0m1fw.TIE\nTransport Operations, with a fixed title\n"
					 "1\n* 1b0m2fw.TIE\n!MISSION_1_DESC!Weapons\n"
					 "[Battle 1]\n"
					 "7\n* 1B1M1.tie\nStrike\n");
	check(XwauGameFiles_HasStockTour(game, stock),
		  "stock tour: the titles, the sections, the case and the mark don't count");

	write_file(path, "0\n1B0M1FW.tie\nTransport Operations\n"
					 "1\n* 1B0M2FW.tie\nWeapons\n"
					 "8\n* 1B1M1.tie\nStrike\n");
	check(!XwauGameFiles_HasStockTour(game, stock),
		  "stock tour: a different mission number is a different tour");

	write_file(path, "0\n1B0M1FW.tie\nTransport Operations\n"
					 "1\n* 1B0M2FW.tie\nWeapons\n"
					 "7\n* 1B1M1-new.tie\nStrike\n");
	check(!XwauGameFiles_HasStockTour(game, stock),
		  "stock tour: a different mission file is a different tour");

	write_file(path, "0\n1B0M1FW.tie\nTransport Operations\n"
					 "1\n* 1B0M2FW.tie\nWeapons\n");
	check(!XwauGameFiles_HasStockTour(game, stock), "stock tour: fewer missions is a different tour");
}

static void test_mission_files(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300];
	snprintf(game, sizeof game, "%s/mf_game", scratch);
	snprintf(stock, sizeof stock, "%s/mf_stock", scratch);
	snprintf(out, sizeof out, "%s/mf_out", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/MISSIONS", stock);
	MakeDirs(path);
	/* Mission a has its own .TIE, b uses the stock one, and c has none. */
	static const char* const kModNames[] = { "Red", "Blue", "Gold" };
	static const int kModCrafts[] = { 1, 2, 3 };
	static const char* const kStockNames[] = { "Other", "Red" };
	static const int kStockCrafts[] = { 9, 1 };
	snprintf(path, sizeof path, "%s/Missions/a.tie", game);
	write_tie(path, 3, kModNames, kModCrafts);
	snprintf(path, sizeof path, "%s/MISSIONS/A.TIE", stock);
	write_tie(path, 2, kStockNames, kStockCrafts);
	snprintf(path, sizeof path, "%s/MISSIONS/B.TIE", stock);
	write_tie(path, 2, kStockNames, kStockCrafts);
	snprintf(path, sizeof path, "%s/Missions/a.ini", game);
	write_file(path, "[Objects]\nObjectProfile_fg_1 = Ace\nObjectProfile_fg_5 = Lost\n[Resdata]\n"
					 "Resdata\\Planet2.dat\nResdata\\Missing.dat\nResdata\\BACKDROP_Special.DAT\n"
					 "resdata\\planet2.DAT\n");
	/* Mission d only adds art, from its own file. */
	snprintf(path, sizeof path, "%s/Resdata", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/Resdata/Planet2.dat", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/Resdata/BACKDROP_Special.DAT", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/Missions/d.ini", game);
	write_file(path, "[Resdata]\nResdata\\Planet2.dat\n");
	snprintf(path, sizeof path, "%s/Missions/d_Resdata.txt", game);
	write_file(path, "Resdata\\BACKDROP_Special.DAT\n");
	snprintf(path, sizeof path, "%s/MISSIONS/D.TIE", stock);
	write_tie(path, 2, kStockNames, kStockCrafts);
	snprintf(path, sizeof path, "%s/Missions/b.ini", game);
	write_file(path, "[Objects]\nObjectProfile_fg_1 = Stock\n");
	snprintf(path, sizeof path, "%s/Missions/c.ini", game);
	write_file(path, "[Objects]\nObjectProfile_fg_0 = None\n");
	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "mission files: written");
	XwauMissions_Free(missions);
	size_t size = 0;
	snprintf(path, sizeof path, "%s/missions/a.yaml", out);
	char* a = ReadWholeFile(path, &size);
	/* This game has no XWINGALLIANCE.EXE, so the entries have no `craft`
	   check. */
	check(a && strstr(a, "    1: { profile: \"Ace\", name: \"Blue\" }\n") && !strstr(a, "Lost"),
		  "mission files: a selection keeps its position in the mod's .TIE, and one past its end is dropped");
	snprintf(path, sizeof path, "%s/missions/b.yaml", out);
	char* b = ReadWholeFile(path, &size);
	check(b && strstr(b, "    1: { profile: \"Stock\", name: \"Red\" }\n"),
		  "mission files: a mission without its own .TIE uses the game's");
	snprintf(path, sizeof path, "%s/missions/c.yaml", out);
	check(!IsFile(path), "mission files: a mission without a .TIE gets no file");
	check(a && strstr(a, "\nresdata: [\"planet2\", \"backdrop_special\"]\n"),
		  "mission files: resdata lists the art files that exist, once, by their mission art names");
	snprintf(path, sizeof path, "%s/missions/d.yaml", out);
	char* d = ReadWholeFile(path, &size);
	check(d && strstr(d, "\nresdata: [\"backdrop_special\"]\n") && !strstr(d, "object_profiles"),
		  "mission files: <mission>_Resdata.txt wins over the .ini, and a mission with only art gets a file");
	free(d);
	free(a);
	free(b);
}

static void test_mission_tie(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300];
	snprintf(game, sizeof game, "%s/tie_game", scratch);
	snprintf(stock, sizeof stock, "%s/tie_stock", scratch);
	snprintf(out, sizeof out, "%s/tie_out", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/MISSIONS", stock);
	MakeDirs(path);
	/* The .txt file wins over the .ini. */
	snprintf(path, sizeof path, "%s/Missions/t.ini", game);
	write_file(path, "[mission_tie]\nfg, 1, markings, 9\n");
	snprintf(path, sizeof path, "%s/Missions/t.txt", game);
	write_file(path, "fg, 3 markings, 6\n"
					 "fg, 3 markings, 6			;Grey 5\n"
					 "fg; 1; markings; 4\n"
					 "fg, 1, markings, 5\n"
					 "// fg, 1, markings, 8\n"
					 "fg, 2, iff, 2 // trailing comment\n"
					 "fg, 2, pilotvoice, Rebel_Pilot3\n"
					 "fg, 0, index, 1, markings, 7\n"
					 "fg, 0, index, 1, markings, 8\n"
					 "fg, 1, index, 3, markings, 300\n"
					 "fg, 1, index, 0, markings, 2\n"
					 "fg, 1, index, -1, markings, 2\n"
					 "fg, 9, index, 0, markings, 2\n"
					 "fg, 4, markings, abc\n"
					 "fg, 0, open_LandingGears, 1\n"
					 "fg, 0, close_SFoils, 1\n"
					 "fg, 59, markings, 1\n"
					 "craft, 5, name, Debris\n"
					 "SkipHyperspacedMessages = 1\n");
	XwauMissionTie tie;
	check(XwauMissionTie_Read(game, "Missions/t", &tie), "mission_tie: read");
	const XwauMissionTieFlightGroup* fg0 = XwauMissionTie_FlightGroup(&tie, 0);
	const XwauMissionTieFlightGroup* fg1 = XwauMissionTie_FlightGroup(&tie, 1);
	const XwauMissionTieFlightGroup* fg2 = XwauMissionTie_FlightGroup(&tie, 2);
	check(fg1 && fg1->has_markings && fg1->markings == 5,
		  "mission_tie: ';' splits words too, the last line wins, and comment lines are skipped");
	check(!XwauMissionTie_FlightGroup(&tie, 3) && !XwauMissionTie_FlightGroup(&tie, 4),
		  "mission_tie: a line with fewer than 4 words and a value that isn't a number are skipped");
	check(fg2 && fg2->has_iff && fg2->iff == 2 && fg2->has_pilot_voice &&
			  strcmp(fg2->pilot_voice, "Rebel_Pilot3") == 0 && !fg2->has_markings,
		  "mission_tie: a number is read as std::stoi reads it, so a trailing comment is ignored");
	check(tie.craft_marking_count == 5 && tie.craft_markings[0].fg == 0 && tie.craft_markings[0].craft == 1 &&
			  tie.craft_markings[0].markings == 8,
		  "mission_tie: the markings of one craft, the last line winning");
	check(fg0 && fg0->open_landing_gear && fg0->close_sfoils && fg0->open_landing_gear < fg0->close_sfoils,
		  "mission_tie: the start lines keep their order");
	check(tie.craft_lines.count == 1 && tie.settings.lines.count == 1,
		  "mission_tie: craft lines and settings are kept for their readers");
	XwauMissionTie_Free(&tie);

	/* The mission file: values by position in the mod's .TIE, which has 3
	   flight groups, so flight group 59 is dropped. */
	static const char* const kNames[] = { "Red", "Blue", "Gold" };
	static const int kCrafts[] = { 1, 2, 3 };
	snprintf(path, sizeof path, "%s/Missions/t.tie", game);
	write_tie(path, 3, kNames, kCrafts);
	/* The craft type table points craft types 1 to 3 to object types 11 to
	   13. The `craft` check is the object type's name. */
	FakeExe exe;
	fake_exe_init(&exe);
	for (int c = 1; c <= 3; ++c)
		Aeron_WriteU16Le(fake_at(&exe, 0x5B0F70 + 2 * c), (unsigned)(10 + c));
	fake_exe_write(&exe, game);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels/Spacecraft0.LST", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/FlightModels/Equipment0.LST", game);
	write_file(path, "");
	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "mission_tie: mission file written");
	XwauMissions_Free(missions);
	size_t size = 0;
	snprintf(path, sizeof path, "%s/missions/t.yaml", out);
	char* text = ReadWholeFile(path, &size);
	check(text &&
			  strstr(text,
					 "flight_groups:\n  0: { name: \"Red\", craft: type_11, craft_markings: { 1: 8 } }\n"
					 "  1: { name: \"Blue\", craft: type_12, markings: 5, craft_markings: { 0: 2, 3: 44 } }\n"
					 "  2: { name: \"Gold\", craft: type_13, iff: 2, pilot_voice: \"Rebel_Pilot3\" }\n") &&
			  !strstr(text, "59:") && !strstr(text, "9:") && !strstr(text, "-1") &&
			  strstr(text, "start: [landing_gear, sfoils]"),
		  "mission_tie: the values are written by position and checked with the object type of the craft "
		  "type. Single craft markings are keyed by craft number and cut to a byte. Flight groups that "
		  "the .TIE doesn't have and negative craft numbers are left out, and the start lines keep their "
		  "order");
	free(text);
}

static void test_turret_ignore(const char* scratch) {
	char game[1024], path[1300], txt[1300], out[1300];
	XwauCraftTurretIgnore ignore;
	snprintf(game, sizeof game, "%s/ti_game", scratch);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels/Cruiser.ini", game);
	write_file(path, "[WeaponRate]\n"
					 "Weapon281_TargetBlock = Freighter,Starship,Platform\t;Block Freighters, Starships\n"
					 "weapon283_targetblock = starfighter, Transport\n"
					 "Weapon284_TargetBlock =\n"
					 "Weapon281_TargetBlock = Starfighter\n"
					 "Weapon285_TargetBlock = Starfighter ;Warhead\n"
					 "Weapon0286_TargetBlock = Starfighter\n"
					 "Weapon400_TargetBlock = Starfighter\n"
					 "Weapon287_TargetBlock = Warhead, PlayerProjectile, OtherProjectile\n"
					 "[Hyperspace]\nWeapon288_TargetBlock = Starfighter\n");
	XwauCraft_ReadTurretIgnore(NULL, path, true, &ignore);
	check(ignore.has_list == ((1u << 1) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 7)),
		  "turret target blocks: keys in any case and an empty value count, but not a leading zero, a number "
		  "that isn't a weapon type or another section");
	check(ignore.mask[1] == ((1u << 3) | (1u << 4) | (1u << 5)) && ignore.mask[3] == (1u << 1) &&
			  ignore.mask[4] == 0,
		  "turret target blocks: the first key wins, and names are compared with case");
	check(ignore.mask[5] == (1u | XWAU_CRAFT_TURRET_IGNORE_WARHEAD) &&
			  ignore.mask[7] == ((1u << 7) | XWAU_CRAFT_TURRET_IGNORE_WARHEAD),
		  "turret target blocks: a name in the comment counts, as in the hook, and PlayerProjectile is left "
		  "out");
	snprintf(out, sizeof out, "%s/ti_model.yaml", scratch);
	FILE* f = fopen(out, "wb");
	XwauCraft_WriteTurretIgnore(f, &g_names, "", &ignore);
	fclose(f);
	check(same_file(out,
					"turret_ignore:\n  type_281: [freighter, starship, platform]\n  type_283: [transport]\n"
					"  type_284: []\n  type_285: [fighter, warhead]\n  type_287: [projectile, warhead]\n"),
		  "turret target blocks: one list for each weapon type, with genus names and warhead");
	XwauCraft_ReadTurretIgnore(NULL, path, false, &ignore);
	check(!ignore.has_list, "turret target blocks: left out when the installed hook doesn't read them");
	snprintf(txt, sizeof txt, "%s/FlightModels/CruiserWeaponRate.txt", game);
	write_file(txt, "Weapon289_TargetBlock = Platform\n");
	XwauCraft_ReadTurretIgnore(txt, path, true, &ignore);
	check(ignore.has_list == (1u << 9) && ignore.mask[9] == (1u << 5),
		  "turret target blocks: <model>WeaponRate.txt wins over the section");

	XwauCraft_ReadGlobalTurretIgnore(game, &ignore);
	check(!ignore.has_list, "turret target blocks: no global keys without the hook");
	snprintf(path, sizeof path, "%s/hook_weapon_rate.dll", game);
	write_file(path, "MZ Weapon_TargetBlock");
	snprintf(path, sizeof path, "%s/FlightModels/default.ini", game);
	write_file(path, "[WeaponRate]\nWeapon290_TargetBlock = Starship\n");
	XwauCraft_ReadGlobalTurretIgnore(game, &ignore);
	check(ignore.has_list == (1u << 10) && ignore.mask[10] == (1u << 4),
		  "turret target blocks: the global keys of default.ini");
}

static void test_gunner_seats(const char* scratch) {
	char game[1024], path[1300], txt[1300], out[1300];
	snprintf(game, sizeof game, "%s/gunner_game", scratch);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels/FalconGunner.opt", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/FlightModels/Falcon.ini", game);
	write_file(path, "[Turrets]\n"
					 "0, 19, 250, -16384, 16384, 12040, 17308, FalconGunner, 0\n"
					 "0; 19; 250; 16384; -16384; 12040; 17308; MissingGunner; 1\n"
					 "1, 2, 3\n"
					 "x, 19, 250, 0, 0, 1, 1, FalconGunner, 0\n"
					 "0, 0, 0, 0, 0, 0, 0, FalconGunner, 0\n"
					 "TurretForwardFire = 0\n");
	XwauGunnerSeats seats;
	XwauGunnerSeats_Read(game, NULL, "Falcon", NULL, path, &seats);
	check(seats.has && !seats.forward_fire && seats.count == 2 && seats.seats[0].x == 19 &&
			  seats.seats[0].y == 0 && seats.seats[0].z == 250 && seats.seats[0].mount_angle_a == 16384 &&
			  seats.seats[0].mount_angle_b == -16384 && seats.seats[0].aim_limit_a == 12040 &&
			  seats.seats[0].aim_limit_b == 17308 && strcmp(seats.seats[0].cockpit, "FalconGunner") == 0 &&
			  !seats.seats[0].inverted && seats.seats[1].inverted &&
			  strcmp(seats.seats[1].cockpit, "CorellianTransportGunner") == 0,
		  "gunner seats: the hook's field order, ';' splits too, short lines and lines with words are left "
		  "out, "
		  "a missing cockpit is the stock one, and the third seat doesn't fit");
	snprintf(out, sizeof out, "%s/gunner.yaml", scratch);
	XwauLines cockpits = { 0 };
	FILE* f = fopen(out, "wb");
	XwauGunnerSeats_Write(f, &seats, &cockpits);
	fclose(f);
	check(same_file(out,
					"gunner_seats:\n  forward_fire: false\n  seats:\n"
					"    - {position_m: [0.464, 0, 6.104], mount_pitch_degrees: 90, mount_yaw_degrees: -90, "
					"aim_limit_pitch_degrees: 66.138, aim_limit_yaw_degrees: 95.076, cockpit: falcongunner, "
					"inverted: false}\n"
					"    - {position_m: [0.464, 0, 6.104], mount_pitch_degrees: -90, mount_yaw_degrees: 90, "
					"aim_limit_pitch_degrees: 66.138, aim_limit_yaw_degrees: 95.076, cockpit: "
					"corelliantransportgunner, inverted: true}\n") &&
			  cockpits.count == 2,
		  "gunner seats: the group in metres and degrees, and its cockpits");
	XwauLines_Free(&cockpits);
	snprintf(txt, sizeof txt, "%s/FlightModels/FalconTurrets.txt", game);
	write_file(txt, "TurretForwardFire = 1\n");
	XwauGunnerSeats_Read(game, NULL, "Falcon", txt, path, &seats);
	check(seats.has && seats.forward_fire && seats.count == 0,
		  "gunner seats: <model>Turrets.txt wins, and a section without seat lines gives no seat");
	write_file(path, "[Size]\nX = 1\n");
	XwauGunnerSeats_Read(game, NULL, "Falcon", NULL, path, &seats);
	check(!seats.has, "gunner seats: no section and no record, no group");
}

static void test_weapon_stats(const char* scratch) {
	char game[1024], path[1300], out[1300];
	snprintf(game, sizeof game, "%s/weapon_stats_game", scratch);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/hook_weapon_rate.dll", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/FlightModels/default.ini", game);
	write_file(path, "[WeaponHardpointTypes]\n1\n1\n[WeaponStats]\nWeapon280_Range = 65536\n"
					 "Weapon282_DurationDecimalPart = 32768\nWeapon283_SideModel = 281\n");
	snprintf(path, sizeof path, "%s/FlightModels/Model.ini", game);
	write_file(path, "[WeaponStats]\n"
					 "My_Profile_Weapon282_Power = 900\n"
					 "Weapon282_FireRate = 47\n"
					 "Weapon282_Range = 65536\n"
					 "Weapon282_DurationIntegerPart = 2\n"
					 "Weapon289_DurationIntegerPart = 4\n"
					 "Weapon282_Player_Easy_FireRate = 39\n"
					 "weapon282_player_easy_power = 350\n"
					 "Weapon282_FireRate = 50\n"
					 "Weapon282_Speed = -1\n"
					 "Weapon289_IsPrecise = 0\n"
					 "Weapon289_DegreeOfSpreadMask = 63\n"
					 "Default_Weapon280_Power = 5\n"
					 "Weapon280_Side = 1\n"
					 "Weapon280_SideModel = 289\n"
					 "Weapon281_Side = 255\n"
					 "Weapon280_Foo = 1\n"
					 "[WarheadStats]\n"
					 "Warhead1_CapacityPercent = 50\n"
					 "Warhead2_CapacityPercent = -5\n"
					 "[EnergyStats]\n"
					 "SpeedFactorForPlayer = 12\n"
					 "[LinkingStats]\n"
					 "LaserLink = 2\n"
					 "PreventPlayerLinkedLasersIon = 1\n"
					 "[WeaponHardpointTypes]\n0\n1\n2\n");
	XwauWeaponStats stats;
	check(XwauWeaponStats_Read(game, "Model", &stats) && XwauWeaponStats_Any(&stats),
		  "weapon profiles: a model's sections are read");
	snprintf(out, sizeof out, "%s/weapon_stats.yaml", scratch);
	FILE* f = fopen(out, "wb");
	XwauWeaponStats_Write(f, &g_names, &g_stock, "  ", &stats);
	fclose(f);
	check(same_file(out, "  stats:\n"
						 "    \"my_profile\":\n"
						 "      type_282: {power: 900}\n"
						 "    default:\n"
						 "      type_280: {side: imperial, side_model: type_289}\n"
						 "      type_281: {side: none}\n"
						 "      type_282: {duration_ms: 2360, fire_rate_ms: 188, range_m: 1600, "
						 "player_easy: {power: 350, fire_rate_ms: 156}}\n"
						 "      type_289: {duration_ms: 3776, precise: false, spread_mask: 63}\n"
						 "  warhead_capacity_percent:\n"
						 "    default: {space_bomb: 50, heavy_rocket: 0}\n"
						 "  energy_speed_percent:\n"
						 "    default: {player: 12}\n"
						 "  linking:\n"
						 "    default: {laser_link: 2, prevent_player_linked_lasers_ion: true}\n"
						 "  hardpoint_kinds: {none: none, turbo_rebel_laser: warhead, empire_laser: laser, "
						 "turbo_empire_laser: laser}\n"),
		  "weapon profiles: profile names with '_', the player and difficulty forms, the first of two keys, "
		  "-1, Default and other keys left out, Side and SideModel as names, the two parts of a duration as "
		  "one key, with the global "
		  "or stock value for a missing part, the times in milliseconds, the range in metres, the energy "
		  "in percent. The model's hardpoint "
		  "kinds come before "
		  "the global ones, and only the kinds that differ from the global kinds are written");
	XwauWeaponStats_Free(&stats);
	check(XwauWeaponStats_Read(game, NULL, &stats) && stats.count == 2 && stats.items[0].index == 280 &&
			  stats.hardpoint_kind_count == 2,
		  "weapon profiles: the global sections, without their Side and SideModel keys");
	XwauWeaponStats_Free(&stats);
	snprintf(path, sizeof path, "%s/Missions/m1.ini", game);
	write_file(path, "[WeaponProfiles]\n"
					 "WeaponProfile_fg_1 = My_Profile\n"
					 "WeaponProfile_fg_1 = Other\n"
					 "WeaponProfile_fg_2 = Default\n"
					 "WeaponProfile_fg_03 = X\n"
					 "[EnergyProfiles]\n"
					 "EnergyProfile_fg_2 = Fast\n");
	XwauWeaponProfileChoices choices;
	snprintf(path, sizeof path, "Missions/m1");
	check(XwauWeaponStats_ReadChoices(game, path, &choices) && choices.count == 2 &&
			  strcmp(XwauWeaponStats_FindChoice(&choices, 1)->name[XWAU_WEAPON_STATS_STATS], "my_profile") ==
				  0 &&
			  !XwauWeaponStats_FindChoice(&choices, 2)->name[XWAU_WEAPON_STATS_STATS][0] &&
			  strcmp(XwauWeaponStats_FindChoice(&choices, 2)->name[XWAU_WEAPON_STATS_ENERGY], "fast") == 0 &&
			  !XwauWeaponStats_FindChoice(&choices, 3),
		  "weapon profiles: a mission's choices, the first of two lines, Default and keys the hook doesn't "
		  "read");
	check(XwauWeaponStats_HasProfile(game, "Model", XWAU_WEAPON_STATS_STATS, "my_profile") &&
			  !XwauWeaponStats_HasProfile(game, "Model", XWAU_WEAPON_STATS_ENERGY, "fast"),
		  "weapon profiles: the profiles that a model defines");
	f = fopen(out, "wb");
	XwauWeaponStats_WriteChoice(f, XwauWeaponStats_FindChoice(&choices, 2));
	fclose(f);
	check(same_file(out, ", energy_profile: \"fast\""), "weapon profiles: a flight group's choices");
	ClearReportFatal();
	XwauWeaponStats_ReportChoice(game, path, "Model", XwauWeaponStats_FindChoice(&choices, 2));
	check(!ReportFatalMessage(),
		  "weapon profiles: a profile that the model doesn't have is logged, and the import goes on");
	ClearReportFatal();
	XwauWeaponStats_FreeChoices(&choices);

	/* The modifier sections of a model. The .txt file wins over its section,
	   an empty section isn't a set, and a key that isn't a number is left
	   out. */
	snprintf(path, sizeof path, "%s/FlightModels/Factors.ini", game);
	write_file(path, "[WeaponStatsModifiers_Veteran]\nFireRate = 0.5\nFireRatio = 0.5\nFoo = 2\n"
					 "[WeaponStatsModifiers_Player_Ace]\n"
					 "[WeaponStatsModifiers_Player]\nPower = 1.1\n"
					 "[WeaponStatsModifiers]\nscore = 3\nRange = x\n");
	snprintf(path, sizeof path, "%s/FlightModels/FactorsWeaponStatsModifiers.txt", game);
	write_file(path, "Speed = 2\n");
	check(XwauWeaponStats_Read(game, "Factors", &stats) && XwauWeaponStats_Any(&stats),
		  "weapon factors: a model with only modifier sections has weapon values");
	f = fopen(out, "wb");
	XwauWeaponStats_Write(f, &g_names, &g_stock, "  ", &stats);
	fclose(f);
	check(same_file(out, "  factors:\n"
						 "    all: {speed: 2}\n"
						 "    player: {power: 1.10000002}\n"
						 "    veteran: {fire_rate: 0.5, fire_ratio: 0.5}\n"),
		  "weapon factors: each section with lines is a set, with its float32 factors");
	XwauWeaponStats_Free(&stats);
}

static void test_warhead_pools(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300];
	snprintf(game, sizeof game, "%s/pool_game", scratch);
	snprintf(stock, sizeof stock, "%s/pool_stock", scratch);
	snprintf(out, sizeof out, "%s/pool_out", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/MISSIONS", stock);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/Missions/w.ini", game);
	write_file(path, "[WarheadTypeCount]\n"
					 "WarheadTypeCount_fg_0_Missiles = 80\n"
					 "warheadtypecount_FG_0_missiles = 5\n"
					 "WarheadTypeCount_fg_0_ProtonTorpedos = 0 ;none\n"
					 "WarheadTypeCount_fg_0_SpaceBombs = -1\n"
					 "WarheadTypeCount_fg_1_HeavyRockets = -5\n"
					 "WarheadTypeCount_fg_1_MagPulseCount = -1\n"
					 "WarheadTypeCount_fg_01_Missiles = 3\n"
					 "WarheadTypeCount_fg_7_Missiles = 4\n");
	XwauWarheadPools pools;
	check(XwauWarheadPools_Read(game, "Missions/w", false, &pools) && pools.count == 0,
		  "warhead pools: not read without hook_weapon_rate");
	snprintf(path, sizeof path, "%s/hook_weapon_rate.dll", game);
	write_file(path, "MZ WarheadTypeCount_fg_");
	check(XwauWarheadPools_Read(game, "Missions/w", true, &pools), "warhead pools: read");
	const XwauWarheadPool* fg0 = XwauWarheadPools_Find(&pools, 0);
	const XwauWarheadPool* fg1 = XwauWarheadPools_Find(&pools, 1);
	check(fg0 && fg0->count[2] == 80 && fg0->count[3] == 0 && fg0->count[0] == -1 && fg1 &&
			  !XwauWarheadPools_Any(fg1) && !XwauWarheadPools_Find(&pools, 2),
		  "warhead pools: keys in any case, the first line wins, -1 and other negative values are left out, "
		  "and a flight group with a leading 0 is never read");
	XwauWarheadPools_Free(&pools);
	snprintf(path, sizeof path, "%s/FlightModels/default.ini", game);
	write_file(path, "[WarheadTypeCount]\nWarheadTypeCount_fg_2_IonPulse = 3\n");
	check(XwauWarheadPools_Read(game, "Missions/v", false, &pools) && pools.count == 1 &&
			  pools.items[0].fg == 2 && pools.items[0].count[7] == 3,
		  "warhead pools: a mission without lines uses the global ones");
	XwauWarheadPools_Free(&pools);
	write_file(path, "");

	static const char* const kNames[] = { "Red", "Blue", "Gold" };
	static const int kCrafts[] = { 1, 2, 3 };
	snprintf(path, sizeof path, "%s/Missions/w.tie", game);
	write_tie(path, 3, kNames, kCrafts);
	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "warhead pools: mission file written");
	XwauMissions_Free(missions);
	size_t size = 0;
	snprintf(path, sizeof path, "%s/missions/w.yaml", out);
	char* text = ReadWholeFile(path, &size);
	check(
		text &&
			strstr(text, "flight_groups:\n  0: { name: \"Red\", warheads: { missile: 80, torpedo: 0 } }\n") &&
			!strstr(text, "  1: {") && !strstr(text, "  7: {"),
		"warhead pools: written in the flight group's entry, without the flight groups that the .TIE "
		"doesn't have");
	free(text);
}

static void test_mission_settings(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300], settings[1300];
	snprintf(game, sizeof game, "%s/ms_game", scratch);
	snprintf(stock, sizeof stock, "%s/ms_stock", scratch);
	snprintf(out, sizeof out, "%s/ms_out", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/MISSIONS", stock);
	MakeDirs(path);
	static const char* const kNames[] = { "Red", "Blue" };
	static const int kCrafts[] = { 1, 2 };
	const char* const files[][2] = {
		{ "hook_mission_tie.dll", "" },
		{ "hook_engine_sound.dll", "" },
		/* The .cfg wins over Hooks.ini. */
		{ "Hook_Mission_Tie.cfg", "IsWarheadCollisionDamagesEnabled = 0\nTargetCraftKeyMethod = 1\n" },
		{ "Hooks.ini", "[hook_mission_tie]\nCanShootThroughtShieldOnHardDifficulty = 1\n" },
		{ "FlightModels/default.ini", "[Interdiction]\nRegion = 3\n" },
		{ "Missions/MISSION.LST", "//\n!BATTLE_0!"
								  "[Battle]\n//\n1\n* m1.tie\n!D1!Desc\n49\n* m49.tie\n"
								  "!D49!Desc\n50\nm50.tie\n!D50!Desc\n" },
		{ "Missions/m1.txt", "IsRedAlertEnabled = 1\nSkipObjectsMessagesIff = 255\n"
							 "ForcePlayerInTurretSeconds = 12\nKEY_O_TargetCraftFGs = 0x1, 5, abc\n"
							 "CampaignCraftsListLines = A, ,B\nCampaignCraftsListLinesTop = 140\t\t;top\n"
							 "isredalertenabled = 0\n" },
		{ "Missions/m1_Interdiction.txt", "Region = 1;2\n" },
	};
	for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) {
		snprintf(path, sizeof path, "%s/%s", game, files[i][0]);
		write_file(path, files[i][1]);
	}
	snprintf(path, sizeof path, "%s/Missions/m1.tie", game);
	write_tie(path, 2, kNames, kCrafts);
	snprintf(path, sizeof path, "%s/Missions/m50.tie", game);
	write_tie(path, 2, kNames, kCrafts);
	/* m49 isn't in the mod, only in its list. */
	snprintf(path, sizeof path, "%s/MISSIONS/m49.tie", stock);
	write_tie(path, 2, kNames, kCrafts);

	snprintf(settings, sizeof settings, "%s/flight.yaml", scratch);
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\nrules:\n"
								  "  reset_combat_music_at_mission_load: true\n"
								  "  hangar_red_alert_any_mothership: true\nmission_settings:\n"
								  "  warhead_collision_damage: false\n"
								  "  hyperspace_regions: {3: {arrival_sound: abort}}\n"),
		  "mission settings: the hook's rules, and the global settings as defaults");
	snprintf(path, sizeof path, "%s/Hook_Mission_Tie.cfg", game);
	write_file(path, "IsWarheadCollisionDamagesEnabled = 0\nTargetCraftKeyMethod = 1\n"
					 "IsMissionRanksModifierEnabled = 0\n");
	size_t settings_size = 0;
	char* settings_text = XwauFlightSettings_Write(game, &g_names, &g_stock, settings)
							  ? ReadWholeFile(settings, &settings_size)
							  : NULL;
	check(settings_text && strstr(settings_text, "  no_difficulty_rank_changes: true\n"),
		  "mission settings: a ranks modifier turned off keeps the ranks at every difficulty");
	free(settings_text);
	write_file(path, "IsWarheadCollisionDamagesEnabled = 0\nTargetCraftKeyMethod = 1\n");

	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "mission settings: files written");
	XwauMissions_Free(missions);
	size_t size = 0;
	snprintf(path, sizeof path, "%s/missions/m1.yaml", out);
	char* m1 = ReadWholeFile(path, &size);
	snprintf(path, sizeof path, "%s/missions/m49.yaml", out);
	char* m49 = ReadWholeFile(path, &size);
	snprintf(path, sizeof path, "%s/missions/m50.yaml", out);
	char* m50 = ReadWholeFile(path, &size);
	check(m1 && strstr(m1, "settings:\n  red_alert: true\n  skip_arrival_messages_iff: all\n"
						   "  force_player_in_turret: \"0:00:12\"\n"
						   "  target_key: { flight_groups: [1], method: cycle, only_not_inspected: false }\n"
						   "  order_of_battle:\n    lines:\n      - \"A\"\n      - \"\"\n      - \"B\"\n"
						   "    top: 140\n"
						   "  hyperspace_regions: {1: {arrival_sound: abort}, 2: {arrival_sound: abort}}\n"),
		  "mission settings: the first line wins, numbers are read as std::stoi reads them, a word of "
		  "spaces is an empty line, and flight groups that the .TIE doesn't have are left out");
	check(m49 && strstr(m49, "settings:\n  hide_hyperspace_exit_messages: true\n"
							 "  hide_friendly_arrival_messages: true\n"),
		  "mission settings: mission 49 skips the \"entering area\" messages too, even when the mod doesn't "
		  "change it");
	check(m50 && strstr(m50, "settings:\n  damage_through_shields_on_hard: true\n"),
		  "mission settings: in mission 50, shots damage components through the shields on Hard");
	free(m1);
	free(m49);
	free(m50);
}

static void test_model_swaps(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300];
	snprintf(game, sizeof game, "%s/sw_game", scratch);
	snprintf(stock, sizeof stock, "%s/sw_stock", scratch);
	snprintf(out, sizeof out, "%s/sw_mod/flight/missions", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/sw_mod/flight/models", scratch);
	MakeDirs(path);
	MakeDirs(stock);
	const char* const files[][2] = {
		{ "FlightModels/Spacecraft0.LST", "FlightModels\\SuperStarDestroyer.opt\nFlightModels\\Tug.opt\n" },
		{ "FlightModels/SuperStarDestroyerRecentered.opt", "" },
		{ "FlightModels/OnlyOpt.opt", "" },
		{ "Missions/s.ini",
		  "[Objects]\nObjectProfile_fg_1 = Aeron\n"
		  "FlightModels\\SuperStarDestroyer.opt = FlightModels\\SuperStarDestroyerRecentered.opt\n"
		  "flightmodels\\superstardestroyer.OPT = FlightModels\\OnlyOpt.opt\n"
		  "FlightModels\\Unknown.opt = FlightModels\\SuperStarDestroyerRecentered.opt\n"
		  "FlightModels\\Tug.opt = FlightModels\\OnlyOpt.opt\n"
		  "FlightModels\\TugCockpit.opt = FlightModels\\Missing.opt\n"
		  "Models/X.opt = FlightModels\\SuperStarDestroyerRecentered.opt\n" },
	};
	for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) {
		snprintf(path, sizeof path, "%s/%s", game, files[i][0]);
		write_file(path, files[i][1]);
	}
	snprintf(path, sizeof path, "%s/sw_mod/flight/models/superstardestroyerrecentered.glb", scratch);
	write_file(path, "");
	static const char* const kNames[] = { "Red", "Blue" };
	static const int kCrafts[] = { 1, 2 };
	snprintf(path, sizeof path, "%s/Missions/s.tie", game);
	write_tie(path, 2, kNames, kCrafts);
	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "model swaps: mission file written");
	XwauMissions_Free(missions);
	size_t size = 0;
	snprintf(path, sizeof path, "%s/missions/s.yaml", out);
	char* text = ReadWholeFile(path, &size);
	check(text &&
			  strstr(text, "model_swaps:\n  superstardestroyer: superstardestroyerrecentered\n"
						   "  unknown: superstardestroyerrecentered\n") &&
			  !strstr(text, "tug"),
		  "model swaps: the first line for a model wins, in any case, and swaps whose target doesn't exist "
		  "or has no GLB, or whose source the game never loads, are dropped");
	free(text);
}

static void test_craft_names(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300];
	snprintf(game, sizeof game, "%s/cn_game", scratch);
	snprintf(stock, sizeof stock, "%s/cn_stock", scratch);
	snprintf(out, sizeof out, "%s/cn_mod/flight/missions", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	MakeDirs(stock);
	/* Records 70 and 71 have the models of rows 0 and 1, and craft type 26 is
	   object type 10, record 70. Record 72 has no object type. */
	FakeExe exe;
	fake_exe_init(&exe);
	fake_type(&exe, 10, 0, 70);
	fake_type(&exe, 11, 1, 71);
	Aeron_WriteU16Le(fake_at(&exe, 0x5B0F70 + 2 * 26), 10);
	fake_exe_write(&exe, game);
	const char* const files[][2] = {
		{ "FlightModels/Spacecraft0.LST",
		  "FlightModels\\ContainerBrick.opt\r\nFlightModels\\ContainerHexBox.opt\r\n" },
		{ "FlightModels/Equipment0.LST", "" },
		{ "Missions/c.ini", "[mission_tie]\ncraft, 70, name, ISD A\ncraft, 70, name, ISD B\n"
							"craft, 70, shortname, ISD\ncraft, 70, mapicon, 1, 2, 3, 4\n"
							"craft, 71, specname, Spec\ncraft, 72, name, Nothing\ncraft, 300, name, Far\n"
							"craft, 70, bogus, 5\n" },
	};
	for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) {
		snprintf(path, sizeof path, "%s/%s", game, files[i][0]);
		write_file(path, files[i][1]);
	}
	static const char* const kNames[] = { "Brick" };
	static const int kCrafts[] = { 26 };
	snprintf(path, sizeof path, "%s/Missions/c.tie", game);
	write_tie(path, 1, kNames, kCrafts);
	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "craft names: mission file written");
	XwauMissions_Free(missions);
	size_t size = 0;
	snprintf(path, sizeof path, "%s/missions/c.yaml", out);
	char* text = ReadWholeFile(path, &size);
	check(
		text &&
			strstr(text,
				   "craft_names:\n"
				   "  containerbrick: { ship_list: \"ISD B\", short_name: \"ISD\", map_icon: [1, 2, 3, 4] }\n"
				   "  containerhexbox: { name: \"Spec\" }\n") &&
			!strstr(text, "Nothing") && !strstr(text, "Far"),
		"craft names: by model, the last line winning, without records that no object type uses or that "
		"XWAU ignores");
	free(text);
}

static void test_front_planet(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300];
	snprintf(game, sizeof game, "%s/fp_game", scratch);
	snprintf(stock, sizeof stock, "%s/fp_stock", scratch);
	snprintf(out, sizeof out, "%s/fp_mod/flight/missions", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/Resdata", game);
	MakeDirs(path);
	MakeDirs(stock);
	const char* const files[][2] = {
		{ "hook_concourse.dll", "" },
		{ "RESDATA.TXT", "Resdata\\FrontPlanet.dat\nResdata\\Missing.dat\n" },
		{ "Missions/a.ini",
		  "[concourse]\nfrontplanetindex = 15010\nFrontPlanetPositionX = -150\nFrontPlanetPositionY = 0x4E\n"
		  "FrontPlanetPositionY = 5\n" },
		{ "Missions/b_concourse.txt", "FrontPlanetIndex = 15115\n" },
		{ "Missions/b.ini", "[concourse]\nFrontPlanetPositionX = 5\n" },
		{ "Missions/c.ini", "[concourse]\nFrontPlanetIndex = -1\nFrontPlanetPositionX = abc\n" },
	};
	for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) {
		snprintf(path, sizeof path, "%s/%s", game, files[i][0]);
		write_file(path, files[i][1]);
	}
	/* A DAT with groups 15010 (one image) and 15011 (none): the file header,
	   4 bytes, then a 12-byte header for each group. */
	uint8_t dat[22 + 2 * 12] = { 0x57, 0x23, 0x06, 0x57, 0x56, 0x23, 0x02, 0x56, 0, 0, 2 };
	Aeron_WriteU16Le(dat + 22, 15010);
	Aeron_WriteU16Le(dat + 24, 1);
	Aeron_WriteU16Le(dat + 34, 15011);
	snprintf(path, sizeof path, "%s/Resdata/FrontPlanet.dat", game);
	FILE* f = fopen(path, "wb");
	check(f && fwrite(dat, 1, sizeof dat, f) == sizeof dat && fclose(f) == 0, "front planet: DAT written");
	static const char* const kNames[] = { "Red" };
	static const int kCrafts[] = { 1 };
	for (const char* m = "abc"; *m; ++m) {
		snprintf(path, sizeof path, "%s/Missions/%c.tie", game, *m);
		write_tie(path, 1, kNames, kCrafts);
	}
	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "front planet: mission files written");
	XwauMissions_Free(missions);
	size_t size = 0;
	snprintf(path, sizeof path, "%s/missions/a.yaml", out);
	char* text = ReadWholeFile(path, &size);
	check(text && strstr(text, "concourse:\n  front_planet: { position: [-600, 234], image: 15010 }\n"),
		  "front planet: the keys are found in any case, the first line wins, numbers are read in base 0, "
		  "and the position is in design pixels");
	free(text);
	snprintf(path, sizeof path, "%s/missions/b.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "concourse:\n  front_planet: { image: 15115 }\n"),
		  "front planet: <mission>_concourse.txt wins over the .ini, and a group that no DAT has is kept");
	free(text);
	snprintf(path, sizeof path, "%s/missions/c.yaml", out);
	check(!IsFile(path), "front planet: -1 and values that aren't numbers aren't written");
}

static void test_flight_settings(const char* scratch) {
	char game[1024], path[1300], settings[1300];
	snprintf(game, sizeof game, "%s/fs_game", scratch);
	MakeDirs(game);
	snprintf(settings, sizeof settings, "%s/flight.yaml", scratch);
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\n"),
		  "flight settings: without the backdrop hook, only the header");
	snprintf(path, sizeof path, "%s/Hook_Backdrops.dll", game);
	write_file(path, "");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings,
						"# Made by the OpenXWA mod importer.\nbackdrops:\n  extra_planets:\n    - { ids: "
						"[104, 255], image_groups: [6304, 6455] }\n"),
		  "flight settings: the backdrop hook makes backdrop ids 104 to 255 planets");
	remove(path);
	snprintf(path, sizeof path, "%s/ddraw.dll", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/SSAO.cfg", game);
	write_file(path, "ssao_enabled = 1\n;headlights_angle = 40\n headlights_col = 0.85, 0.85, 0.9\n"
					 "HEADLIGHTS_ANGLE = 25\nheadlights_pos = 1, 2\n");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\nheadlights:\n  position_m: [0, 0, "
								  "20]\n  color: [0.944, 0.944, 1]\n  power_w: 1314756\n  angle_degrees: 25\n"
								  "  auto_turn_on: true\n"),
		  "flight settings: the headlights of SSAO.cfg, as a tint and a power in watts that gives ddraw's "
		  "light at 50 m");
	write_file(path, "headlights_col = 0.85, 0.85, 0.9\n");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\n"),
		  "flight settings: no headlights without ssao_enabled");
	snprintf(path, sizeof path, "%s/hook_opt_limit.dll", game);
	write_file(path, "MZ");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\n"),
		  "flight settings: no engine glow rule from a hook_opt_limit.dll without the feature");
	write_file(path, "MZ EngineGlows.txt");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\nrules:\n"
								  "  classic_hide_destroyed_engine_glows: true\n"),
		  "flight settings: hook_opt_limit.dll with [EngineGlows] hides the glows of destroyed meshes");
	remove(path);
	char hooks[1300];
	snprintf(path, sizeof path, "%s/hook_weapon_color.dll", game);
	write_file(path, "");
	snprintf(hooks, sizeof hooks, "%s/Hooks.ini", game);
	write_file(hooks, "[hook_weapon_color]\nWeaponImpactColor_3100 = 0xFF112233\n");
	size_t size = 0;
	char* text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text &&
			  strstr(text,
					 "weapons:\n  impact: {type_280: 0xff0000, type_281: 0xff0000, type_282: 0x00ff00, ") &&
			  strstr(text, "type_284: 0x112233") && strstr(text, "type_307: 0xffff00}\n"),
		  "flight settings: hook_weapon_color tints every impact, with the hook's defaults and Hooks.ini");
	check(text && !strstr(text, "weapon_iff_swap"),
		  "flight settings: no weapon switch rule from a hook_weapon_color.dll without the feature");
	free(text);
	write_file(path, "MZ WeaponSwitchBasedOnIff");
	text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text && strstr(text, "rules:\n  weapon_iff_swap: none\n"),
		  "flight settings: hook_weapon_color turns the weapon switch off by default");
	free(text);
	write_file(hooks, "[hook_weapon_color]\nWeaponSwitchBasedOnIff = 1\n");
	text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text && strstr(text, "rules:\n  weapon_iff_swap: all\n"),
		  "flight settings: WeaponSwitchBasedOnIff = 1 in Hooks.ini swaps every shot");
	free(text);
	remove(path);
	remove(hooks);
	snprintf(path, sizeof path, "%s/hook_jamming.dll", game);
	write_file(path, "MZ IsJammingEnabled");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\nrules:\n"
								  "  super_star_destroyer_jamming: true\n"),
		  "flight settings: hook_jamming makes the Super Star Destroyer jam");
	snprintf(hooks, sizeof hooks, "%s/hook_jamming.cfg", game);
	write_file(hooks, "; IsJammingEnabled = 0 or 1\nIsJammingEnabled = 0\n");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\nrules:\n"
								  "  player_weapon_jamming: false\n"),
		  "flight settings: IsJammingEnabled = 0 turns jamming off");
	remove(path);
	remove(hooks);
	snprintf(path, sizeof path, "%s/hook_weapon_type.dll", game);
	write_file(path, "MZ To call the hook that sets the warhead menu");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\nrules:\n"
								  "  two_launcher_fixes: true\n"),
		  "flight settings: hook_weapon_type fixes craft with two warhead launchers");
	write_file(path,
			   "MZ To call the hook that sets the warhead menu To call the hook that fixes missile count");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\nrules:\n"
								  "  two_launcher_fixes: true\n  starship_missile_defense_any_warhead: true\n"
								  "  weapon_rack_count_from_record: true\n"),
		  "flight settings: TFTC's hook_weapon_type also changes the missile defense and the rack count");
	remove(path);
	snprintf(path, sizeof path, "%s/hook_dock.dll", game);
	write_file(path, "MZ");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings,
						"# Made by the OpenXWA mod importer.\ndocking:\n"
						"  dock_to_small_sets_big: true\n  ai_offsets_own_dock_point: true\n"
						"  carried_offsets_carrier_dock_point: true\n  player_approach_height: true\n"
						"  player_snaps_to_target_orientation: true\n"),
		  "flight settings: hook_dock changes how craft dock");
	remove(path);
}

/* Writes the flight settings of `game` to `settings` and returns their text,
 * or NULL. */
static char* flight_settings_text(const char* game, const char* settings) {
	size_t size = 0;
	return XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size)
																		: NULL;
}

/* ---- Exe patches ------------------------------------------------------------- */

static void test_exe_patches(const char* scratch) {
	char game[1024], settings[1300];
	snprintf(game, sizeof game, "%s/exe_patches_game", scratch);
	MakeDirs(game);
	snprintf(settings, sizeof settings, "%s/exe_patches.yaml", scratch);
	static const char* const rules[9] = {
		"  no_pilot_ejections: true\n",
		"  no_escape_pod_ejections: true\n",
		"  ejected_craft_team_9: true\n",
		"  ejected_craft_skip_setup: true\n",
		"  skirmish_ejections: true\n",
		"  ai_warheads_attack_on_hit: true\n",
		"  one_jamming_beam_stops_turrets: true\n",
		"  two_launcher_advanced_missiles: true\n",
		"  no_turret_idle_spin: true\n",
	};
	static const char* const classic_rules[11] = {
		"  no_top_ai_dual_warheads: true\n",
		"  no_turret_warhead_self_defense: true\n",
		"  no_turret_warhead_escort_defense: true\n",
		"  no_explosion_splash_damage: true\n",
		"  no_engine_wash: true\n",
		"  ai_shields_charge_to_full: true\n",
		"  player_attacker_limit_by_difficulty: true\n",
		"  no_throttle_turn_rate: true\n",
		"  no_energy_turn_rate: true\n",
		"  no_ai_laser_convergence: true\n",
		"  no_player_laser_convergence: true\n",
	};

	/* The rules expected for each exe. */
	static const struct {
		bool shared, tftcOnly;
		bool expected[9];
		const char* what;
	} cases[] = {
		{ false,
		  false,
		  { false, false, false, false, false, false, false, false, false },
		  "exe patches: the stock exe gets no rules" },
		{ true,
		  true,
		  { true, true, true, true, true, true, true, true, true },
		  "exe patches: TFTC's exe gets all nine rules" },
		{ true,
		  false,
		  { false, false, true, true, true, false, false, false, true },
		  "exe patches: XWAU 2025's exe gets the rules for ejected craft and the turret rule" },
	};

	for (size_t c = 0; c < sizeof cases / sizeof cases[0]; ++c) {
		FakeExe exe;
		fake_exe_init(&exe);
		fake_rule_patches(&exe, cases[c].shared, cases[c].tftcOnly);
		fake_exe_write(&exe, game);
		char* text = flight_settings_text(game, settings);
		bool ok = text != NULL;
		for (int r = 0; ok && r < 9; ++r)
			ok = (strstr(text, rules[r]) != NULL) == cases[c].expected[r];
		for (int r = 0; ok && r < 11; ++r)
			ok = !strstr(text, classic_rules[r]);
		check(ok && !strstr(text, "mag_pulse"), cases[c].what);
		free(text);
	}
	/* TFTC-C's exe has the TFTC patches and 12 more. Without a
	   hook_weapon_lock, its Mag Pulse patch gives drain_only. */
	{
		FakeExe exe;
		fake_exe_init(&exe);
		fake_rule_patches(&exe, true, true);
		fake_classic_patches(&exe, true);
		fake_exe_write(&exe, game);
		char* text = flight_settings_text(game, settings);
		bool ok = text != NULL;
		for (int r = 0; ok && r < 9; ++r)
			ok = strstr(text, rules[r]) != NULL;
		for (int r = 0; ok && r < 11; ++r)
			ok = strstr(text, classic_rules[r]) != NULL;
		check(ok && strstr(text, "\nmag_pulse: {drain_only: true}\n"),
			  "exe patches: TFTC-C's exe gets 20 rules and drain_only");
		free(text);
	}
	/* The exe has only one of the two parts of the team patch, and unknown
	   code where the pod patch goes. Both patches are left out, and the
	   other patches still give their rules. */
	FakeExe exe;
	fake_exe_init(&exe);
	fake_rule_patches(&exe, true, true);
	memcpy(fake_at(&exe, 0x404693), "\x8A\x81\x98\x00\x00\x00", 6);
	memcpy(fake_at(&exe, 0x40434B), "\x90\x90\x90\x90\x90", 5);
	fake_exe_write(&exe, game);
	char* text = flight_settings_text(game, settings);
	check(text && strstr(text, rules[0]) && !strstr(text, rules[1]) && !strstr(text, rules[2]) &&
			  strstr(text, rules[3]) && strstr(text, rules[4]) && strstr(text, rules[5]),
		  "exe patches: a patch with unknown code or with only some of its parts is left out");
	free(text);
}

/* ---- Formations -------------------------------------------------------------- */

/* Writes `count` int16 values at `address` of the fake exe. */
static void fake_int16s(FakeExe* exe, unsigned address, const int16_t* values, size_t count) {
	for (size_t i = 0; i < count; ++i)
		Aeron_WriteU16Le(fake_at(exe, address + 2 * (unsigned)i), (unsigned)(uint16_t)values[i]);
}

static void test_formations(const char* scratch) {
	char game[1024], settings[1300];
	snprintf(game, sizeof game, "%s/formations_game", scratch);
	MakeDirs(game);
	snprintf(settings, sizeof settings, "%s/formations.yaml", scratch);
	FakeExe exe;
	fake_exe_init(&exe);
	fake_exe_write(&exe, game);
	char* text = flight_settings_text(game, settings);
	check(text && !strstr(text, "formations"), "formations: none when the exe has the stock tables");
	free(text);
	/* TFTC's Finger Four (formation 1), and formation 2 with new slots and a
	   divisor of 0. */
	static const int16_t side[6] = { 0, -2, 4, 5, -4, -5 }, forward[6] = { 0, -2, -4, -5, -4, -5 },
						 up[6] = { 0, -1, 2, 1, 3, 2 }, divisor = 1;
	fake_exe_init(&exe);
	fake_int16s(&exe, XWAU_GAME_FORMATION_SIDE + 12, side, 6);
	fake_int16s(&exe, XWAU_GAME_FORMATION_FORWARD + 12, forward, 6);
	fake_int16s(&exe, XWAU_GAME_FORMATION_UP + 12, up, 6);
	fake_int16s(&exe, XWAU_GAME_FORMATION_DIVISORS + 2, &divisor, 1);
	fake_int16s(&exe, XWAU_GAME_FORMATION_SIDE + 24, side, 6);
	fake_exe_write(&exe, game);
	text = flight_settings_text(game, settings);
	check(text &&
			  strstr(text,
					 "\nformations:\n  1:\n    slots: [[0, 0, 0], [-2, -2, -1], [4, -4, 2], [5, -5, 1], "
					 "[-4, -4, 3], [-5, -5, 2]]\n    divisor: 1\n") &&
			  !strstr(text, "  2:\n    slots"),
		  "formations: a changed formation is written, and one with a divisor of 0 is left out");
	free(text);
}

/* ---- Projectile tables ------------------------------------------------------- */

static void test_projectiles(const char* scratch) {
	char game[1024], settings[1300];
	snprintf(game, sizeof game, "%s/projectiles_game", scratch);
	MakeDirs(game);
	snprintf(settings, sizeof settings, "%s/projectiles.yaml", scratch);
	FakeExe exe;
	fake_exe_init(&exe);
	fake_exe_write(&exe, game);
	char* text = flight_settings_text(game, settings);
	check(text && !strstr(text, "projectiles:") && !strstr(text, "homing_profiles:"),
		  "projectiles: none when the exe has the stock tables");
	free(text);
	/* TFTC-R's changes, a side the game has no name for, and a homing row. */
	XwauProjectileTables mod = kStockProjectiles;
	mod.warhead_class[16] = 2;
	mod.lifetime_seconds[24] = 2500;
	mod.lifetime_fractions[24] = 1;
	mod.launch_offset[20] = 1;
	mod.score[8] = 921;
	mod.side[3] = 7;
	mod.homing_turn_rates[8] = 100;
	fake_exe_init(&exe);
	fake_projectiles(&exe, &mod);
	fake_exe_write(&exe, game);
	text = flight_settings_text(game, settings);
	check(text &&
			  strstr(text, "\nprojectiles:\n  type_288: {score: 921}\n  type_296: {warhead_class: 2}\n"
						   "  type_300: {launch_offset_m: 0.024}\n"
						   "  type_304: {life_seconds: 2500, life_fraction: 1}\n") &&
			  !strstr(text, "type_283"),
		  "projectiles: the changed entries are written, and a side the game has no name for is left out");
	check(text && strstr(text, "\nhoming_profiles:\n  1: {turn_rates: [0, 100, 0, 0, 0, 0, 0], speed_rates: "
							   "[0, 0, 0, 0, 0, 0, 0]}\n"),
		  "projectiles: a changed homing row is written whole");
	free(text);
}

/* ---- hook_hangars craft selection --------------------------------------------- */

static void test_hangar_crafts(const char* scratch) {
	char game[1024], path[1300], settings[1300];
	snprintf(game, sizeof game, "%s/hangar_crafts_game", scratch);
	MakeDirs(game);
	snprintf(settings, sizeof settings, "%s/hangar_crafts.yaml", scratch);
	snprintf(path, sizeof path, "%s/CraftSelectionFighters.txt", game);
	write_file(path, "; ModelIndex_005_0_4_TIEFIGHTER\n5\n\n  6  \nwing\n0\n9999\n6\n28 ; x1\n");
	snprintf(path, sizeof path, "%s/craftselectiontransports.txt", game);
	write_file(path, "; nothing\n");
	char* text = flight_settings_text(game, settings);
	check(text && !strstr(text, "hangar_crafts"), "hangar crafts: nothing without hook_hangars.dll");
	free(text);
	snprintf(path, sizeof path, "%s/hook_hangars.dll", game);
	write_file(path, "MZ");
	const char* renames[XWAU_GAME_OBJECT_TYPES] = { 0 };
	renames[28] = "tie_advanced_x1";
	g_names.object_type_renames = renames;
	text = flight_settings_text(game, settings);
	g_names.object_type_renames = NULL;
	check(text &&
			  strstr(text, "\nhangar_crafts:\n  fighters: [type_5, type_6, tie_advanced_x1]\n"
						   "  transports: []\n") &&
			  !strstr(text, "  all:"),
		  "hangar crafts: the files become lists of object types, without bad lines, unknown types and "
		  "repeats, an empty file gives an empty list, and a missing file gives no key");
	free(text);
}

/* ---- hook_weapon_lock --------------------------------------------------------- */

/* Writes `text` into `path` and returns the craft's `ai_attack` group, or
   NULL. The caller frees it. */
static char* ai_attack_text(const char* game, const char* path, const char* out, const char* text,
							const XwauWeaponLockFeatures* features) {
	XwauAiAttack attack;
	size_t size = 0;
	write_file(path, text);
	if (!XwauAiAttack_Read(game, NULL, path, features, &attack))
		return NULL;
	FILE* f = fopen(out, "wb");
	if (attack.has)
		XwauAiAttack_Write(f, &g_names, &attack);
	fclose(f);
	XwauAiAttack_Free(&attack);
	return ReadWholeFile(out, &size);
}

static void test_weapon_lock(const char* scratch) {
	char game[1024], path[1300], out[1300], dll[1300], settings[1300];
	snprintf(game, sizeof game, "%s/wl_game", scratch);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels/ShipYard.opt", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/FlightModels/TieFighter.ini", game);
	snprintf(out, sizeof out, "%s/wl_out.yaml", scratch);
	snprintf(dll, sizeof dll, "%s/hook_weapon_lock.dll", game);
	snprintf(settings, sizeof settings, "%s/wl_flight.yaml", scratch);

	XwauWeaponLockFeatures features;
	check(!XwauWeaponLock_Features(game, &features) && !features.attack_break && !features.global_lock,
		  "weapon lock: no features without hook_weapon_lock.dll");
	write_file(dll, "MZ AILockDistance1_Starship");
	check(XwauWeaponLock_Features(game, &features) && features.global_lock && !features.attack_break &&
			  !features.avoid_hits && !features.mag_pulse,
		  "weapon lock: TFTC's DLL only has the global [WarheadLock] keys");
	write_file(dll, "MZ AILockDistance1_Starship AttackBreakDistance AIAvoidHitOrder WeaponLockBehaviors");
	check(XwauWeaponLock_Features(game, &features) && features.global_lock && features.attack_break &&
			  features.avoid_hits && features.mag_pulse,
		  "weapon lock: the newest DLL has every feature");

	char* text =
		ai_attack_text(game, path, out,
					   "[AttackBreakDistance]\nwarhead = 2048 ;50 m\nSmallObject_NoviceRank = -5\n"
					   "SmallObject_AceRank = 0x1000\nLargeObject_MaxDistance = -100\n"
					   "Model_ShipYard = 0\nmodel_shipyard = 999\nModel_Unknown = 5\n"
					   "MaxRange_Officer = 8192\nMaxRange_Ace = far\nAIAvoidHitOrder = 0\nSpeed = 3\n",
					   &features);
	check(text && strcmp(text, "ai_attack:\n  break_range_m: {warhead: 50, small: {novice: 0, ace: 100}, "
							   "big_max: -2.441, target_offset: {shipyard: 0}}\n  laser_range_m: {officer: "
							   "200}\n  avoid_hits: false\n") == 0,
		  "ai attack: each key in any case; a negative small range is 0; the first Model_ line wins, and an "
		  "unknown model or a value that isn't a number is left out");
	free(text);
	features.avoid_hits = false;
	text = ai_attack_text(game, path, out, "[AttackBreakDistance]\nAIAvoidHitOrder = 0\n", &features);
	check(text && !text[0], "ai attack: a DLL without AIAvoidHitOrder doesn't read it");
	free(text);
	features.avoid_hits = true;
	ClearReportFatal();
	text = ai_attack_text(game, path, out, "[AttackBreakDistance]\nMaxRange_Novice = -1\n", &features);
	check(text && !text[0] && ReportFatalMessage() && strstr(ReportFatalMessage(), "MaxRange_Novice"),
		  "ai attack: a negative laser range makes the import fail");
	free(text);
	ClearReportFatal();

	XwauMagPulse pulse;
	write_file(path,
			   "[WeaponLockBehaviors]\nMagPulse_DrainWeaponEnergy = 1\nMagPulse_CraftDisableTimer = 10\n");
	XwauMagPulse_Read(NULL, path, &pulse);
	FILE* f = fopen(out, "wb");
	XwauMagPulse_Write(f, &pulse, false);
	fclose(f);
	check(pulse.has && same_file(out, "mag_pulse: {drain_only: true, disable_time_ms: 9440}\n"),
		  "mag pulse: the model's keys; a hook second is 236 ticks");
	write_file(path,
			   "[WeaponLockBehaviors]\nMagPulse_DrainWeaponEnergy = -1\nMagPulse_CraftDisableTimer = -1\n");
	XwauMagPulse_Read(NULL, path, &pulse);
	check(!pulse.has, "mag pulse: -1 uses the default");
	write_file(path, "[WeaponLockBehaviors]\nMagPulse_DrainWeaponEnergy = 2\n");
	XwauMagPulse_Read(NULL, path, &pulse);
	check(pulse.has && pulse.drain_only == 0, "mag pulse: only 1 drains the lasers only");
	write_file(path, "[WeaponLockBehaviors]\nMagPulse_CraftDisableTimer = 300\n");
	XwauMagPulse_Read(NULL, path, &pulse);
	check(!pulse.has && ReportFatalMessage() && strstr(ReportFatalMessage(), "MagPulse_CraftDisableTimer"),
		  "mag pulse: a time that doesn't fit in the game's timer makes the import fail");
	ClearReportFatal();
	remove(path);

	/* The global sections. */
	snprintf(path, sizeof path, "%s/FlightModels/AttackBreakDistance.txt", game);
	write_file(path, "MaxRange_Novice = 20480\nModel_ShipYard = 0\n");
	snprintf(path, sizeof path, "%s/FlightModels/default.ini", game);
	write_file(path, "[WeaponLockBehaviors]\nMagPulse_SmallCraftDisableTimer = 5\n");
	snprintf(path, sizeof path, "%s/FlightModels/WarheadLock.txt", game);
	write_file(path, "AILockDistance1_Starship = 204800\nLockTime = 300\n");
	text = flight_settings_text(game, settings);
	check(text && strstr(text, "ai_attack:\n  break_range_m: {target_offset: {shipyard: 0}}\n"
							   "  laser_range_m: {novice: 500, officer: 800, veteran: 1000, ace: 1000, "
							   "top_ace: 1000, super_ace: 1000}\n"),
		  "flight settings: the global [AttackBreakDistance], with the hook's laser ranges for the ranks it "
		  "doesn't set");
	check(text && strstr(text, "mag_pulse: {disable_time_ms: {small: 4720}}\n"),
		  "flight settings: the global [WeaponLockBehaviors] in default.ini");
	check(text && strstr(text, "warhead_lock:\n  ai_lock_range_m:\n    starship: {big: 5000}\n"),
		  "flight settings: the global [WarheadLock] keys, by genus");
	free(text);
	write_file(dll, "MZ AILockDistance1_Starship");
	text = flight_settings_text(game, settings);
	check(text && !strstr(text, "ai_attack") && !strstr(text, "mag_pulse") && strstr(text, "warhead_lock:"),
		  "flight settings: TFTC's DLL only gives the global [WarheadLock] keys");
	free(text);
	remove(dll);
	text = flight_settings_text(game, settings);
	check(text && !strstr(text, "ai_attack") && !strstr(text, "warhead_lock"),
		  "flight settings: nothing without hook_weapon_lock.dll");
	free(text);

	/* The craft phase. */
	char flight[1300];
	size_t size = 0;
	snprintf(flight, sizeof flight, "%s/wl_flight", scratch);
	write_file(dll, "MZ AttackBreakDistance AIAvoidHitOrder WeaponLockBehaviors");
	snprintf(path, sizeof path, "%s/FlightModels/TieFighter.ini", game);
	write_file(path, "[AttackBreakDistance]\nAIAvoidHitOrder = 0\n");
	snprintf(path, sizeof path, "%s/FlightModels/TieFighterWeaponLockBehaviors.txt", game);
	write_file(path, "MagPulse_CraftDisableTimer = 0\n");
	snprintf(path, sizeof path, "%s/models/tiefighter.yaml", flight);
	text = XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "ai_attack:\n  avoid_hits: false\nmag_pulse: {disable_time_ms: 0}\n"),
		  "craft: the model file gets ai_attack and mag_pulse");
	free(text);
	snprintf(path, sizeof path, "%s/models/default.yaml", flight);
	check(!IsFile(path), "craft: the sections of default.ini aren't a model");
}

static void test_object_limits(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300], settings[1300], dll[1300];
	snprintf(game, sizeof game, "%s/limits_game", scratch);
	snprintf(stock, sizeof stock, "%s/limits_stock", scratch);
	snprintf(out, sizeof out, "%s/limits_out", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/MISSIONS", stock);
	MakeDirs(path);
	snprintf(settings, sizeof settings, "%s/limits.yaml", scratch);
	snprintf(dll, sizeof dll, "%s/hook_weapon_rate.dll", game);
	write_file(dll, "MZ WeaponsCount");
	snprintf(path, sizeof path, "%s/Hook_Weapon_Rate.cfg", game);
	write_file(path, "WeaponsCount = 12\n");
	char* text = flight_settings_text(game, settings);
	check(text && !strstr(text, "object_limits"),
		  "object limits: none with WeaponsCount = 12 and without hook_crafts_count");
	free(text);
	write_file(path, "WeaponsCount = 128\n");
	text = flight_settings_text(game, settings);
	check(text && strstr(text, "\nobject_limits:\n  player_projectiles: 128\n") &&
			  !strstr(text, "craft_per_region"),
		  "object limits: WeaponsCount gives each player's block of projectile slots");
	free(text);
	snprintf(dll, sizeof dll, "%s/hook_crafts_count.dll", game);
	write_file(dll, "MZ _CraftsCount.txt To call the hook that applies RS's crafts count");
	snprintf(path, sizeof path, "%s/Hooks.ini", game);
	write_file(path, "[hook_crafts_count]\nIsHookEnabled = 0\nCraftsCount = 500\n");
	text = flight_settings_text(game, settings);
	check(text && !strstr(text, "craft_per_region") && !strstr(text, "overlapping_fly_by_sounds"),
		  "object limits: hook_crafts_count does nothing when it is off");
	free(text);
	snprintf(path, sizeof path, "%s/Hook_Crafts_Count.cfg", game);
	write_file(path, "IsHookEnabled = 1\nCraftsCount = 3072\nProjectilesCount = 32\nRadar2DItemsCount = 512\n"
					 "ExplosionsCount = 0\n");
	text = flight_settings_text(game, settings);
	check(text &&
			  strstr(text, "\nobject_limits:\n  player_projectiles: 128\n  craft_per_region: 3072\n"
						   "  ai_projectiles_per_region: 32\n  radar_blips: 512\n") &&
			  strstr(text, "  overlapping_fly_by_sounds: true\n"),
		  "object limits: the hook's .cfg wins over Hooks.ini, a count of 0 is left out, and the fly-by "
		  "sounds of several craft can play at once");
	free(text);
	/* hook_pilot: only a build of the hook with the droid hooks gives the
	   rule. */
	char pilot[1100];
	snprintf(pilot, sizeof pilot, "%s/hook_pilot.dll", game);
	write_file(pilot, "MZ To call the hook that defines pilot meshes animation");
	text = flight_settings_text(game, settings);
	check(text && !strstr(text, "hangar_droid_parts_from_model"),
		  "pilot: no droid rule from a hook_pilot without the droid hooks");
	free(text);
	write_file(pilot, "MZ To call the hook that defines pilot meshes animation 890DFC0D9100 A3FC0D9100");
	text = flight_settings_text(game, settings);
	check(text && strstr(text, "  hangar_droid_parts_from_model: true\n"),
		  "pilot: the droid hooks give the droid rule");
	free(text);
	remove(pilot);
	char tour[1100];
	snprintf(tour, sizeof tour, "%s/hook_tourmultiplayer.dll", game);
	write_file(tour, "MZ To call the hook that enables multiplayer tour");
	snprintf(path, sizeof path, "%s/Hook_Tourmultiplayer.cfg", game);
	write_file(path, "IsHookEnabled = 0\n");
	text = flight_settings_text(game, settings);
	check(text && !strstr(text, "player_waves_any_mission") && !strstr(text, "craft_jumping_any_mission"),
		  "tour multiplayer: no rule from a hook that is off");
	free(text);
	write_file(path, "IsHookEnabled = 1\n");
	text = flight_settings_text(game, settings);
	check(text && strstr(text, "  player_waves_any_mission: true\n  craft_jumping_any_mission: true\n"),
		  "tour multiplayer: the hook turned on gives the waves and craft-jumping rules");
	free(text);
	remove(path);
	remove(tour);
	snprintf(path, sizeof path, "%s/Missions/m.ini", game);
	write_file(path, "[CraftsCount]\nProjectilesCount = 4096\nCraftsCount = 0\n");
	snprintf(path, sizeof path, "%s/Missions/n_CraftsCount.txt", game);
	write_file(path, "ExplosionsCount = 64\n");
	snprintf(path, sizeof path, "%s/Missions/n.ini", game);
	write_file(path, "[CraftsCount]\nCraftsCount = 100\n");
	static const char* const kNames[] = { "Red" };
	static const int kCrafts[] = { 1 };
	snprintf(path, sizeof path, "%s/Missions/m.tie", game);
	write_tie(path, 1, kNames, kCrafts);
	snprintf(path, sizeof path, "%s/Missions/n.tie", game);
	write_tie(path, 1, kNames, kCrafts);
	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "object limits: mission files written");
	XwauMissions_Free(missions);
	size_t size = 0;
	snprintf(path, sizeof path, "%s/missions/m.yaml", out);
	char* m = ReadWholeFile(path, &size);
	check(m && strstr(m, "\nobject_limits: { ai_projectiles_per_region: 4096 }\n"),
		  "object limits: a mission's [CraftsCount], without its counts of 0");
	snprintf(path, sizeof path, "%s/missions/n.yaml", out);
	char* n = ReadWholeFile(path, &size);
	check(n && strstr(n, "\nobject_limits: { explosions_per_region: 64 }\n"),
		  "object limits: <mission>_CraftsCount.txt wins over the .ini");
	free(m);
	free(n);
	write_file(dll, "MZ To call the hook that applies RS's crafts count");
	XwauMissionLimits limits;
	check(XwauObjectLimits_ReadMission(game, "Missions/m", &limits) && !XwauObjectLimits_Any(&limits),
		  "object limits: no mission counts with a build of the hook that doesn't read them");
}

static void test_headlights(const char* scratch) {
	char game[1024], stock[1024], out[1024], path[1300];
	snprintf(game, sizeof game, "%s/hl_game", scratch);
	snprintf(stock, sizeof stock, "%s/hl_stock", scratch);
	snprintf(out, sizeof out, "%s/hl_mod/flight/missions", scratch);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	MakeDirs(stock);
	const char* const files[][2] = {
		{ "ddraw.dll", "" },
		{ "Missions/a.ini", "[Headlights]\nenabled = 0x1\n" },
		{ "Missions/b.ini", "[Headlights]\nEnabled = 0\n" },
		{ "Missions/c_Headlights.txt", "Enabled = 1\n" },
	};
	for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) {
		snprintf(path, sizeof path, "%s/%s", game, files[i][0]);
		write_file(path, files[i][1]);
	}
	static const char* const kNames[] = { "Red" };
	static const int kCrafts[] = { 1 };
	for (const char* m = "abc"; *m; ++m) {
		snprintf(path, sizeof path, "%s/Missions/%c.tie", game, *m);
		write_tie(path, 1, kNames, kCrafts);
	}
	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "headlights: mission files written");
	XwauMissions_Free(missions);
	size_t size = 0;
	snprintf(path, sizeof path, "%s/missions/a.yaml", out);
	char* text = ReadWholeFile(path, &size);
	check(text && strstr(text, "\nheadlights: true\n"),
		  "headlights: [Headlights] Enabled, in any case and base 0");
	free(text);
	snprintf(path, sizeof path, "%s/missions/b.yaml", out);
	check(!IsFile(path), "headlights: Enabled = 0 writes nothing");
	snprintf(path, sizeof path, "%s/missions/c.yaml", out);
	check(!IsFile(path), "headlights: ddraw reads only the .ini");
}

static void test_stats_profiles(const char* scratch) {
	char game[1024], path[1300];
	snprintf(game, sizeof game, "%s/sp_game", scratch);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/Missions", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels/Frigate.ini", game);
	write_file(path,
			   "[StatsProfile_Default;]\nSpeed = 99\n[;StatsProfile_Default]\nSpeed = 99\n"
			   "[STATSPROFILE_Default]\nSpeed = 38\nAcceleration = 4\nPitch = 2\nExplosionStrength = 10\n"
			   "HullStrength = 29\nShieldStrength = 60\nSystemStrength = 60\nHasShieldGenerator = 2\n"
			   "HasHyperdrive = 0\nIsWarheadCollisionDamagesEnabled = 0\nSpeed = 50\nTurbo = 1\n"
			   "[StatsProfile_Default_Easy]\nHullStrength = 10\n"
			   "[StatsProfile_Fast]\nSpeed = 99\n[StatsModifiers]\nSpeed = 2\n");
	snprintf(path, sizeof path, "%s/FlightModels/FrigateStatsProfile_Fast.txt", game);
	write_file(path, "Speed = 55\n");
	size_t count = 0;
	snprintf(path, sizeof path, "%s/FlightModels", game);
	char** names = ListDir(path, true, &count);
	XwauStatsProfiles profiles;
	check(XwauStatsProfiles_Read(game, "Frigate", names, count, 0, &profiles) && profiles.count == 3 &&
			  profiles.disabled == 2,
		  "stats profiles: three profiles, and the two disabled sections are counted");
	const XwauStatsProfile* d = &profiles.items[0];
	check(!strcmp(d->name, "default") && d->value[0] == 86 && d->value[1] == 9 && d->value[3] == 512 &&
			  d->value[6] == 1050 && d->value[7] == 3045 && d->value[9] == 3000 && d->value[8] == 60 &&
			  d->value[12] == 1 && d->value[13] == 0 && d->set[14] && d->value[14] == 0 && !d->set[10],
		  "stats profiles: the units of genus class 0, ExplosionStrength, the first line of a key, and the "
		  "flags");
	check(!strcmp(profiles.items[1].name, "default_easy") && profiles.items[1].set[7] &&
			  !profiles.items[1].set[0],
		  "stats profiles: a variant is a whole profile");
	check(!strcmp(profiles.items[2].name, "fast") && profiles.items[2].value[0] == 124,
		  "stats profiles: the .txt file wins over the section");
	XwauStatsProfiles_Free(&profiles);
	check(XwauStatsProfiles_Read(game, "Frigate", names, count, 2, &profiles) && profiles.count == 3 &&
			  profiles.items[0].value[7] == 190 && profiles.items[0].value[9] == 187 &&
			  profiles.items[0].value[6] == 65,
		  "stats profiles: hull, shields and the threshold / 16 for starships");
	XwauStatsProfiles_Free(&profiles);
	check(XwauStatsProfiles_Read(game, "Frigate", names, count, 1, &profiles) &&
			  profiles.items[0].value[7] == 761,
		  "stats profiles: / 4 for freighters");
	XwauStatsProfiles_Free(&profiles);
	check(XwauStatsProfiles_Read(game, "Frigate", names, count, -1, &profiles) && profiles.count == 1 &&
			  !strcmp(profiles.items[0].name, "fast"),
		  "stats profiles: without a genus, only the profiles without hull or shields are kept");
	char out[1300];
	snprintf(out, sizeof out, "%s/sp_model.yaml", scratch);
	FILE* f = fopen(out, "wb");
	XwauStatsProfiles_Write(f, &profiles);
	fclose(f);
	check(same_file(out, "stats_profiles:\n  \"fast\": {speed_mglt: 55.111}\n"),
		  "stats profiles: the model group");
	XwauStatsProfiles_Free(&profiles);
	FreeList(names, count);

	XwauCraftShield shield;
	snprintf(path, sizeof path, "%s/FlightModels/Frigate.ini", game);
	write_file(path, "[Shield]\nUseGenerator = 1\nPerGeneratorRechargeRate = 5\nRechargeRate = 40\n"
					 "RechargeRateDelay = 30\n");
	XwauCraft_ReadShield(NULL, path, &shield);
	check(shield.has && shield.per_generator && shield.rate == 5 && shield.delay_seconds == 30 &&
			  shield.player_rate == 0,
		  "shield: UseGenerator = 1 takes the rate per generator, and the delay");
	char txt[1300];
	snprintf(txt, sizeof txt, "%s/FlightModels/FrigateShield.txt", game);
	write_file(txt, "UseGenerator = 2\nRechargeRate = 40\nPlayerRechargeRate = 60\n");
	XwauCraft_ReadShield(txt, path, &shield);
	check(
		shield.has && !shield.per_generator && shield.rate == 40 && shield.player_rate == 60 &&
			shield.delay_seconds == 0,
		"shield: <model>Shield.txt wins over the section, and UseGenerator other than 1 takes RechargeRate");
	write_file(path, "[Size]\nX = 1\n");
	XwauCraft_ReadShield(NULL, path, &shield);
	check(!shield.has, "shield: no section, no rate");

	snprintf(path, sizeof path, "%s/Missions/m1.ini", game);
	write_file(path,
			   "[StatsProfiles]\nFrigate_fgc_2 = Fast\nfrigate_FGC_2 = Default\nFrigate_fg_player = Fast\n"
			   "Frigate = Missing\t;comment\nFrigate_fg_0 = Fast\nFrigate_fgc_02 = Fast\n"
			   "ExplosionStrengthPercent = 50\nPlayerHullStrengthPercent = 400\nSpeedPercent = -5\n");
	XwauMissionStats stats;
	check(XwauMissionStats_Read(game, "Missions/m1", &stats) && stats.model_count == 1 &&
			  !strcmp(stats.models[0].key, "frigate") && stats.models[0].has_markings[2] &&
			  !strcmp(stats.models[0].markings[2], "fast") && !strcmp(stats.models[0].player, "fast") &&
			  !strcmp(stats.models[0].all, "missing ;comment") && !stats.models[0].has_markings[0],
		  "stats profiles: _fgc_N, _fg_player and the model's line; the first line of a key wins, and _fg_0, "
		  "_fgc_02 and a name with no profile");
	check(stats.percent[6] == 50 && stats.player_percent[7] == 400 && stats.percent[0] == -1,
		  "stats profiles: the percents, ExplosionStrengthPercent, and a negative percent left out");
	snprintf(out, sizeof out, "%s/sp_mission.yaml", scratch);
	f = fopen(out, "wb");
	XwauMissionStats_Write(f, &stats);
	fclose(f);
	check(
		same_file(out,
				  "stats_profiles:\n  models:\n    frigate: {player: \"fast\", markings: {2: \"fast\"}, all: "
				  "\"missing ;comment\"}\n  percent: {system_damage_hull_threshold: 50}\n"
				  "  player_percent: {hull: 400}\n"),
		"stats profiles: the mission section");
	XwauMissionStats_Free(&stats);

	char settings[1300];
	snprintf(path, sizeof path, "%s/hook_mission_tie.dll", game);
	write_file(path, "MZ StatsProfiles");
	snprintf(settings, sizeof settings, "%s/sp_flight.yaml", scratch);
	size_t size = 0;
	char* text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text && strstr(text, "  ai_attack_uses_max_speed_cache: true\n") &&
			  !strstr(text, "shield_recharge"),
		  "stats profiles: hook_mission_tie with stats profiles compares the craft's own top speeds");
	free(text);
	snprintf(path, sizeof path, "%s/hook_shield.dll", game);
	write_file(path, "MZ RechargeRatePercent");
	snprintf(path, sizeof path, "%s/Hooks.ini", game);
	write_file(path, "[hook_shield]\nRechargeRatePercent = 50\n");
	snprintf(path, sizeof path, "%s/hook_shield.cfg", game);
	write_file(path, "IsShieldRechargeForStarshipsEnabled = 0\nIsShieldStrengthForStarfighterDoubled = 1\n");
	text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text && strstr(text, "shield_recharge:\n  starships: false\n  starships_on_easy: false\n"
							   "  double_starfighter_shields: true\n  rate_percent: 100\n"),
		  "shield: hook_shield's rules, from its .cfg over Hooks.ini");
	free(text);

	XwauCraftWeaponRates rates;
	snprintf(path, sizeof path, "%s/FlightModels/Frigate.ini", game);
	write_file(path, "[WeaponRate]\nDechargeRate = 2\nRechargeRate = 3\nCooldownTimeFactor = 94   ;47 = 1 s\n"
					 "DechargeRatePercent = -1\nRechargeRatePercent = -5\nDechargeRate = 9\n");
	XwauCraft_ReadWeaponRates(NULL, path, &rates);
	snprintf(out, sizeof out, "%s/wr_model.yaml", scratch);
	f = fopen(out, "wb");
	XwauCraft_WriteWeaponRates(f, &g_names, "", &rates);
	fclose(f);
	check(
		same_file(out, "rates: {decharge: 2, recharge: 3, cooldown_ms: 376}\n"),
		"weapon rates: the model's keys; the first line wins, and -1 and other negative values are left out");
	snprintf(txt, sizeof txt, "%s/FlightModels/FrigateWeaponRate.txt", game);
	write_file(txt, "RechargeRatePercent = 50\n");
	XwauCraft_ReadWeaponRates(txt, path, &rates);
	check(rates.value[0] == -1 && rates.value[4] == 50,
		  "weapon rates: <model>WeaponRate.txt wins over the section");
	write_file(path, "[Size]\nX = 1\n");
	XwauCraft_ReadWeaponRates(NULL, path, &rates);
	check(!XwauCraft_HasWeaponRates(&rates), "weapon rates: no section, no rates");
	write_file(path,
			   "[WeaponRate]\nEnergyTransferRate = 32\nIsImpactSpinningEnabled = 2\nMaxSystemDamages = 500\n"
			   "Weapon296_MagPulse_Damages = 10\nMaxTorpedoCountPerPass = -3\n");
	XwauCraft_ReadWeaponRates(NULL, path, &rates);
	f = fopen(out, "wb");
	XwauCraft_WriteWeaponRates(f, &g_names, "  ", &rates);
	fclose(f);
	check(same_file(out, "  energy_transfer: {rate: 32}\n  impact_spin: {enabled: true}\n"
						 "  system_damage: {max: 500, type_296: 10}\n"),
		  "weapon rates: the other keys go into their groups, and any spin value but 0 turns it on");
	write_file(path, "[WeaponRate]\nEnergyTransferRate = 32\n");
	XwauCraft_ReadWeaponRates(NULL, path, &rates);
	check(XwauCraft_HasWeaponRates(&rates) && !XwauCraft_HasDefaultFirstRates(&rates),
		  "weapon rates: XWAU reads the energy transfer keys of a model first");

	XwauCraftComponents components;
	write_file(path,
			   "[SubcomponentsStrength]\n;All 32 lines\n-1 ;Default\n-1\n-1\n-1\n18 ;GunTurret\n300\n0\n");
	XwauCraft_ReadComponents(NULL, path, &components);
	check(
		components.has && components.strength[0] == -1 && components.strength[4] == 18 &&
			components.strength[5] == -1 && components.strength[6] == 0,
		"component strength: one line by mesh type; -1 keeps the game's value, and a value past 255 is left "
		"out");
	write_file(path, "[SubcomponentsStrength]\n18\nGunTurret = 4\n");
	XwauCraft_ReadComponents(NULL, path, &components);
	check(!components.has, "component strength: a line that isn't a number leaves out the section");

	XwauCraftWarheadLock lock;
	write_file(path, "[WarheadLock]\n;Lock time\nLockTime = 354\t\t;1.5 seconds\nLockStrengthDivisor = 118\n"
					 "//Player range\nlockdistance0 = 102400 ;2.5km\nLockDistance2 = 0x18DAD\n"
					 "AILockDistance2 = 101805\nAILockTimeFactor = 400\n");
	XwauCraft_ReadWarheadLock(NULL, path, &lock);
	check(lock.has && lock.value[0] == 102400 && lock.value[1] == -1 && lock.value[2] == 101805 &&
			  lock.value[3] == 354 && lock.value[4] == 118 && lock.value[5] == -1 &&
			  lock.value[7] == 101805 && lock.value[8] == 400,
		  "warhead lock: each key, in any case, with comments after the values");
	f = fopen(out, "wb");
	XwauCraft_WriteWarheadLock(f, &lock);
	fclose(f);
	check(same_file(
			  out, "warhead_lock:\n  lock_range_m: {small: 2500, transport: 2485.474}\n  lock_time_ms: 1416\n"
				   "  homing_level_time_ms: 472\n  ai_lock_time_per_tier_ms: 1600\n"
				   "  ai_lock_range_m: {big_top_tier: 2485.474}\n"),
		  "warhead lock: the keys go into the warhead_lock group");
	write_file(path, "[WarheadLock]\nLockDistance0 = 90000\nLockStrengthDivisor = 0\nLockTime = 150\n"
					 "LockTime_Fast = 300\n");
	XwauCraft_ReadWarheadLock(NULL, path, &lock);
	check(lock.has && lock.value[0] == 90000 && lock.value[3] == 708 && lock.value[4] == -1,
		  "warhead lock: values that would crash XWAU are left out, and a section without a usable LockTime "
		  "gets 708, even for the Missile Boat");
	write_file(path, "[Shield]\nRechargeRate = 3\n");
	XwauCraft_ReadWarheadLock(NULL, path, &lock);
	check(!lock.has && lock.value[3] == -1, "warhead lock: no section keeps the game's values");
	write_file(txt, "LockStrengthDivisor = 59\n");
	XwauCraft_ReadWarheadLock(txt, path, &lock);
	check(lock.has && lock.value[4] == 59 && lock.value[3] == 708,
		  "warhead lock: <model>WarheadLock.txt wins over the section");

	XwauCraftJamming jamming;
	write_file(path, "[Jamming]\n;Asteroids can't jam\nHasJamming = 0\nJammingDirection = All\n"
					 "JammingDistance = -1\nJammingBehavior = None \n");
	XwauCraft_ReadJamming(NULL, path, &jamming);
	f = fopen(out, "wb");
	XwauCraft_WriteJamming(f, &jamming);
	fclose(f);
	check(jamming.has && !jamming.enabled && same_file(out, "jamming: {enabled: false}\n"),
		  "jamming: HasJamming = 0 turns the model's jamming off");
	write_file(path, "[Jamming]\njammingdirection = Down\nJammingBehavior = InsideHangarHardpoint\n");
	XwauCraft_ReadJamming(NULL, path, &jamming);
	f = fopen(out, "wb");
	XwauCraft_WriteJamming(f, &jamming);
	fclose(f);
	check(same_file(out, "jamming: {enabled: true, direction: down, range_m: none, rule: hangar_point}\n"),
		  "jamming: all four keys are written, with the hook's defaults for the missing ones");
	write_file(path,
			   "[Jamming]\nJammingDirection = down\nJammingDistance = 0x1000\nJammingBehavior = None ;off\n");
	XwauCraft_ReadJamming(NULL, path, &jamming);
	check(jamming.has && jamming.enabled && jamming.direction == 0 && jamming.range == 4096 &&
			  jamming.rule == 3,
		  "jamming: a name in another case, or with a comment after it, gets the hook's default, and the "
		  "distance is read in base 0");
	write_file(path, "[Jamming]\nJammingDistance = -2\n");
	XwauCraft_ReadJamming(NULL, path, &jamming);
	check(jamming.has && !jamming.enabled, "jamming: a distance below -1 never jams");
	write_file(path, "[Jamming]\nHasJamming = yes\n");
	XwauCraft_ReadJamming(NULL, path, &jamming);
	check(!jamming.has, "jamming: a HasJamming that would crash XWAU leaves out the section");
	write_file(path, "[Shield]\nRechargeRate = 3\n");
	write_file(txt, "JammingBehavior = HangarMeshCenter\n");
	XwauCraft_ReadJamming(txt, path, &jamming);
	check(jamming.has && jamming.enabled && jamming.rule == 1, "jamming: <model>Jamming.txt is read first");
	write_file(txt, "");
	XwauCraft_ReadJamming(txt, path, &jamming);
	check(!jamming.has, "jamming: no section keeps the game's rule");

	XwauCraftDock dock;
	write_file(path, "[Dock]\n;DockElevation = 500\n");
	XwauCraft_ReadDock(NULL, path, &dock);
	check(!dock.has, "dock: a section with only comments keeps the game's defaults");
	write_file(path, "[Dock]\nDockElevation = 0x100 ;low\n");
	XwauCraft_ReadDock(NULL, path, &dock);
	f = fopen(out, "wb");
	XwauCraft_WriteDock(f, &dock);
	fclose(f);
	check(dock.has && same_file(out, "docking: {approach_height_m: 6.25}\n"),
		  "dock: DockElevation is the approach height, read in base 0");
	write_file(path, "[Dock]\nOtherKey = 1\n");
	XwauCraft_ReadDock(NULL, path, &dock);
	check(dock.has && dock.approach_height == 932, "dock: a section without DockElevation gives 932");
	write_file(path, "[Dock]\nDockElevation = high\n");
	XwauCraft_ReadDock(NULL, path, &dock);
	check(!dock.has, "dock: a DockElevation that would crash XWAU leaves out the section");

	snprintf(path, sizeof path, "%s/FlightModels/default.ini", game);
	write_file(path, "[WeaponRate]\nIsWarheadLockHookEnabled = 0\n");
	check(
		XwauCraft_ReadGlobalWeaponRates(game, &rates) && !XwauCraft_HasWeaponRates(&rates),
		"weapon rates: a global section without values still has lines, so XWAU ignores the models' values");
	write_file(path, "[WeaponRate]\nDechargeRate = 3\n");
	snprintf(path, sizeof path, "%s/hook_weapon_rate.dll", game);
	write_file(path, "MZ DechargeRatePercent _EnergyLowHighSeparation Craft_Offset_292");
	snprintf(path, sizeof path, "%s/Hooks.ini", game);
	write_file(path,
			   "[hook_shield]\nRechargeRatePercent = 50\n[hook_weapon_rate]\nDechargeRatePercent = 50\n");
	text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text && strstr(text, "  rates: {decharge: 3}\n  decharge_percent: 50\n  recharge_percent: 100\n") &&
			  strstr(text,
					 "  fire_needs_decharge_rate: true\n  tie_fighter_energy_step_always_high: true\n"
					 "  player_turret_racks_keep_charge: true\n  warhead_collision_bonus_any_target: true\n"
					 "  gun_turret_hardpoints: true\n  no_starship_fire_from_destroyed_racks: true\n") &&
			  !strstr(text, "no_fire_from_destroyed_hardpoints") && !strstr(text, "fire_ratio_by_rank"),
		  "weapon rates: the global rates, hook_weapon_rate's percents from Hooks.ini, and its rules");
	free(text);
	snprintf(path, sizeof path, "%s/hook_weapon_rate.dll", game);
	write_file(path, "MZ _EnergyLowHighSeparation EnableFireMeshFilter WeaponHardpointTypes "
					 "WarheadCapacity_00460904_Hook NoviceRankFireratioMultiplicator "
					 "DamagesMultiplicatorForDifficulty0 PreventAILasersIonWhenDisabling "
					 "PreventAIIonWhenNotDisabling PreventPlayerLinkedLasersIon");
	snprintf(path, sizeof path, "%s/Hooks.ini", game);
	write_file(path,
			   "[hook_weapon_rate]\nEnableFireMeshFilter = 0\nNoviceRankFireratioMultiplicator = 2.5 ;x\n"
			   "DamagesMultiplicatorForDifficulty2 = 0.15\nPreventAIIonWhenNotDisabling = 1\n");
	text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text && !strstr(text, "no_fire_from_destroyed_hardpoints") &&
			  strstr(text, "  turbolaser_hardpoint_types: true\n  rearm_follows_both_statuses: true\n") &&
			  strstr(text, "  fire_ratio_by_rank: {novice: 2.5, officer: 3, veteran: 2, ace: 2, top_ace: 1, "
						   "super_ace: 1}\n"
						   "  damage_by_difficulty: {easy: 0.5, medium: 0.25, hard: 0.150000006}\n"
						   "  linking_rules: {prevent_ai_ion_when_not_disabling: true}\n"),
		  "weapon profiles: the hook's rules and settings, with the float32 factors");
	free(text);
	snprintf(path, sizeof path, "%s/FlightModels/default.ini", game);
	write_file(path, "[WeaponRate]\nDechargeRate = 3\nMaxTorpedoCountPerTarget = 9\n");
	snprintf(path, sizeof path, "%s/hook_weapon_rate.dll", game);
	write_file(path, "MZ MaxTorpedoCountPerPass MaxTorpedoCountPerTarget WarheadTypeCount_fg_");
	snprintf(path, sizeof path, "%s/Hooks.ini", game);
	write_file(path, "[hook_weapon_rate]\nMaxTorpedoCountPerPass = 2\nMaxTorpedoCountPerTarget = 6\n");
	text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text && strstr(text, "  rates: {decharge: 3}\n  ai_torpedoes: {per_pass: 2, per_target: 9}\n") &&
			  strstr(text, "  no_player_warhead_slot_cap: true\n") &&
			  !strstr(text, "fire_needs_decharge_rate"),
		  "weapon rates: the hook's torpedo limits when the global [WeaponRate] doesn't set them, and the "
		  "rule of the warhead pools");
	free(text);
	snprintf(path, sizeof path, "%s/FlightModels/WeaponRate.txt", game);
	write_file(path, "CooldownTimeFactor = 30\n");
	check(XwauCraft_ReadGlobalWeaponRates(game, &rates) && rates.value[0] == -1 && rates.value[2] == 30,
		  "weapon rates: FlightModels/WeaponRate.txt wins over default.ini");
}

/* ---- Sound banks ----------------------------------------------------------- */

/* A WAV file: a fmt chunk of `fmt_size` bytes and a data chunk. */
static size_t make_wav(uint8_t* out, const uint8_t* fmt, size_t fmt_size, const void* data, size_t size) {
	const size_t total = 12 + 8 + fmt_size + 8 + size;
	memcpy(out, "RIFF", 4);
	const uint32_t riff = (uint32_t)(total - 8), f = (uint32_t)fmt_size, d = (uint32_t)size;
	memcpy(out + 4, &riff, 4);
	memcpy(out + 8, "WAVEfmt ", 8);
	memcpy(out + 16, &f, 4);
	memcpy(out + 20, fmt, fmt_size);
	memcpy(out + 20 + fmt_size, "data", 4);
	memcpy(out + 24 + fmt_size, &d, 4);
	memcpy(out + 28 + fmt_size, data, size);
	return total;
}

/* A fmt chunk: tag, channels, rate, block align and bits. */
static void make_fmt(uint8_t* fmt, uint16_t tag, uint16_t channels, uint16_t align, uint16_t bits) {
	const uint32_t rate = 22050, bytes = rate * align;
	memcpy(fmt, &tag, 2);
	memcpy(fmt + 2, &channels, 2);
	memcpy(fmt + 4, &rate, 4);
	memcpy(fmt + 8, &bytes, 4);
	memcpy(fmt + 12, &align, 2);
	memcpy(fmt + 14, &bits, 2);
}

/* The 16-bit samples of a converted file. */
static bool wav_samples(const uint8_t* wav, size_t size, uint16_t channels, const int16_t* expected,
						size_t count) {
	uint16_t tag, wav_channels, bits;
	memcpy(&tag, wav + 20, 2);
	memcpy(&wav_channels, wav + 22, 2);
	memcpy(&bits, wav + 34, 2);
	if (size != 44 + count * 2 || tag != 1 || wav_channels != channels || bits != 16)
		return false;
	for (size_t i = 0; i < count; ++i) {
		int16_t sample;
		memcpy(&sample, wav + 44 + i * 2, 2);
		if (sample != expected[i])
			return false;
	}
	return true;
}

static void test_sound_banks(const char* scratch) {
	XwauSoundLine line;
	check(XwauSoundBanks_ParseLine("Unused\t\t\t76 2000 ; Unused\r\n", &line) &&
			  strcmp(line.name, "Unused") == 0 && line.volume == 76 && line.distance == 8192,
		  "sound banks: a line's file name, decimal volume and hex distance, cut at ';'");
	check(XwauSoundBanks_ParseLine("CanopyOpen.wav\r\n", &line) && strcmp(line.name, "CanopyOpen.wav") == 0 &&
			  line.volume == 127 && line.distance == 8192,
		  "sound banks: a line without a volume or a distance takes 127 and 8192");
	check(XwauSoundBanks_ParseLine("a.wav  300\t1F0a", &line) && line.volume == 44 &&
			  line.distance == 0x1f0a && XwauSoundBanks_ParseLine("a.wav 90 1E00", &line) &&
			  line.distance == 1,
		  "sound banks: the volume keeps its low byte, and the hex reader stops at A to E");
	check(XwauSoundBanks_ParseLine("a.wav ; comment", &line) && line.volume == 0 && line.distance == 8192,
		  "sound banks: a space before ';' gives the volume 0, as in XWAU");
	check(!XwauSoundBanks_ParseLine("", &line) && !XwauSoundBanks_ParseLine("\r\n", &line) &&
			  !XwauSoundBanks_ParseLine("  a.wav 10", &line) && !XwauSoundBanks_ParseLine("; a.wav", &line) &&
			  XwauSoundBanks_ParseLine("NoExtension 10", &line) && strcmp(line.name, "NoExtension") == 0,
		  "sound banks: a line without a file name takes no slot; a name needs no extension");

	/* The WAV files. */
	uint8_t fmt[64], wav[512], *out = NULL;
	size_t out_size = 0;
	uint8_t pcm24[] = { 0x00, 0x34, 0x12, 0xff, 0xff, 0xff };
	uint8_t quad[16];
	int16_t quad_samples[4] = { 100, 200, 300, 400 };
	memcpy(quad, quad_samples, 8);
	memcpy(quad + 8, quad_samples, 8);
	make_fmt(fmt, 1, 1, 2, 16);
	check(XwauSoundBanks_ConvertWav(wav, make_wav(wav, fmt, 16, pcm24, 4), &out, &out_size) ==
				  XWAU_WAV_PLAYABLE &&
			  !out,
		  "sound banks: a 16-bit PCM file is copied as it is");
	make_fmt(fmt, 1, 2, 6, 24);
	const int16_t stereo[] = { 0x1234, -1 };
	check(XwauSoundBanks_ConvertWav(wav, make_wav(wav, fmt, 16, pcm24, 6), &out, &out_size) ==
				  XWAU_WAV_CONVERTED &&
			  wav_samples(out, out_size, 2, stereo, 2),
		  "sound banks: a 24-bit file is converted to 16 bits");
	free(out);
	make_fmt(fmt, 1, 4, 8, 16);
	const int16_t mixed[] = { 200, 300, 200, 300 };
	check(XwauSoundBanks_ConvertWav(wav, make_wav(wav, fmt, 16, quad, 16), &out, &out_size) ==
				  XWAU_WAV_CONVERTED &&
			  wav_samples(out, out_size, 2, mixed, 4),
		  "sound banks: channels past the second are mixed into the first two");
	free(out);
	/* MS ADPCM, mono: 4 samples by block, the first coefficient pair. */
	make_fmt(fmt, 2, 1, 8, 4);
	const uint16_t extra[] = {
		32, 4, 7, 256, 0, 512, (uint16_t)-256, 0, 0, 192, 64, 240, 0, 460, (uint16_t)-208, 392, (uint16_t)-232
	};
	memcpy(fmt + 16, extra, sizeof extra);
	const uint8_t adpcm[] = { 0, 16, 0, 100, 0, 50, 0, 0x10 };
	const int16_t decoded[] = { 50, 100, 116, 116 };
	check(XwauSoundBanks_ConvertWav(wav, make_wav(wav, fmt, 16 + sizeof extra, adpcm, sizeof adpcm), &out,
									&out_size) == XWAU_WAV_CONVERTED &&
			  wav_samples(out, out_size, 1, decoded, 4),
		  "sound banks: an MS ADPCM file is decoded");
	free(out);

	/* An installation with two banks. */
	char game[1024], path[1200], files[1024], flight[1024];
	snprintf(game, sizeof game, "%s/banks", scratch);
	snprintf(files, sizeof files, "%s/banks_game", scratch);
	snprintf(flight, sizeof flight, "%s/banks_flight", scratch);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Interior", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Interior.lst", game);
	write_file(path,
			   "Unused\t76 2000\r\n\r\nEngine.wav 76 2000 ; X-wing\r\nMissing.wav\r\nDeep.WAV\r\n   \r\n");
	make_fmt(fmt, 1, 1, 2, 16);
	const size_t engine_size = make_wav(wav, fmt, 16, pcm24, 4);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Interior/ENGINE.wav", game);
	WriteWholeFile(path, wav, engine_size);
	make_fmt(fmt, 1, 1, 3, 24);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Interior/deep.wav", game);
	WriteWholeFile(path, wav, make_wav(wav, fmt, 16, pcm24, 6));
	snprintf(path, sizeof path, "%s/Wave/Sfx_Interior/Unused.wav", game);
	write_file(path, "not referenced");
	snprintf(path, sizeof path, "%s/Wave/Sfx_Weapon", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Weapon/Laser.wav", game);
	make_fmt(fmt, 1, 1, 2, 16);
	WriteWholeFile(path, wav, make_wav(wav, fmt, 16, pcm24, 4));
	snprintf(path, sizeof path, "%s/Wave/Sfx_Weapon.lst", game);
	write_file(path, "Unused\nUnused\nUnused\nUnused\nUnused\nUnused\nUnused\nUnused\nUnused\nUnused\n\n"
					 "Unused\nLaser.wav 70 2800\n");
	snprintf(path, sizeof path, "%s/Wave/Sfx_Other.lst", game);
	write_file(path, "Laser.wav\n");
	snprintf(path, sizeof path, "%s/Wave/Sfx_SFoil.lst", game);
	write_file(path, "Laser.wav\n");
	check(XwauSoundBanks_Write(game, &g_names, flight, files) && !IsFile(flight),
		  "sound banks: nothing is written without hook_sounds_count.dll");
	snprintf(path, sizeof path, "%s/hook_sounds_count.dll", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/hook_engine_sound.dll", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/sounds.yaml", flight);
	size_t size = 0;
	char* text = XwauSoundBanks_Write(game, &g_names, flight, files) ? ReadWholeFile(path, &size) : NULL;
	check(text &&
			  strstr(text,
					 "  interior: # Wave/Sfx_Interior.lst\n    unlisted: silent\n    sounds:\n"
					 "      type_1: {file: \"Wave/Sfx_Interior/Engine.wav\", volume: 76, distance_m: 200}\n"
					 "      type_3: {file: \"Wave/Sfx_Interior/Deep.WAV\", volume: 127, distance_m: 200}\n"),
		  "sound banks: blank lines take no slot; Unused and missing files are silent, and so are the object "
		  "types that the bank doesn't list");
	check(text &&
			  strstr(text, "  weapon: # Wave/Sfx_Weapon.lst\n    unlisted: silent\n    sounds:\n"
						   "      type_1:\n        rebel_laser_turbo: {file: \"Wave/Sfx_Weapon/Laser.wav\", "
						   "volume: 70, distance_m: 250}\n") &&
			  !strstr(text, "other") && !strstr(text, "s_foil"),
		  "sound banks: the weapon bank has 10 weapon sound groups for each object type; a bank that no "
		  "hook reads, or whose hook isn't installed, is left out");
	free(text);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Interior/ENGINE.wav", files);
	const bool engine = IsFile(path);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Interior/deep.wav", files);
	text = ReadWholeFile(path, &size);
	check(engine && text && size == 44 + 4 && text[34] == 16,
		  "sound banks: the files keep their own names; a 24-bit file is converted");
	free(text);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Interior/Unused.wav", files);
	check(!IsFile(path), "sound banks: only the files that entries use are copied");

	/* A model's [Sound] section. */
	XwauCraftSound sound;
	char sound_txt[1100];
	snprintf(path, sizeof path, "%s/Sound.ini", scratch);
	write_file(path, "[Sound]\nEngineSoundInterior = 3\t\t\t\nEngineSoundFlyBy = 28\nEngineSoundWash = 5\n"
					 "EngineSoundTakeOff = 2\nWeaponSoundBehavior = 0\nHyperSoundBehavior = 0\n"
					 "WeaponSoundRangeStart_283 = 2\nWeaponSoundRangeCount_283 = 3\n"
					 "WeaponSoundRangeStart_289 = 10\nWeaponSoundRangeCount_289 = 3\n"
					 "WeaponSoundRangeStart_290 = 0\nWeaponSoundRangeCount_290 = 0\n"
					 "WeaponSoundRangeStart_303 = 1\nEngineSlowing = 0\n");
	XwauCraft_ReadSound(NULL, path, 12, &sound);
	check(sound.interior == 3 && sound.fly_by == 8 && sound.fly_by_mode == 2 && sound.wash == 1 &&
			  sound.take_off == 2 && sound.weapons == 0 && sound.hyper == 0 && sound.engine_slowing,
		  "craft sounds: the engine types, a 3D fly-by, WeaponSoundBehavior 0 as plain and "
		  "HyperSoundBehavior 0");
	check(sound.range_first[3] == 2 && sound.range_count[3] == 3 && sound.range_count[9] == 0 &&
			  sound.range_count[10] == 0 && sound.range_count[23] == 0,
		  "craft sounds: a range past the bank, a count of 0 and a range without its count are left out");
	snprintf(sound_txt, sizeof sound_txt, "%s/SoundSound.txt", scratch);
	write_file(sound_txt, "; comment\nEngineSoundInterior = 0\nWeaponSoundBehavior = TieFighterWithIon\n"
						  "HyperSoundBehavior = -1\n");
	XwauCraft_ReadSound(sound_txt, path, 12, &sound);
	check(sound.interior == 0 && sound.fly_by == 0 && sound.weapons == 3 && sound.hyper == -1 &&
			  XwauCraft_HasSound(&sound),
		  "craft sounds: <model>Sound.txt wins; 0 and -1 mean the bank");
	write_file(sound_txt, "; only a comment\n");
	write_file(path, "[Sound]\n; EngineSoundInterior = 3\n[Other]\nEngineSoundInterior = 3\n");
	XwauCraft_ReadSound(sound_txt, path, 12, &sound);
	check(!XwauCraft_HasSound(&sound), "craft sounds: a section with only comments sets nothing");

	/* The model file of an installation with hook_engine_sound.dll. */
	snprintf(path, sizeof path, "%s/Wave/Sfx_WeaponRange.lst", game);
	write_file(path, "a.wav\nb.wav\n\nc.wav\n");
	check(XwauSoundBanks_LineCount(game, "WeaponRange") == 3 &&
			  XwauSoundBanks_LineCount(game, "Missing") == 0,
		  "craft sounds: the WeaponRange bank's count");
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels/Tug.ini", game);
	write_file(path, "[Sound]\nEngineSoundInterior = 9\nWeaponSoundBehavior = Empire\n"
					 "WeaponSoundRangeStart_283 = 1\nWeaponSoundRangeCount_283 = 2\n");
	snprintf(path, sizeof path, "%s/hook_engine_sound.dll", game);
	remove(path);
	snprintf(path, sizeof path, "%s/models/tug.yaml", flight);
	check(XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) && !IsFile(path),
		  "craft sounds: nothing without hook_engine_sound.dll");
	snprintf(path, sizeof path, "%s/hook_engine_sound.dll", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/models/tug.yaml", flight);
	text = XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) ? ReadWholeFile(path, &size) : NULL;
	check(text &&
			  strstr(text, "sound:\n  weapons: empire\n  weapon_ranges: {type_283: [range_1, range_2]}\n") &&
			  !strstr(text, "interior"),
		  "craft sounds: the model file's sound group; an interior type that plays nothing is left out");
	free(text);

	/* The ambient sound. */
	snprintf(path, sizeof path, "%s/FlightModels/Tug.ini", game);
	write_file(path,
			   "[Sound]\nAmbientSoundOffsetX = 0\nAmbientSoundOffsetY = 300\nAmbientSoundDistance = 1000\n");
	snprintf(path, sizeof path, "%s/models/tug.yaml", flight);
	text = XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "  ambient: {offset_m: [0, 300, 0], distance_m: 1000}\n"),
		  "ambient sounds: the offset (right, up, forward) and one distance");
	free(text);
	snprintf(path, sizeof path, "%s/FlightModels/Tug.ini", game);
	write_file(path, "[Sound]\nAmbientSoundDistanceX = 4000\nAmbientSoundDistanceY = 11000\n"
					 "AmbientSoundDistanceZ = 0\n");
	snprintf(path, sizeof path, "%s/models/tug.yaml", flight);
	text = XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "  ambient: {distance_m: [4000, null, 11000]}\n") && !strstr(text, "offset_m"),
		  "ambient sounds: DistanceX, Z and Y are right, up and forward; a distance of 0 without "
		  "AmbientSoundDistance is the craft's size");
	free(text);
	snprintf(path, sizeof path, "%s/FlightModels/Tug.ini", game);
	write_file(path, "[Sound]\nAmbientSoundDistance = 0\nAmbientSoundDistanceY = 500\n");
	snprintf(path, sizeof path, "%s/models/tug.yaml", flight);
	text = XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "  ambient: {distance_m: [1, 1, 500]}\n"),
		  "ambient sounds: an AmbientSoundDistance of 0 is 1, and the other axes take it");
	free(text);

	/* The starship_ambient_sounds rule. */
	char settings[1100];
	snprintf(settings, sizeof settings, "%s/ambient_flight.yaml", scratch);
	snprintf(path, sizeof path, "%s/hook_engine_sound.dll", game);
	write_file(path, "AreStarshipAmbientEnabled");
	text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text && strstr(text, "  starship_ambient_sounds: true\n"),
		  "ambient sounds: hook_engine_sound.dll with them gives the rule");
	free(text);
	snprintf(path, sizeof path, "%s/Hooks.ini", game);
	write_file(path, "[hook_engine_sound]\nAreStarshipAmbientEnabled = 0\n");
	text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(!text || !strstr(text, "starship_ambient_sounds"),
		  "ambient sounds: AreStarshipAmbientEnabled = 0 in Hooks.ini turns the rule off");
	free(text);
}

/* Writes a GLB at `path` with `json` as its JSON chunk, and no buffers. */
static void write_glb(const char* path, const char* json) {
	FILE* f = fopen(path, "wb");
	if (!f)
		return;
	size_t length = strlen(json);
	const size_t padded = (length + 3u) & ~(size_t)3u;
	const uint32_t total = (uint32_t)(20u + padded);
	const uint32_t values[5] = { 0x46546C67u, 2u, total, (uint32_t)padded, 0x4E4F534Au };
	for (int i = 0; i < 5; ++i) {
		const unsigned char bytes[4] = { (unsigned char)values[i], (unsigned char)(values[i] >> 8),
										 (unsigned char)(values[i] >> 16), (unsigned char)(values[i] >> 24) };
		fwrite(bytes, 1, 4, f);
	}
	fwrite(json, 1, length, f);
	for (; length < padded; ++length)
		fputc(' ', f);
	fclose(f);
}

/* The craft phase gives the illumination rule to the models whose converted
   GLB has a material tagged illumination. */
/* hook_slam: the [Slam] sections, SlamEnablePenalty and Wave/OverDrive.lst. */
static void test_slam(const char* scratch) {
	char game[1024], flight[1024], files[1024], path[1200], txt[1200], hooks[1200];
	snprintf(game, sizeof game, "%s/slam", scratch);
	snprintf(flight, sizeof flight, "%s/slam_flight", scratch);
	snprintf(files, sizeof files, "%s/slam_game", scratch);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);

	/* A model's section. */
	XwauCraftSlam slam;
	snprintf(path, sizeof path, "%s/Slam.ini", scratch);
	snprintf(txt, sizeof txt, "%s/SlamSlam.txt", scratch);
	write_file(path, "[Slam]\nHasSlam = 1\t\t;0 = No. 1 = Has Slam Boost (Press K key)\n");
	XwauCraft_ReadSlam(NULL, path, &slam);
	check(slam.has_section && slam.equipped, "slam: HasSlam = 1, with a comment after the number");
	write_file(path, "[Slam]\nHasSlam = 0\n");
	XwauCraft_ReadSlam(NULL, path, &slam);
	check(slam.has_section && !slam.equipped, "slam: HasSlam = 0");
	write_file(path, "[Slam]\nOther = 1\nHasSlam_Default = 1\n");
	XwauCraft_ReadSlam(NULL, path, &slam);
	check(slam.has_section && !slam.equipped,
		  "slam: a section without HasSlam gives no SLAM, and a key for an object profile isn't read");
	write_file(path, "[Slam]\nHasSlam = yes\n");
	XwauCraft_ReadSlam(NULL, path, &slam);
	check(slam.has_section && !slam.equipped, "slam: a HasSlam that would crash XWAU gives no SLAM");
	write_file(path, "[Slam]\n; HasSlam = 1\n[Other]\nHasSlam = 1\n");
	XwauCraft_ReadSlam(NULL, path, &slam);
	check(!slam.has_section && !slam.equipped, "slam: a section with only comments counts as missing");
	write_file(txt, "HasSlam = 2\n");
	XwauCraft_ReadSlam(txt, path, &slam);
	check(slam.has_section && slam.equipped,
		  "slam: <model>Slam.txt is read first, and any value but 0 is on");
	FILE* f = fopen(txt, "wb");
	slam.cost = 6;
	XwauCraft_WriteSlam(f, &slam);
	slam.cost = -1;
	XwauCraft_WriteSlam(f, &slam);
	fclose(f);
	check(same_file(txt, "slam: {equipped: true, enable_cost: 6}\nslam: {equipped: true}\n"),
		  "slam: the group is written with its cost, or without it");

	/* The hook's setting. */
	int cost = 99;
	check(!XwauCraft_ReadSlamCost(game, &cost) && cost == -1, "slam: no cost without hook_slam.dll");
	snprintf(path, sizeof path, "%s/hook_slam.dll", game);
	write_file(path, "MZ HasSlam");
	check(XwauCraft_ReadSlamCost(game, &cost) && cost == 0,
		  "slam: a hook without SlamEnablePenalty takes no charge");
	write_file(path, "MZ HasSlam SlamEnablePenalty wave\\overdrive.lst");
	check(XwauCraft_ReadSlamCost(game, &cost) && cost == 4, "slam: the hook's default cost is 4");
	snprintf(hooks, sizeof hooks, "%s/Hooks.ini", game);
	write_file(hooks, "[hook_slam]\nSlamEnablePenalty = 9\n");
	check(XwauCraft_ReadSlamCost(game, &cost) && cost == 9, "slam: the cost comes from Hooks.ini");
	snprintf(path, sizeof path, "%s/hook_slam.cfg", game);
	write_file(path, "SlamEnablePenalty = 0x10\n");
	check(XwauCraft_ReadSlamCost(game, &cost) && cost == 16, "slam: hook_slam.cfg is read first");
	write_file(path, "SlamEnablePenalty = -1\n");
	check(XwauCraft_ReadSlamCost(game, &cost) && cost == -1, "slam: a cost outside 0 to 127 is left out");
	remove(path);

	/* The model files. Object type 12 loads the first list row. */
	snprintf(path, sizeof path, "%s/FlightModels/Spacecraft0.LST", game);
	write_file(path, "FlightModels\\MissileBoat.opt\r\nFlightModels\\Tug.opt\r\n");
	snprintf(path, sizeof path, "%s/FlightModels/Equipment0.LST", game);
	write_file(path, "");
	FakeExe exe;
	fake_exe_init(&exe);
	fake_type(&exe, 12, 0, 0);
	fake_type(&exe, 13, 1, 1);
	fake_exe_write(&exe, game);
	snprintf(path, sizeof path, "%s/FlightModels/MissileBoat.ini", game);
	write_file(path, "[Other]\nA = 1\n");
	snprintf(path, sizeof path, "%s/FlightModels/Tug.ini", game);
	write_file(path, "[Slam]\nHasSlam = 0\n");
	snprintf(path, sizeof path, "%s/FlightModels/Racer.ini", game);
	write_file(path, "[Slam]\nHasSlam = 1\n");
	check(XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL), "slam: the model files are written");
	snprintf(path, sizeof path, "%s/models/racer.yaml", flight);
	check(same_file(path, "# Made by the OpenXWA mod importer.\nslam: {equipped: true, enable_cost: 9}\n"),
		  "slam: a model with HasSlam = 1 gets the group, with the hook's cost");
	snprintf(path, sizeof path, "%s/models/missileboat.yaml", flight);
	check(same_file(path, "# Made by the OpenXWA mod importer.\nslam: {equipped: true, enable_cost: 9}\n"),
		  "slam: the Missile Boat's model has SLAM without a section");
	snprintf(path, sizeof path, "%s/models/tug.yaml", flight);
	check(!IsFile(path), "slam: a model with HasSlam = 0 gets no group");
	snprintf(path, sizeof path, "%s/FlightModels/MissileBoat.ini", game);
	write_file(path, "[Slam]\nHasSlam = 0\n");
	snprintf(path, sizeof path, "%s/models/missileboat.yaml", flight);
	remove(path);
	check(XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) && !IsFile(path),
		  "slam: the Missile Boat's model has no SLAM with HasSlam = 0");
	snprintf(path, sizeof path, "%s/models/racer.yaml", flight);
	remove(path);
	snprintf(txt, sizeof txt, "%s/hook_slam.dll", game);
	remove(txt);
	check(XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) && !IsFile(path),
		  "slam: nothing is written without hook_slam.dll");

	/* The rule. */
	char settings[1200];
	snprintf(settings, sizeof settings, "%s/slam_flight.yaml", scratch);
	remove(hooks);
	write_file(txt, "MZ HasSlam SlamEnablePenalty wave\\overdrive.lst");
	check(XwauFlightSettings_Write(game, &g_names, &g_stock, settings) &&
			  same_file(settings, "# Made by the OpenXWA mod importer.\nrules:\n"
								  "  slam_not_equipped_message: true\n"),
		  "slam: hook_slam makes a craft without SLAM answer the key");

	/* The sounds. */
	uint8_t fmt[64], wav[512];
	const uint8_t samples[] = { 0, 1, 2, 3 };
	snprintf(path, sizeof path, "%s/Wave/OverDrive", game);
	MakeDirs(path);
	make_fmt(fmt, 1, 1, 2, 16);
	const size_t wav_size = make_wav(wav, fmt, 16, samples, 4);
	snprintf(path, sizeof path, "%s/Wave/OverDrive/PowerUp.wav", game);
	WriteWholeFile(path, wav, wav_size);
	snprintf(path, sizeof path, "%s/Wave/OverDrive/PowerDn.wav", game);
	WriteWholeFile(path, wav, wav_size);
	snprintf(path, sizeof path, "%s/Wave/OverDrive.lst", game);
	write_file(path, "PowerUp.wav\t96 2000\r\nPowerDn.wav\t90 2800\r\n");
	snprintf(path, sizeof path, "%s/sounds.yaml", flight);
	check(
		XwauSoundBanks_Write(game, &g_names, flight, files) &&
			same_file(
				path,
				"# Made by the OpenXWA mod importer.\nbanks:\n  sounds: # Wave/OverDrive.lst\n"
				"    sounds:\n"
				"      overdrive_on: {file: \"Wave/OverDrive/PowerUp.wav\", volume: 96, distance_m: 200}\n"
				"      overdrive_off: {file: \"Wave/OverDrive/PowerDn.wav\", volume: 90, distance_m: 250}\n"),
		"slam: the two sounds of OverDrive.lst, without hook_sounds_count.dll");
	snprintf(path, sizeof path, "%s/Wave/OverDrive/PowerUp.wav", files);
	check(IsFile(path), "slam: the sound files are copied");

	/* With a Sounds bank, both lists go into one bank. A line without a
	   file is silent, and so is a missing line. */
	snprintf(path, sizeof path, "%s/hook_sounds_count.dll", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/hook_engine_sound.dll", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/Wave/Sfx_Sounds", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Sounds/Target.wav", game);
	WriteWholeFile(path, wav, wav_size);
	snprintf(path, sizeof path, "%s/Wave/Sfx_Sounds.lst", game);
	write_file(path, "Target.wav\r\n");
	snprintf(path, sizeof path, "%s/Wave/OverDrive.lst", game);
	write_file(path, "Missing.wav 96 2000\r\n");
	snprintf(path, sizeof path, "%s/sounds.yaml", flight);
	size_t size = 0;
	char* text = XwauSoundBanks_Write(game, &g_names, flight, files) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "  sounds: # Wave/Sfx_Sounds.lst and Wave/OverDrive.lst\n    sounds:\n"
							   "      player_targeted: {file: \"Wave/Sfx_Sounds/Target.wav\", volume: 127, "
							   "distance_m: 200}\n"
							   "      overdrive_on: {silent: true}\n      overdrive_off: {silent: true}\n"),
		  "slam: the sounds join the Sounds bank; a missing file and a missing line are silent");
	free(text);

	/* A hook that doesn't load the list. */
	write_file(txt, "MZ HasSlam SlamEnablePenalty");
	text = XwauSoundBanks_Write(game, &g_names, flight, files) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "  sounds: # Wave/Sfx_Sounds.lst\n") && !strstr(text, "overdrive"),
		  "slam: the list isn't read when the hook doesn't load it");
	free(text);
}

static void test_illumination_rule(const char* scratch) {
	char game[1024], flight[1024], path[1300];
	snprintf(game, sizeof game, "%s/illumination_game", scratch);
	snprintf(flight, sizeof flight, "%s/illumination_flight", scratch);
	snprintf(path, sizeof path, "%s/FlightModels", game);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/models", flight);
	MakeDirs(path);
	snprintf(path, sizeof path, "%s/FlightModels/Lit.opt", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/FlightModels/Unlit.opt", game);
	write_file(path, "");
	snprintf(path, sizeof path, "%s/models/lit.glb", flight);
	write_glb(path,
			  "{\"asset\":{\"version\":\"2.0\"},\"materials\":[{\"name\":\"Hull\"},{\"name\":\"Windows\","
			  "\"extensions\":{\"AERON_flight_model\":{\"tags\":[\"engine_glow\",\"illumination\"]}}}]}");
	snprintf(path, sizeof path, "%s/models/unlit.glb", flight);
	write_glb(path, "{\"asset\":{\"version\":\"2.0\"},\"materials\":[{\"name\":\"Hull\","
					"\"extensions\":{\"AERON_flight_model\":{\"tags\":[\"engine_glow\"]}}}]}");
	size_t size = 0;
	snprintf(path, sizeof path, "%s/models/lit.yaml", flight);
	char* text =
		XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "surfaces:\n  illumination: {dark_when_disabled: true}\n"),
		  "craft: a model with illumination materials gets the rule that darkens them");
	free(text);
	snprintf(path, sizeof path, "%s/models/unlit.yaml", flight);
	check(!IsFile(path), "craft: a model without illumination materials gets no file for it");
}

static void test_hyperspace(const char* scratch) {
	char game[1024], stock[1024], out[1024], flight[1024], path[1300], settings[1300];
	snprintf(game, sizeof game, "%s/hs_game", scratch);
	snprintf(stock, sizeof stock, "%s/hs_stock", scratch);
	snprintf(out, sizeof out, "%s/hs_out", scratch);
	snprintf(flight, sizeof flight, "%s/hs_flight", scratch);
	const char* const dirs[] = { "Missions", "FlightModels", "Wave/Sfx_EnterHyperspace" };
	for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; ++i) {
		snprintf(path, sizeof path, "%s/%s", game, dirs[i]);
		MakeDirs(path);
	}
	snprintf(path, sizeof path, "%s/MISSIONS", stock);
	MakeDirs(path);
	const char* const files[][2] = {
		{ "hook_interdictor.dll", "" },
		{ "hook_hyperspace.dll", "" },
		{ "hook_engine_sound.dll", "" },
		{ "hook_sounds_count.dll", "" },
		{ "ddraw_effects.dll", "MZ [Interdiction]" },
		{ "Hooks.ini", "[hook_hyperspace]\nShortHyperspaceEffect = 0\n" },
		{ "FlightModels/Isd.ini",
		  "[Interdictor]\nIsInterdictor = 1\n"
		  "[Hyperspace]\nOutOfHyperspaceSpeed = 10800\nIntoHyperspaceSpeed = 40000\n" },
		{ "FlightModels/Interdictor2Interdictor.txt", "IsInterdictor = 0\n" },
		{ "FlightModels/Empty.ini", "[Interdictor]\nOther = 1\n" },
		/* ddraw skips Region=2, and the sound hook reads it. */
		{ "Missions/m1.ini", "[Hyperspace]\nShortHyperspaceEffect = 1\n"
							 "[Interdiction]\nRegion=2\nRegion = 1, 9, 5 ;regions\n[Other]\nRegion = 3\n" },
		{ "Missions/m2_Hyperspace.txt", "ShortHyperspaceEffect = 9\n" },
		{ "Wave/Sfx_EnterHyperspace.lst", "Unused\nJump.wav 90 2000\n" },
	};
	for (size_t i = 0; i < sizeof files / sizeof files[0]; ++i) {
		snprintf(path, sizeof path, "%s/%s", game, files[i][0]);
		write_file(path, files[i][1]);
	}
	static const char* const kNames[] = { "Red", "Blue" };
	static const int kCrafts[] = { 1, 2 };
	snprintf(path, sizeof path, "%s/Missions/m1.tie", game);
	write_tie(path, 2, kNames, kCrafts);
	snprintf(path, sizeof path, "%s/Missions/m2.tie", game);
	write_tie(path, 2, kNames, kCrafts);

	XwauHyperspaceModes modes;
	check(XwauHyperspace_ReadModes(game, &modes) && modes.interdictor && modes.hyperspace &&
			  modes.global_mode == 0 && modes.any_short && modes.interdiction_look,
		  "hyperspace: the hooks, the global mode, and a mission that turns short mode on");
	check(
		XwauHyperspace_MissionUseSpeeds(game, "Missions/m1", &modes) == 1 &&
			XwauHyperspace_MissionUseSpeeds(game, "Missions/m2", &modes) == -1,
		"hyperspace: with short mode off globally, only the missions that turn it on use the speeds; a value "
		"out of range is the global one");
	unsigned regions = 0;
	check(XwauHyperspace_DdrawRegions(game, "Missions/m1", &regions) && regions == ((1u << 1) | (1u << 5)),
		  "hyperspace: ddraw skips Region=2, splits at commas, reads pieces with atoi, drops regions past 7, "
		  "and "
		  "stops at the next section");

	snprintf(settings, sizeof settings, "%s/hs_flight.yaml", scratch);
	size_t size = 0;
	char* text =
		XwauFlightSettings_Write(game, &g_names, &g_stock, settings) ? ReadWholeFile(settings, &size) : NULL;
	check(text && strstr(text, "  ai_arrival_stops_before_point: true\n"),
		  "hyperspace: the hook changes the AI arrival test, also with short mode off");
	check(text && strstr(text, "mission_settings:\n  use_hyperspace_speeds: false\n") &&
			  strstr(text, "hyperspace:\n  arrival_speed_mglt: 12743.111\n  departure_speed_mglt: 12743.111\n"
						   "  departure_acceleration_mglt: 127431.111\n  arrival_braking_seconds: 0.5\n"),
		  "hyperspace: the hook's default speeds, and the speeds off by default when the global mode is 0");
	free(text);

	XwauMissions* missions = XwauMissions_Load(game, false);
	check(missions && XwauMissionFiles_Write(game, missions, stock, out, &g_names, kDesignScale, NULL),
		  "hyperspace: mission files written");
	XwauMissions_Free(missions);
	snprintf(path, sizeof path, "%s/missions/m1.yaml", out);
	text = ReadWholeFile(path, &size);
	check(text &&
			  strstr(text, "  use_hyperspace_speeds: true\n"
						   "  hyperspace_regions: {1: {look: interdiction}, 2: {arrival_sound: abort}}\n"),
		  "hyperspace: the mission's speeds, ddraw's look regions and the sound hook's regions, without "
		  "regions "
		  "past 3");
	free(text);

	snprintf(path, sizeof path, "%s/models/isd.yaml", flight);
	text = XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "hyperspace: {gravity_well: true, arrival_speed_mglt: 4800.000}\n"),
		  "hyperspace: the model's gravity well and arrival speed; a speed past 32767 is left out");
	free(text);
	snprintf(path, sizeof path, "%s/models/interdictor2.yaml", flight);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "hyperspace: {gravity_well: false}\n"),
		  "hyperspace: <model>Interdictor.txt without an INI");
	free(text);
	snprintf(path, sizeof path, "%s/models/empty.yaml", flight);
	text = ReadWholeFile(path, &size);
	check(text && strstr(text, "hyperspace: {gravity_well: false}\n"),
		  "hyperspace: a section without IsInterdictor turns the gravity well off, as in the hook");
	free(text);

	uint8_t fmt[64], wav[256];
	const uint8_t pcm[4] = { 0 };
	make_fmt(fmt, 1, 1, 2, 16);
	snprintf(path, sizeof path, "%s/Wave/Sfx_EnterHyperspace/Jump.wav", game);
	WriteWholeFile(path, wav, make_wav(wav, fmt, 16, pcm, 4));
	char bank_files[1024];
	snprintf(bank_files, sizeof bank_files, "%s/hs_files", scratch);
	snprintf(path, sizeof path, "%s/sounds.yaml", flight);
	text = XwauSoundBanks_Write(game, &g_names, flight, bank_files) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "  enter_hyperspace: # Wave/Sfx_EnterHyperspace.lst\n    unlisted: silent\n"),
		  "hyperspace: the EnterHyperspace bank, silent past its list");
	free(text);

	/* Short mode off in every mission: no speeds. */
	snprintf(path, sizeof path, "%s/Missions/m1.ini", game);
	write_file(path, "[Interdiction]\nRegion = 1\n");
	check(XwauHyperspace_ReadModes(game, &modes) && !modes.any_short,
		  "hyperspace: no mission uses short mode");
	snprintf(path, sizeof path, "%s/models/isd.yaml", flight);
	text = XwauCraft_Write(game, flight, &g_names, &g_stock, NULL, NULL) ? ReadWholeFile(path, &size) : NULL;
	check(text && strstr(text, "hyperspace: {gravity_well: true}\n"),
		  "hyperspace: the model's speeds are left out when no mission uses short mode");
	free(text);
}

int main(void) {
	char scratch[1024];
	const char* tmp = getenv("TMPDIR");
	snprintf(scratch, sizeof scratch, "%s/xwau_rules_test", tmp && tmp[0] ? tmp : "/tmp");
	RemoveTree(scratch);
	MakeDirs(scratch);
	init_names();
	test_rules(scratch);
	test_sections(scratch);
	test_skins(scratch);
	test_skybox_rotation();
	test_skyboxes(scratch);
	test_clouds(scratch);
	test_cloud_regions(scratch);
	test_hdr_cubes(scratch);
	test_cube_faces(scratch);
	test_craft(scratch);
	test_model(scratch);
	test_text(scratch);
	test_objects(scratch);
	test_hangars(scratch);
	test_decimals(scratch);
	test_game_files(scratch);
	test_stock_tour(scratch);
	test_mission_files(scratch);
	test_flight_settings(scratch);
	test_exe_patches(scratch);
	test_formations(scratch);
	test_projectiles(scratch);
	test_object_limits(scratch);
	test_hangar_crafts(scratch);
	test_weapon_lock(scratch);
	test_mission_settings(scratch);
	test_model_swaps(scratch);
	test_craft_names(scratch);
	test_front_planet(scratch);
	test_headlights(scratch);
	test_mission_tie(scratch);
	test_warhead_pools(scratch);
	test_gunner_seats(scratch);
	test_turret_ignore(scratch);
	test_weapon_stats(scratch);
	test_stats_profiles(scratch);
	test_sound_banks(scratch);
	test_slam(scratch);
	test_hyperspace(scratch);
	test_illumination_rule(scratch);
	RemoveTree(scratch);
	printf("%s\n", g_failures ? "FAILED" : "passed");
	return g_failures ? 1 : 0;
}
