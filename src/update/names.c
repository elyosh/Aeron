#include "names.h"

#include <string.h>

bool AeronUpdateNames_IsValid(const char* name) {
	const size_t length = strlen(name);
	if (length == 0 || length >= AERON_UPDATE_FILE_NAME_SIZE || name[0] == '.')
		return false;
	for (size_t i = 0; i < length; i++) {
		const unsigned char c = (unsigned char)name[i];
		if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' || c == ':')
			return false;
	}
	return true;
}

int AeronUpdateNames_Find(const AeronUpdateNames* names, const char* name) {
	for (int i = 0; i < names->count; i++) {
		if (strcmp(names->names[i], name) == 0)
			return i;
	}
	return -1;
}

bool AeronUpdateNames_Read(const uint8_t* text, size_t size, AeronUpdateNames* out) {
	char name[AERON_UPDATE_FILE_NAME_SIZE];
	size_t start = 0;
	memcpy(out->names[0], AERON_UPDATE_NAMES_FILE, sizeof AERON_UPDATE_NAMES_FILE);
	out->count = 1;
	while (start < size) {
		size_t end = start;
		while (end < size && text[end] != '\n')
			end++;
		/* A file that was written on Windows ends its lines with "\r\n". */
		const size_t length = end > start && text[end - 1] == '\r' ? end - 1 - start : end - start;
		if (length > 0) {
			if (length >= sizeof name)
				return false;
			memcpy(name, text + start, length);
			name[length] = '\0';
			if (!AeronUpdateNames_IsValid(name))
				return false;
			if (AeronUpdateNames_Find(out, name) < 0) {
				if (out->count == AERON_UPDATE_MAX_NAMES)
					return false;
				memcpy(out->names[out->count++], name, length + 1);
			}
		}
		start = end + 1;
	}
	return true;
}
