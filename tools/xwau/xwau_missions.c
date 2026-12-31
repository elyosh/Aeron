#include "xwau_missions.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "util.h"
#include "xwau_game_tables.h"
#include "xwau_mission_tie.h"
#include "xwau_model.h"

#define TAG_MAX 63
#define COMPONENT_MAX 254
#define FLIGHT_GROUP_MAX 192

/* An XWA .TIE file has a header, followed by the flight groups. */
#define TIE_HEADER_SIZE 0x23F0
#define TIE_FLIGHT_GROUP_SIZE 0xE3E
#define TIE_FLIGHT_GROUP_NAME 20
#define TIE_FLIGHT_GROUP_CARGO 0x28 /* 20 characters */
#define TIE_FLIGHT_GROUP_CRAFT 0x6B
#define TIE_FLIGHT_GROUP_CRAFT_COUNT 0x6C
#define TIE_FLIGHT_GROUP_RANK 0x72
#define TIE_FLIGHT_GROUP_MARKINGS 0x73
#define TIE_FLIGHT_GROUP_REGION 0xDAA
#define TIE_FLIGHT_GROUP_BACKDROP 0xE12 /* 32 bits */
/* The craft type of a backdrop, and the backdrop ids of the suns. */
#define TIE_CRAFT_BACKDROP 183
#define TIE_BACKDROP_SUN_FIRST 84
#define TIE_BACKDROP_SUN_LAST 93
/* XWAU multiplies the lights that aren't suns by this (PrimarySurface.cpp
 * TagXWALights). */
#define TIE_BACKDROP_LIGHT 0.25f
/* The header's mission type byte. */
#define TIE_MISSION_TYPE 0x23AC

static const char* const kMissionDirs[] = { "Missions", "Melee", "Combat" };

typedef struct MeshEntry {
	int mesh, angle, speed, speed_back;
} MeshEntry;

typedef struct GroupList {
	char group[512];
	MeshEntry* meshes;
	size_t count;
} GroupList;

typedef struct Lists {
	GroupList* groups;
	size_t count;
} Lists;

typedef struct Variant {
	char name[128];
	Lists lists;
} Variant;

typedef struct ModelVariants {
	char model[256]; /* lower case */
	Variant* variants;
	size_t count;
} ModelVariants;

/* The flight groups that a mission starts deployed or gives a variant. */
typedef struct MissionArticulations {
	char base[256]; /* "<dir>/<lower-case name>" */
	XwauFlightGroupArticulation* fgs;
	size_t count;
} MissionArticulations;

struct XwauMissions {
	bool report;
	XwauLines* contexts;
	size_t context_count;
	ModelVariants* models;
	size_t model_count;
	MissionArticulations* missions;
	size_t mission_count;
};

static void lists_free(Lists* lists) {
	for (size_t i = 0; i < lists->count; ++i)
		free(lists->groups[i].meshes);
	free(lists->groups);
	memset(lists, 0, sizeof *lists);
}

/* Reports a problem that makes the import fail, if reporting is on. A model
 * conversion turns reporting off, and the importer's own load reports it. */
UTIL_PRINTF(3, 4) static void fatal(const XwauMissions* m, const char* base, const char* format, ...) {
	if (!m->report)
		return;
	char text[2048];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof text, format, args);
	va_end(args);
	ReportFatal(base, "%s", text);
}

/* ---- Skin contexts ------------------------------------------------------------ */

/* The global skin lines. The skins hook is a C# hook. */
static bool global_skin_lines(const char* game, XwauLines* out) {
	XwauSection section;
	if (!XwauSection_ReadGlobal(game, "Skins", XWAU_RULES_CS, &section))
		return false;
	*out = section.lines;
	return true;
}

static bool copy_lines(const XwauLines* from, XwauLines* to) {
	memset(to, 0, sizeof *to);
	to->items = (char**)calloc(from->count ? from->count : 1, sizeof *to->items);
	if (!to->items)
		return false;
	for (; to->count < from->count; ++to->count)
		if (!(to->items[to->count] = StrDup(from->items[to->count])))
			return false;
	return true;
}

/* Lists the missions that have a .ini or _Skins.txt file, as "<dir>/<base>".
 * Each mission is listed once, with the spelling found first. The list is
 * sorted by lower-case path. */
static bool skin_missions(const char* game, XwauLines* out) {
	memset(out, 0, sizeof *out);
	XwauLines keys = { 0 };
	bool ok = true;
	for (size_t d = 0; ok && d < sizeof kMissionDirs / sizeof kMissionDirs[0]; ++d) {
		char dir[1024];
		if (Xwau_FindDir(game, kMissionDirs[d], dir, sizeof dir)) {
			size_t count = 0;
			char** entries = ListDir(dir, true, &count);
			for (size_t i = 0; ok && i < count; ++i) {
				size_t base_len;
				if (EndsWithNoCase(entries[i], ".ini"))
					base_len = strlen(entries[i]) - 4;
				else if (EndsWithNoCase(entries[i], "_skins.txt"))
					base_len = strlen(entries[i]) - 10;
				else
					continue;
				char path[1024], key[1024];
				if (!(ok = PathFormat(path, sizeof path, "%s/%.*s", kMissionDirs[d], (int)base_len,
									  entries[i])))
					break;
				LowerCopy(key, sizeof key, path);
				bool seen = false;
				for (size_t k = 0; !seen && k < keys.count; ++k)
					seen = strcmp(keys.items[k], key) == 0;
				if (seen)
					continue;
				/* Each entry is "<key>\n<path>", so sorting the entries sorts by key. */
				const size_t size = strlen(key) + strlen(path) + 2;
				char* entry = (char*)malloc(size);
				char** slot = entry ? ARRAY_PUSH(keys.items, keys.count) : NULL;
				if (!(ok = slot != NULL)) {
					free(entry);
					break;
				}
				snprintf(entry, size, "%s\n%s", key, path);
				*slot = entry;
			}
			FreeList(entries, count);
		}
	}
	if (ok && keys.count)
		qsort(keys.items, keys.count, sizeof *keys.items, CompareStrings);
	for (size_t i = 0; ok && i < keys.count; ++i) {
		const char* path = strchr(keys.items[i], '\n') + 1;
		ok = XwauLines_Add(out, path, strlen(path));
	}
	XwauLines_Free(&keys);
	return ok;
}

static bool load_skin_contexts(const char* game, XwauMissions* m) {
	XwauLines global, missions;
	if (!global_skin_lines(game, &global))
		return false;
	if (!skin_missions(game, &missions)) {
		XwauLines_Free(&global);
		return false;
	}
	m->contexts = (XwauLines*)calloc(missions.count + 1, sizeof *m->contexts);
	bool ok = m->contexts != NULL;
	if (ok) {
		m->contexts[0] = global;
		m->context_count = 1;
		memset(&global, 0, sizeof global);
	}
	for (size_t i = 0; ok && i < missions.count; ++i) {
		/* The mission's own lines, or the global ones when it has none. */
		XwauLines* lines = &m->contexts[m->context_count];
		ok = XwauMissions_OwnSkinLines(game, missions.items[i], lines);
		if (ok && !lines->count)
			ok = copy_lines(&m->contexts[0], lines);
		m->context_count += ok;
	}
	XwauLines_Free(&global);
	XwauLines_Free(&missions);
	return ok;
}

bool XwauMissions_OwnSkinLines(const char* game, const char* base, XwauLines* out) {
	XwauSection section;
	if (!XwauSection_ReadMission(game, base, "Skins", XWAU_RULES_CS, &section))
		return false;
	*out = section.lines;
	return true;
}

size_t XwauMissions_SkinContextCount(const XwauMissions* missions) { return missions->context_count; }

const XwauLines* XwauMissions_SkinContext(const XwauMissions* missions, size_t index) {
	return &missions->contexts[index];
}

/* ---- Articulation lists ------------------------------------------------------- */

bool XwauMissions_Names(const char* game, const char* dir_name, XwauLines* out) {
	memset(out, 0, sizeof *out);
	bool ok = true;
	char dir[1024];
	if (Xwau_FindDir(game, dir_name, dir, sizeof dir)) {
		size_t count = 0;
		char** entries = ListDir(dir, false, &count);
		for (size_t i = 0; ok && i < count; ++i) {
			char lower[1024];
			LowerCopy(lower, sizeof lower, entries[i]);
			const size_t len = strlen(lower);
			char names[4][1024];
			int n = 0;
			static const char* const suffixes[] = { ".ini", "_objects.txt", "_skins.txt", "_hyperspace.txt",
													"_interdiction.txt" };
			for (size_t s = 0; s < sizeof suffixes / sizeof suffixes[0]; ++s)
				if (EndsWithNoCase(lower, suffixes[s]))
					snprintf(names[n++], sizeof names[0], "%.*s", (int)(len - strlen(suffixes[s])), lower);
			if (EndsWithNoCase(lower, ".txt")) {
				const char* sfoils = strstr(lower, "_sfoils");
				if (sfoils) {
					snprintf(names[n++], sizeof names[0], "%.*s", (int)(sfoils - lower), lower);
				} else {
					char tie[1024];
					snprintf(tie, sizeof tie, "%.*s.tie", (int)(len - 4), lower);
					bool has_tie = false;
					for (size_t j = 0; !has_tie && j < count; ++j)
						has_tie = strcasecmp(entries[j], tie) == 0;
					if (has_tie)
						snprintf(names[n++], sizeof names[0], "%.*s", (int)(len - 4), lower);
				}
			}
			for (int k = 0; ok && k < n; ++k) {
				bool seen = false;
				for (size_t j = 0; !seen && j < out->count; ++j)
					seen = strcmp(out->items[j], names[k]) == 0;
				if (seen)
					continue;
				ok = XwauLines_Add(out, names[k], strlen(names[k]));
			}
		}
		FreeList(entries, count);
	}
	if (ok && out->count)
		qsort(out->items, out->count, sizeof *out->items, CompareStrings);
	return ok;
}

/* Splits "<section>_fg_<N>" into the section and N. N must have no leading
 * zeros. */
static bool split_fg_section(const char* section, char* base, size_t cap, int* fg) {
	const char* at = NULL;
	for (const char* p = section; *p; ++p)
		if (strncasecmp(p, "_fg_", 4) == 0)
			at = p;
	if (!at || at == section)
		return false;
	const char* digits = at + 4;
	if (!*digits || (digits[0] == '0' && digits[1]))
		return false;
	long long value = 0;
	for (const char* d = digits; *d; ++d) {
		if (*d < '0' || *d > '9')
			return false;
		if (value < 100000000)
			value = value * 10 + (*d - '0');
	}
	snprintf(base, cap, "%.*s", (int)(at - section), section);
	*fg = (int)value;
	return true;
}

/* The section names of an INI file, in order. */
static bool ini_sections(const char* path, XwauLines* out) {
	memset(out, 0, sizeof *out);
	FILE* f = path ? fopen(path, "rb") : NULL;
	if (!f)
		return true;
	char line[4096];
	bool ok = true;
	while (ok && fgets(line, sizeof line, f)) {
		Xwau_Trim(line, XWAU_RULES_CPP);
		const size_t len = strlen(line);
		if (len >= 2 && line[0] == '[' && line[len - 1] == ']') {
			ok = XwauLines_Add(out, line + 1, len - 2);
		}
	}
	fclose(f);
	return ok;
}

static GroupList* group_list(Lists* lists, const char* group) {
	for (size_t i = 0; i < lists->count; ++i)
		if (strcmp(lists->groups[i].group, group) == 0)
			return &lists->groups[i];
	GroupList* g = ARRAY_PUSH(lists->groups, lists->count);
	if (!g)
		return NULL;
	snprintf(g->group, sizeof g->group, "%s", group);
	return g;
}

typedef struct FlightGroupLists {
	int fg;
	const char* start[2]; /* the groups its start lines deploy, in order */
	size_t start_count;
	Lists lists;
} FlightGroupLists;

/* Finds flight group `fg` in `fgs`, or adds it. Returns NULL when out of
 * memory. */
static FlightGroupLists* flight_group_lists(FlightGroupLists** fgs, size_t* count, int fg) {
	for (size_t i = 0; i < *count; ++i)
		if ((*fgs)[i].fg == fg)
			return &(*fgs)[i];
	FlightGroupLists* entry = ARRAY_PUSH(*fgs, *count);
	if (!entry)
		return NULL;
	entry->fg = fg;
	return entry;
}

/* Adds the start lines "fg, N, close_SFoils, 1" and
 * "fg, N, open_LandingGears, 1" of mission `base` (xwau_mission_tie.h), in
 * the order of their lines. */
static bool start_lines(const char* game, const char* base, FlightGroupLists** fgs, size_t* count) {
	XwauMissionTie tie;
	if (!XwauMissionTie_Read(game, base, &tie))
		return false;
	bool ok = true;
	for (size_t i = 0; ok && i < tie.fg_count; ++i) {
		const XwauMissionTieFlightGroup* values = &tie.fgs[i];
		if (!values->close_sfoils && !values->open_landing_gear)
			continue;
		/* No mission has such a flight group. */
		if (values->fg < 0 || values->fg > FLIGHT_GROUP_MAX)
			continue;
		FlightGroupLists* entry = flight_group_lists(fgs, count, values->fg);
		if (!(ok = entry != NULL))
			break;
		const bool sfoils_first = values->close_sfoils && (!values->open_landing_gear ||
														   values->close_sfoils < values->open_landing_gear);
		if (values->close_sfoils && sfoils_first)
			entry->start[entry->start_count++] = "sfoils";
		if (values->open_landing_gear)
			entry->start[entry->start_count++] = "landing_gear";
		if (values->close_sfoils && !sfoils_first)
			entry->start[entry->start_count++] = "sfoils";
	}
	XwauMissionTie_Free(&tie);
	return ok;
}

/* Reads the lists of each flight group of mission `base` from its
 * [<Section>_fg_N] sections. */
static bool mission_lists(const char* game, const XwauMissions* m, const char* base, FlightGroupLists** out,
						  size_t* count) {
	char rel[1100], ini[1024];
	if (!PathFormat(rel, sizeof rel, "%s.ini", base))
		return false;
	const bool has_ini = Xwau_FindFile(game, rel, ini, sizeof ini);
	XwauLines sections;
	if (!ini_sections(has_ini ? ini : NULL, &sections))
		return false;
	/* Add the sections of the <mission>_<section>.txt files, in listing order. */
	const char* slash = strrchr(base, '/');
	char dir_name[256], prefix[512];
	snprintf(dir_name, sizeof dir_name, "%.*s", (int)(slash - base), base);
	snprintf(prefix, sizeof prefix, "%s_", slash + 1);
	bool ok = true;
	char dir[1024];
	if (Xwau_FindDir(game, dir_name, dir, sizeof dir)) {
		size_t n = 0;
		char** entries = ListDir(dir, false, &n);
		for (size_t i = 0; ok && i < n; ++i) {
			const size_t len = strlen(entries[i]), plen = strlen(prefix);
			if (len >= plen + 4 && strncasecmp(entries[i], prefix, plen) == 0 &&
				EndsWithNoCase(entries[i], ".txt")) {
				ok = XwauLines_Add(&sections, entries[i] + plen, len - plen - 4);
			}
		}
		FreeList(entries, n);
	}
	for (size_t s = 0; ok && s < sections.count; ++s) {
		char section_base[512], group[512];
		int fg;
		/* The hook writes N with std::to_string, so a model section with
		   another N never matches. */
		if (!split_fg_section(sections.items[s], section_base, sizeof section_base, &fg))
			continue;
		if (!XwauModel_SectionGroup(section_base, group, sizeof group))
			continue;
		bool seen = false;
		for (size_t j = 0; !seen && j < s; ++j)
			seen = Xwau_SameName(sections.items[j], sections.items[s]);
		if (seen)
			continue;
		/* No mission has such a flight group. */
		if (fg > FLIGHT_GROUP_MAX)
			continue;
		if (strlen(group) > TAG_MAX) {
			fatal(m, base, "[%s]: the group name '%s' is longer than %d characters", sections.items[s], group,
				  TAG_MAX);
			continue;
		}
		XwauSection section;
		XwauMeshLine* mesh_lines = NULL;
		size_t mesh_count = 0;
		ok = XwauSection_ReadMission(game, base, sections.items[s], XWAU_RULES_CPP, &section) &&
			 XwauModel_MeshLines(&section.lines, &mesh_lines, &mesh_count, m->report ? base : NULL,
								 sections.items[s]);
		XwauSection_Free(&section);
		/* Add the meshes to the flight group's list for this group. */
		FlightGroupLists* entry = ok ? flight_group_lists(out, count, fg) : NULL;
		GroupList* list = entry ? group_list(&entry->lists, group) : NULL;
		ok = ok && list;
		for (size_t i = 0; ok && i < mesh_count; ++i) {
			const long long* v = mesh_lines[i].values;
			/* The hook skips a mesh outside 0 to COMPONENT_MAX, an angle outside
			   -128 to 255 and speeds outside 0 to 255. XWAU uses the first line
			   of a mesh. */
			if (v[0] < 0 || v[0] > COMPONENT_MAX || v[1] < -128 || v[1] > 255 || v[2] < 0 || v[2] > 255 ||
				v[3] < 0 || v[3] > 255)
				continue;
			bool listed = false;
			for (size_t k = 0; !listed && k < list->count; ++k)
				listed = list->meshes[k].mesh == (int)v[0];
			if (listed)
				continue;
			MeshEntry* mesh = ARRAY_PUSH(list->meshes, list->count);
			if ((ok = mesh != NULL))
				*mesh = (MeshEntry) { (int)v[0], (int)v[1], (int)v[2], (int)v[3] };
		}
		free(mesh_lines);
		/* Remove the group if it has no meshes. */
		if (ok && list && !list->count) {
			free(list->meshes);
			*list = entry->lists.groups[--entry->lists.count];
		}
	}
	XwauLines_Free(&sections);
	return ok;
}

static bool same_lists(const Lists* a, const Lists* b) {
	if (a->count != b->count)
		return false;
	for (size_t i = 0; i < a->count; ++i) {
		const GroupList* other = NULL;
		for (size_t j = 0; !other && j < b->count; ++j)
			if (strcmp(a->groups[i].group, b->groups[j].group) == 0)
				other = &b->groups[j];
		if (!other || other->count != a->groups[i].count)
			return false;
		for (size_t k = 0; k < other->count; ++k) {
			bool found = false;
			for (size_t l = 0; !found && l < other->count; ++l)
				found = memcmp(&a->groups[i].meshes[k], &other->meshes[l], sizeof(MeshEntry)) == 0;
			if (!found)
				return false;
		}
	}
	return true;
}

XwauTieFlightGroup* XwauTie_FlightGroups(const char* path, size_t* count) {
	*count = 0;
	FILE* f = fopen(path, "rb");
	if (!f)
		return NULL;
	uint8_t header[4];
	int16_t groups = 0;
	if (fread(header, 1, 4, f) == 4)
		groups = (int16_t)(header[2] | (header[3] << 8));
	XwauTieFlightGroup* out = (XwauTieFlightGroup*)calloc(groups > 0 ? (size_t)groups : 1, sizeof *out);
	for (int16_t i = 0; out && i < groups; ++i) {
		uint8_t record[TIE_FLIGHT_GROUP_BACKDROP + 4];
		if (fseek(f, TIE_HEADER_SIZE + (long)i * TIE_FLIGHT_GROUP_SIZE, SEEK_SET) != 0 ||
			fread(record, 1, sizeof record, f) != sizeof record) {
			Report(path, "the file ends before flight group %d of %d, so the importer reads %d flight groups",
				   i, groups, i);
			break;
		}
		XwauTieFlightGroup* g = &out[(*count)++];
		memcpy(g->name, record, TIE_FLIGHT_GROUP_NAME);
		g->name[TIE_FLIGHT_GROUP_NAME] = 0;
		g->craft = record[TIE_FLIGHT_GROUP_CRAFT];
		g->craft_count = record[TIE_FLIGHT_GROUP_CRAFT_COUNT];
		g->markings = record[TIE_FLIGHT_GROUP_MARKINGS];
		g->rank = record[TIE_FLIGHT_GROUP_RANK];
		memcpy(g->cargo, record + TIE_FLIGHT_GROUP_CARGO, sizeof g->cargo - 1);
		g->cargo[sizeof g->cargo - 1] = 0;
		g->region = record[TIE_FLIGHT_GROUP_REGION];
		const uint8_t* backdrop = record + TIE_FLIGHT_GROUP_BACKDROP;
		g->backdrop = (int32_t)((uint32_t)backdrop[0] | (uint32_t)backdrop[1] << 8 |
								(uint32_t)backdrop[2] << 16 | (uint32_t)backdrop[3] << 24);
	}
	fclose(f);
	return out;
}

/* Reads the colour and the intensity of the light of flight group `g` in
 * region `region`. Limits the intensity to 1, as XWAU does. Returns false when
 * `g` isn't a light in that region. */
static bool read_region_light(const XwauTieFlightGroup* g, int region, float color[3], float* intensity) {
	*intensity = 0.0f;
	if (g->craft != TIE_CRAFT_BACKDROP || g->backdrop == 0 || g->region != region ||
		sscanf(g->cargo, "%f", intensity) != 1 || !(*intensity > 0.0f))
		return false;
	*intensity = fminf(*intensity, 1.0f);
	memset(color, 0, 3 * sizeof *color);
	sscanf(g->name, "%f %f %f", &color[0], &color[1], &color[2]);
	for (int c = 0; c < 3; ++c)
		if (!isfinite(color[c]) || color[c] < 0.0f)
			color[c] = 0.0f;
	return true;
}

static bool is_sun(const XwauTieFlightGroup* g) {
	return g->backdrop >= TIE_BACKDROP_SUN_FIRST && g->backdrop <= TIE_BACKDROP_SUN_LAST;
}

void XwauTie_RegionLight(const XwauTieFlightGroup* groups, size_t count, int region, const float* cube_sun,
						 XwauRegionLight* out) {
	float color[3], intensity;
	bool has_sun = false;
	for (size_t i = 0; i < count; ++i)
		has_sun |= is_sun(&groups[i]) && read_region_light(&groups[i], region, color, &intensity);

	float sum[3] = { 0.0f, 0.0f, 0.0f };
	/* These add up the luminance of the lights that aren't suns, with and without
	 * XWAU's dimming. */
	float dimmed = 0.0f, full = 0.0f;
	bool first = true;
	for (size_t i = 0; i < count; ++i) {
		if (!read_region_light(&groups[i], region, color, &intensity))
			continue;
		const bool counts_as_sun = has_sun ? is_sun(&groups[i]) : first;
		first = false;
		const float share = !counts_as_sun ? TIE_BACKDROP_LIGHT : cube_sun ? 0.0f : 1.0f;
		for (int c = 0; c < 3; ++c)
			sum[c] += color[c] * intensity * share;
		if (!is_sun(&groups[i])) {
			const float luminance =
				(0.2126f * color[0] + 0.7152f * color[1] + 0.0722f * color[2]) * intensity;
			dimmed += luminance * share;
			full += luminance;
		}
	}
	for (int c = 0; c < 3 && cube_sun; ++c)
		sum[c] += cube_sun[c];
	const float brightest = fmaxf(sum[0], fmaxf(sum[1], sum[2]));
	for (int c = 0; c < 3; ++c)
		out->color[c] = brightest > 0.0f ? sum[c] : 1.0f;
	out->backdrop_scale = has_sun || !(full > 0.0f) ? TIE_BACKDROP_LIGHT : dimmed / full;
}

void XwauTie_ReportRanks(const char* game, const char* dir_name) {
	char dir[1024];
	if (!Xwau_FindDir(game, dir_name, dir, sizeof dir))
		return;
	size_t count = 0;
	char** entries = ListDir(dir, true, &count);
	for (size_t i = 0; i < count; ++i) {
		char path[1100];
		if (!EndsWithNoCase(entries[i], ".tie") || !PathFormat(path, sizeof path, "%s/%s", dir, entries[i]))
			continue;
		size_t group_count = 0;
		XwauTieFlightGroup* groups = XwauTie_FlightGroups(path, &group_count);
		size_t above = 0, first = 0;
		for (size_t g = 0; groups && g < group_count; ++g)
			if (groups[g].rank > 5 && above++ == 0)
				first = g;
		if (above)
			Report(path,
				   "%zu flight group%s an AI rank above 5, such as %s (rank %d). The game only has "
				   "ranks 0 to 5, so their craft use values from past the end of the rank tables, as in "
				   "the original game",
				   above, above == 1 ? " has" : "s have", groups[first].name, groups[first].rank);
		free(groups);
	}
	FreeList(entries, count);
}

int XwauTie_MissionType(const char* path) {
	FILE* f = path ? fopen(path, "rb") : NULL;
	if (!f)
		return -1;
	const int type = fseek(f, TIE_MISSION_TYPE, SEEK_SET) == 0 ? fgetc(f) : EOF;
	fclose(f);
	return type == EOF ? -1 : type;
}

static const ModelVariants* find_model_variants(const XwauMissions* m, const char* model) {
	for (size_t i = 0; i < m->model_count; ++i)
		if (strcmp(m->models[i].model, model) == 0)
			return &m->models[i];
	return NULL;
}

/* The variants of `model`, added when it has none yet. Returns NULL when out
 * of memory. */
static ModelVariants* model_variants(XwauMissions* m, const char* model) {
	for (size_t i = 0; i < m->model_count; ++i)
		if (strcmp(m->models[i].model, model) == 0)
			return &m->models[i];
	ModelVariants* v = ARRAY_PUSH(m->models, m->model_count);
	if (!v)
		return NULL;
	snprintf(v->model, sizeof v->model, "%s", model);
	return v;
}

static int compare_fg(const void* a, const void* b) {
	return ((const FlightGroupLists*)a)->fg - ((const FlightGroupLists*)b)->fg;
}

/* Adds flight group `fg` to the articulations of mission `base`. Returns
 * NULL when out of memory. */
static XwauFlightGroupArticulation* add_articulation(XwauMissions* m, const char* base, int fg) {
	MissionArticulations* mission = m->mission_count ? &m->missions[m->mission_count - 1] : NULL;
	if (!mission || strcmp(mission->base, base) != 0) {
		if (!(mission = ARRAY_PUSH(m->missions, m->mission_count)) ||
			!PathFormat(mission->base, sizeof mission->base, "%s", base))
			return NULL;
	}
	XwauFlightGroupArticulation* entry = ARRAY_PUSH(mission->fgs, mission->count);
	if (!entry)
		return NULL;
	entry->flight_group = fg;
	return entry;
}

static bool load_variants(const char* game, XwauMissions* m) {
	/* The installation's own tables give each flight group's model, as
	   XWAU's hooks get it: craft type, then object type, then list row. They
	   are read when a flight group first needs them. */
	XwauGameTables* tables = NULL;
	bool tables_tried = false;
	bool ok = true;
	for (size_t d = 0; ok && d < sizeof kMissionDirs / sizeof kMissionDirs[0]; ++d) {
		XwauLines names;
		ok = XwauMissions_Names(game, kMissionDirs[d], &names);
		for (size_t n = 0; ok && n < names.count; ++n) {
			char base[1100];
			FlightGroupLists* fgs = NULL;
			size_t count = 0;
			ok = PathFormat(base, sizeof base, "%s/%s", kMissionDirs[d], names.items[n]) &&
				 start_lines(game, base, &fgs, &count) && mission_lists(game, m, base, &fgs, &count);
			size_t group_count = 0;
			XwauTieFlightGroup* groups = NULL;
			char rel[1200], tie[1024];
			if (ok && count && PathFormat(rel, sizeof rel, "%s.tie", base) &&
				Xwau_FindFile(game, rel, tie, sizeof tie))
				groups = XwauTie_FlightGroups(tie, &group_count);
			if (count)
				qsort(fgs, count, sizeof *fgs, compare_fg);
			for (size_t i = 0; ok && i < count; ++i) {
				char variant[128] = "";
				if (fgs[i].lists.count) {
					const char* name = "";
					if ((size_t)fgs[i].fg < group_count && !tables_tried) {
						tables = XwauGameTables_Load(game);
						tables_tried = true;
					}
					if ((size_t)fgs[i].fg < group_count && tables)
						name = XwauGameTables_CraftModel(tables, groups[fgs[i].fg].craft);
					ModelVariants* model = NULL;
					/* The lists of a flight group that the mission doesn't have,
					   or whose craft type has no model, do nothing. */
					if (!groups)
						/* The stock game may have the .TIE, but this reader only
						   looks in the mod. */
						fatal(m, base,
							  "flight group %d has articulation lists, and the importer can't find its craft "
							  "because the mod has no .TIE for the mission",
							  fgs[i].fg);
					else if ((size_t)fgs[i].fg < group_count && !tables)
						fatal(m, base,
							  "flight group %d has articulation lists, and the importer can't find its model "
							  "because XWAU's object tables couldn't be read",
							  fgs[i].fg);
					else if ((size_t)fgs[i].fg < group_count && name[0])
						ok = (model = model_variants(m, name)) != NULL;
					for (size_t v = 0; ok && model && !variant[0] && v < model->count; ++v)
						if (same_lists(&model->variants[v].lists, &fgs[i].lists))
							snprintf(variant, sizeof variant, "%s", model->variants[v].name);
					if (ok && model && !variant[0]) {
						Variant* v = ARRAY_PUSH(model->variants, model->count);
						ok = v != NULL;
						if (ok) {
							/* The name is "<mission>_fg<N>", with every character outside [a-z0-9_]
							 * replaced by '_'. */
							snprintf(v->name, sizeof v->name, "%s_fg%d", names.items[n], fgs[i].fg);
							for (char* c = v->name; *c; ++c)
								if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_'))
									*c = '_';
							v->lists = fgs[i].lists;
							fgs[i].lists = (Lists) { 0 };
							snprintf(variant, sizeof variant, "%s", v->name);
						}
					}
				}
				if (!ok || (!fgs[i].start_count && !variant[0]))
					continue;
				XwauFlightGroupArticulation* entry = add_articulation(m, base, fgs[i].fg);
				ok = entry != NULL;
				if (ok) {
					memcpy(entry->start, fgs[i].start, sizeof entry->start);
					entry->start_count = fgs[i].start_count;
					snprintf(entry->variant, sizeof entry->variant, "%s", variant);
				}
			}
			free(groups);
			for (size_t i = 0; i < count; ++i)
				lists_free(&fgs[i].lists);
			free(fgs);
		}
		XwauLines_Free(&names);
	}
	XwauGameTables_Free(tables);
	return ok;
}

static int compare_meshes(const void* a, const void* b) {
	return ((const MeshEntry*)a)->mesh - ((const MeshEntry*)b)->mesh;
}

/* Sorts each list of each variant by mesh, once, so that the loaded missions
 * are only read afterwards, by any thread. */
static void sort_variant_meshes(XwauMissions* m) {
	for (size_t i = 0; i < m->model_count; ++i)
		for (size_t v = 0; v < m->models[i].count; ++v) {
			Lists* lists = &m->models[i].variants[v].lists;
			for (size_t g = 0; g < lists->count; ++g)
				qsort(lists->groups[g].meshes, lists->groups[g].count, sizeof *lists->groups[g].meshes,
					  compare_meshes);
		}
}

XwauMissions* XwauMissions_Load(const char* game, bool report_problems) {
	XwauMissions* m = (XwauMissions*)calloc(1, sizeof *m);
	if (m)
		m->report = report_problems;
	if (m && load_skin_contexts(game, m) && load_variants(game, m)) {
		sort_variant_meshes(m);
		return m;
	}
	XwauMissions_Free(m);
	return NULL;
}

size_t XwauMissions_FlightGroupArticulations(const XwauMissions* m, const char* base,
											 const XwauFlightGroupArticulation** out) {
	for (size_t i = 0; i < m->mission_count; ++i) {
		if (strcmp(m->missions[i].base, base) == 0) {
			*out = m->missions[i].fgs;
			return m->missions[i].count;
		}
	}
	*out = NULL;
	return 0;
}

void XwauMissions_Free(XwauMissions* m) {
	if (!m)
		return;
	for (size_t i = 0; i < m->context_count; ++i)
		XwauLines_Free(&m->contexts[i]);
	free(m->contexts);
	for (size_t i = 0; i < m->model_count; ++i) {
		for (size_t v = 0; v < m->models[i].count; ++v)
			lists_free(&m->models[i].variants[v].lists);
		free(m->models[i].variants);
	}
	free(m->models);
	for (size_t i = 0; i < m->mission_count; ++i)
		free(m->missions[i].fgs);
	free(m->missions);
	free(m);
}

static int compare_variants(const void* a, const void* b) {
	return strcmp((*(const Variant* const*)a)->name, (*(const Variant* const*)b)->name);
}

bool XwauMissions_Articulations(const XwauMissions* missions, const char* model,
								OptGltfComponentArticulation* out, size_t* count, size_t cap,
								const char* label) {
	char key[256];
	LowerCopy(key, sizeof key, model);
	const ModelVariants* entry = find_model_variants(missions, key);
	if (!entry || !entry->count)
		return true;
	const Variant** sorted = (const Variant**)malloc(entry->count * sizeof *sorted);
	if (!sorted)
		return false;
	for (size_t i = 0; i < entry->count; ++i)
		sorted[i] = &entry->variants[i];
	qsort(sorted, entry->count, sizeof *sorted, compare_variants);
	bool ok = true;
	for (size_t i = 0; ok && i < entry->count; ++i) {
		for (size_t g = 0; ok && g < sorted[i]->lists.count; ++g) {
			const GroupList* list = &sorted[i]->lists.groups[g];
			char tag[1024];
			snprintf(tag, sizeof tag, "variant.%s.%s", sorted[i]->name, list->group);
			if (strlen(tag) > TAG_MAX) {
				ReportFatal(label, "variant %s: the group name '%s' is longer than %d characters",
							sorted[i]->name, tag, TAG_MAX);
				continue;
			}
			for (size_t k = 0; ok && k < list->count; ++k) {
				if (*count == cap) {
					ok = false;
					break;
				}
				OptGltfComponentArticulation* a = &out[(*count)++];
				memset(a, 0, sizeof *a);
				a->component = (uint32_t)list->meshes[k].mesh;
				a->angle = list->meshes[k].angle;
				a->speed = list->meshes[k].speed;
				a->speed_back = list->meshes[k].speed_back;
				snprintf(a->group, sizeof a->group, "%s", tag);
			}
		}
	}
	free(sorted);
	return ok;
}
