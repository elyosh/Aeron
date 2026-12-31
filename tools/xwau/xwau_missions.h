#ifndef AERON_XWAU_MISSIONS_H
#define AERON_XWAU_MISSIONS_H

/*
 * Reads what the XWAU missions (in Missions/, Melee/ and Combat/) give to the
 * models. The missions are read once for all the converted models:
 *
 *   - Skin lines (hook_32bpp), read with the C# rules. The global context
 *     comes from FlightModels/Skins.txt, or else from the [Skins] section of
 *     FlightModels/default.ini. Then each mission with a .ini or _Skins.txt
 *     file adds a context, in lower-case path order. The context holds the
 *     mission's own lines (XwauMissions_OwnSkinLines), or the global lines
 *     when it has none.
 *
 *   - Articulation lists (hook_sfoils). The [<Section>_fg_N] sections of a
 *     mission give flight group N its own lists. <Section> is one of the
 *     model sections (xwau_model.h). Each section is read from
 *     <mission>_<Section>_fg_N.txt, or else from that section of the
 *     mission's .ini. The craft type of the flight group, read from the
 *     mission's .TIE, gives its model through the craft list
 *     (FlightModels/Spacecraft0.LST). Each distinct set of lists for a model
 *     is a variant. The variant is named after the first flight group that
 *     uses it ("1b0m7fw_fg13"), with the missions in lower-case name order,
 *     first Missions/, then Melee/ and Combat/. Its articulation groups are
 *     `variant.<variant>.<group>`, and the mission selects them. When a mesh
 *     is listed twice, the first line is used.
 *
 *   - Start lines (hook_sfoils). The lines "fg, N, close_SFoils, 1" and
 *     "fg, N, open_LandingGears, 1" start flight group N with its S-foils or
 *     landing gear deployed. They are read from <mission>.txt, or else from
 *     the [mission_tie] section of the mission's .ini.
 */

#include <stdbool.h>
#include <stddef.h>

#include "opt_gltf.h"
#include "xwau_config.h"

typedef struct XwauMissions XwauMissions;

/* Reads the missions of the installation. Returns NULL when out of memory.
 * With `report_problems`, problems in the mission files are reported to
 * stderr. A model conversion turns this off, because every model would
 * repeat the same reports. */
XwauMissions* XwauMissions_Load(const char* game, bool report_problems);
void XwauMissions_Free(XwauMissions* missions);

/* Lists the missions in folder `dir` (Missions, Melee or Combat) that have a
 * .ini, _Objects.txt, _Skins.txt, _Hyperspace.txt, _Interdiction.txt or
 * _SFoils*.txt file, or a .txt file next to their .TIE. The names are in
 * lower case and sorted. Returns false when out of memory. */
bool XwauMissions_Names(const char* game, const char* dir, XwauLines* out);

/* Reads the skin lines of mission `base` ("<dir>/<name>") from
 * <mission>_Skins.txt, or else from the [Skins] section of <mission>.ini.
 * There are no lines when it has neither. */
bool XwauMissions_OwnSkinLines(const char* game, const char* base, XwauLines* out);

/* The skin contexts. Context 0 is the global one. */
size_t XwauMissions_SkinContextCount(const XwauMissions* missions);
const XwauLines* XwauMissions_SkinContext(const XwauMissions* missions, size_t index);

/* Appends the variant articulations of `model` to `out`, which holds
 * `*count` entries out of `cap`. They are sorted by variant name, then by
 * group in list order, then by mesh. Returns false when they do not fit. */
bool XwauMissions_Articulations(const XwauMissions* missions, const char* model,
								OptGltfComponentArticulation* out, size_t* count, size_t cap,
								const char* label);

/* What a mission selects for one of its flight groups. */
typedef struct XwauFlightGroupArticulation {
	int flight_group;     /* in the XWAU mission */
	const char* start[2]; /* the groups it starts deployed: "sfoils", "landing_gear" */
	size_t start_count;
	char variant[128]; /* variant of its lists, or "" */
} XwauFlightGroupArticulation;

/* Returns the flight groups of mission `base` ("<dir>/<lower-case name>")
 * that have start lines or a variant, sorted by flight group. */
size_t XwauMissions_FlightGroupArticulations(const XwauMissions* missions, const char* base,
											 const XwauFlightGroupArticulation** out);

/* A flight group of an XWA .TIE. */
typedef struct XwauTieFlightGroup {
	char name[21];   /* ISO-8859-1 */
	int craft;       /* craft type */
	int craft_count; /* the number of craft in each wave */
	int markings;
	int rank; /* the AI rank (groupAI), from 0 to 5 in the game */
	char cargo[21];
	int region;   /* the region of its first start point, from 0 */
	int backdrop; /* the backdrop's id, or 0 */
} XwauTieFlightGroup;

/* Reads the flight groups of the .TIE file `path`. Returns NULL when it
 * cannot be read. */
XwauTieFlightGroup* XwauTie_FlightGroups(const char* path, size_t* count);

typedef struct XwauRegionLight {
	float color[3];
	float backdrop_scale;
} XwauRegionLight;

/* Reads the light of region `region` as XWAU's renderer uses it. As in the
 * game, a backdrop is a light when its cargo is an intensity above 0, and its
 * name is the light's colour ("1.0 0.41 0.23"). XWAU limits the intensity to 1,
 * and dims the lights that aren't suns to a quarter. When a region has no lit
 * sun, XWAU uses its first light as the sun and doesn't dim it.
 *
 * When `cube_sun` isn't NULL, it's the light of an HDR cube's sun. It replaces
 * the light of the region's suns, or the first light when no sun is lit.
 *
 * `color` gets the sum of the lights, or white (1, 1, 1) without lights.
 * `backdrop_scale` gets the backdrop_light_scale for the environment manifest,
 * which is 0.25 when a sun is lit. OpenXWA applies it to every light that isn't
 * a sun, so it can't leave the first one undimmed. When no sun is lit, the scale
 * gives all these lights together the same luminance as in XWAU instead. */
void XwauTie_RegionLight(const XwauTieFlightGroup* groups, size_t count, int region, const float* cube_sun,
						 XwauRegionLight* out);

/* Reports each mission of folder `dir` (Missions, Melee or Combat) that has
 * flight groups with an AI rank above 5. The game only has ranks 0 to 5, and
 * the craft of such a flight group use values that the original reads past
 * the end of its rank tables. */
void XwauTie_ReportRanks(const char* game, const char* dir);

/* The mission type of an XWA .TIE: 5 for a Death Star mission. */
#define XWAU_TIE_MISSION_TYPE_DEATH_STAR 5

/* Reads the mission type of the .TIE file `path`. Returns -1 when it cannot
 * be read. */
int XwauTie_MissionType(const char* path);

#endif /* AERON_XWAU_MISSIONS_H */
