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

static bool read_build(const cJSON* object, AeronUpdateInfo* info) {
	const cJSON* build = cJSON_GetObjectItemCaseSensitive(object, "build");
	const cJSON* config_version = cJSON_GetObjectItemCaseSensitive(object, "config_version");
	if (!cJSON_IsObject(object) || !cJSON_IsNumber(build) || !(build->valuedouble >= 1) ||
		!(build->valuedouble <= 9007199254740992.0))
		return false;
	info->build = (int64_t)build->valuedouble;
	if (cJSON_IsNumber(config_version) && config_version->valuedouble >= 0 &&
		config_version->valuedouble <= INT_MAX)
		info->package.config_version = (int)config_version->valuedouble;
	return read_string(object, "channel", info->channel, sizeof info->channel) &&
		   read_string(object, "version", info->version, sizeof info->version) &&
		   read_string(object, "commit", info->commit, sizeof info->commit) &&
		   read_string(object, "date", info->date, sizeof info->date) && info->version[0] != '\0';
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
	const cJSON* format = cJSON_GetObjectItemCaseSensitive(root, "format");
	const cJSON* state = cJSON_GetObjectItemCaseSensitive(root, "state");
	/* A newer build of the game may have written a format that this one
	   doesn't know. Its staged build is then left alone. */
	if (cJSON_IsNumber(format) && format->valuedouble == STATE_FORMAT && cJSON_IsString(state) &&
		strcmp(state->valuestring, "staged") == 0 &&
		read_build(cJSON_GetObjectItemCaseSensitive(root, "staged"), &out->staged))
		out->kind = AERON_UPDATE_STATE_STAGED;
	else
		memset(out, 0, sizeof *out);
	cJSON_Delete(root);
}

bool AeronUpdateState_Write(const char* folder, const AeronUpdateState* state) {
	char path[PATH_SIZE], temporary[PATH_SIZE];
	const bool is_staged = state->kind == AERON_UPDATE_STATE_STAGED;
	if (!state_path(folder, "state.json", path) || !state_path(folder, "state.json.tmp", temporary))
		return false;

	cJSON* root = cJSON_CreateObject();
	cJSON* staged = is_staged ? cJSON_AddObjectToObject(root, "staged") : NULL;
	bool ok = root && cJSON_AddNumberToObject(root, "format", STATE_FORMAT) &&
			  cJSON_AddStringToObject(root, "state", is_staged ? "staged" : "none");
	if (is_staged) {
		const AeronUpdateInfo* info = &state->staged;
		ok = ok && staged && cJSON_AddStringToObject(staged, "channel", info->channel) &&
			 cJSON_AddNumberToObject(staged, "build", (double)info->build) &&
			 cJSON_AddStringToObject(staged, "version", info->version) &&
			 cJSON_AddStringToObject(staged, "commit", info->commit) &&
			 cJSON_AddStringToObject(staged, "date", info->date) &&
			 cJSON_AddNumberToObject(staged, "config_version", info->package.config_version);
	}
	char* text = ok ? cJSON_Print(root) : NULL;
	cJSON_Delete(root);
	ok = text && AeronUpdateFiles_MakeFolder(folder) &&
		 AeronUpdateFiles_Write(temporary, (const uint8_t*)text, strlen(text), false) &&
		 AeronUpdateFiles_Rename(temporary, path);
	cJSON_free(text);
	return ok;
}
