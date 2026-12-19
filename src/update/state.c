#include "state.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "files.h"

#define STATE_FORMAT 1
#define STATE_MAX_SIZE (64 * 1024)
#define PATH_SIZE 4096

static bool state_path(const char* folder, const char* name, char out[PATH_SIZE]) {
	const int length = snprintf(out, PATH_SIZE, "%s/%s", folder, name);
	return length > 0 && length < PATH_SIZE;
}

/* Copies the string at `key`. A string that is missing reads as "". Returns
 * false when the value isn't a string or doesn't fit in `out`. */
static bool read_string(const cJSON* object, const char* key, char* out, size_t out_size) {
	const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
	out[0] = '\0';
	if (!item)
		return true;
	if (!cJSON_IsString(item) || strlen(item->valuestring) >= out_size)
		return false;
	memcpy(out, item->valuestring, strlen(item->valuestring) + 1);
	return true;
}

static bool read_build(const cJSON* object, AeronUpdateBuild* build) {
	const cJSON* number = cJSON_GetObjectItemCaseSensitive(object, "build");
	const cJSON* config_version = cJSON_GetObjectItemCaseSensitive(object, "config_version");
	if (!cJSON_IsObject(object) || !cJSON_IsNumber(number) || !(number->valuedouble >= 1) ||
		!(number->valuedouble <= 9007199254740992.0))
		return false;
	build->number = (int64_t)number->valuedouble;
	if (cJSON_IsNumber(config_version) && config_version->valuedouble >= 0 &&
		config_version->valuedouble <= INT_MAX)
		build->config_version = (int)config_version->valuedouble;
	return read_string(object, "channel", build->channel, sizeof build->channel) &&
		   read_string(object, "version", build->version, sizeof build->version) &&
		   read_string(object, "commit", build->commit, sizeof build->commit) &&
		   read_string(object, "date", build->date, sizeof build->date) && build->version[0] != '\0';
}

static bool read_moves(const cJSON* root, AeronUpdateState* out) {
	const cJSON* moves = cJSON_GetObjectItemCaseSensitive(root, "moves");
	const cJSON* move;
	if (!cJSON_IsArray(moves))
		return false;
	cJSON_ArrayForEach(move, moves) {
		if (out->move_count == AERON_UPDATE_STATE_MAX_MOVES)
			return false;
		AeronUpdateStateMove* entry = &out->moves[out->move_count++];
		entry->is_old = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(move, "old"));
		entry->is_new = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(move, "new"));
		if (!cJSON_IsObject(move) || !read_string(move, "name", entry->name, sizeof entry->name) ||
			!AeronUpdateNames_IsValid(entry->name) || (!entry->is_old && !entry->is_new))
			return false;
	}
	return true;
}

static bool read_state(const cJSON* root, AeronUpdateState* out) {
	static const char* const kinds[] = { "none", "staged", "swapping", "applied" };
	const cJSON* format = cJSON_GetObjectItemCaseSensitive(root, "format");
	const cJSON* state = cJSON_GetObjectItemCaseSensitive(root, "state");
	const cJSON* previous = cJSON_GetObjectItemCaseSensitive(root, "previous");
	const cJSON* starts = cJSON_GetObjectItemCaseSensitive(root, "starts");
	int kind = 0;
	/* A newer build of the game may have written a format that this one
	   doesn't know. What it staged is then left alone. */
	if (!cJSON_IsNumber(format) || format->valuedouble != STATE_FORMAT || !cJSON_IsString(state))
		return false;
	while (kind < 4 && strcmp(state->valuestring, kinds[kind]) != 0)
		kind++;
	if (kind == 4)
		return false;
	out->kind = (AeronUpdateStateKind)kind;
	if (out->kind != AERON_UPDATE_STATE_NONE &&
		!read_build(cJSON_GetObjectItemCaseSensitive(root, "staged"), &out->staged))
		return false;
	if (previous) {
		if (!read_build(previous, &out->previous))
			return false;
		out->has_previous = true;
	}
	if (cJSON_IsNumber(starts) && starts->valuedouble >= 0 && starts->valuedouble <= INT_MAX)
		out->starts = (int)starts->valuedouble;
	/* An error that is too long for `error` is dropped. */
	if (!read_string(root, "error", out->error, sizeof out->error))
		out->error[0] = '\0';
	return out->kind != AERON_UPDATE_STATE_SWAPPING || read_moves(root, out);
}

void AeronUpdateState_Read(const char* folder, AeronUpdateState* out) {
	char path[PATH_SIZE];
	uint8_t* data = NULL;
	size_t size = 0;
	memset(out, 0, sizeof *out);
	if (!state_path(folder, "state.json", path) || !AeronUpdateFiles_Read(path, STATE_MAX_SIZE, &data, &size))
		return;
	cJSON* root = cJSON_ParseWithLength((const char*)data, size);
	free(data);
	if (!read_state(root, out))
		memset(out, 0, sizeof *out);
	cJSON_Delete(root);
}

static bool add_build(cJSON* root, const char* key, const AeronUpdateBuild* build) {
	cJSON* object = cJSON_AddObjectToObject(root, key);
	return object && cJSON_AddStringToObject(object, "channel", build->channel) &&
		   cJSON_AddNumberToObject(object, "build", (double)build->number) &&
		   cJSON_AddStringToObject(object, "version", build->version) &&
		   cJSON_AddStringToObject(object, "commit", build->commit) &&
		   cJSON_AddStringToObject(object, "date", build->date) &&
		   cJSON_AddNumberToObject(object, "config_version", build->config_version);
}

static bool add_moves(cJSON* root, const AeronUpdateState* state) {
	cJSON* moves = cJSON_AddArrayToObject(root, "moves");
	bool ok = moves != NULL;
	for (int i = 0; ok && i < state->move_count; i++) {
		cJSON* move = cJSON_CreateObject();
		ok = move && cJSON_AddItemToArray(moves, move);
		if (!ok)
			cJSON_Delete(move);
		ok = ok && cJSON_AddStringToObject(move, "name", state->moves[i].name) &&
			 cJSON_AddBoolToObject(move, "old", state->moves[i].is_old) &&
			 cJSON_AddBoolToObject(move, "new", state->moves[i].is_new);
	}
	return ok;
}

bool AeronUpdateState_Write(const char* folder, const AeronUpdateState* state) {
	static const char* const kinds[] = { "none", "staged", "swapping", "applied" };
	char path[PATH_SIZE], temporary[PATH_SIZE];
	if (!state_path(folder, "state.json", path) || !state_path(folder, "state.json.tmp", temporary))
		return false;

	cJSON* root = cJSON_CreateObject();
	bool ok = root && cJSON_AddNumberToObject(root, "format", STATE_FORMAT) &&
			  cJSON_AddStringToObject(root, "state", kinds[state->kind]);
	if (ok && state->kind != AERON_UPDATE_STATE_NONE)
		ok = add_build(root, "staged", &state->staged);
	if (ok && state->has_previous)
		ok = add_build(root, "previous", &state->previous);
	if (ok && state->starts > 0)
		ok = cJSON_AddNumberToObject(root, "starts", state->starts) != NULL;
	if (ok && state->error[0] != '\0')
		ok = cJSON_AddStringToObject(root, "error", state->error) != NULL;
	if (ok && state->kind == AERON_UPDATE_STATE_SWAPPING)
		ok = add_moves(root, state);
	char* text = ok ? cJSON_Print(root) : NULL;
	cJSON_Delete(root);
	ok = text && AeronUpdateFiles_MakeFolder(folder) &&
		 AeronUpdateFiles_Write(temporary, (const uint8_t*)text, strlen(text), false) &&
		 AeronUpdateFiles_Rename(temporary, path);
	cJSON_free(text);
	return ok;
}
