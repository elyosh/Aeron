#include "gltf_json.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t read_u32(const unsigned char* in) {
	return (uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
}

/* Reads `length` bytes from the current position of `f`, 0-terminated. */
static char* read_text(FILE* f, size_t length) {
	char* text = malloc(length + 1);
	if (text && fread(text, 1, length, f) != length) {
		free(text);
		return NULL;
	}
	if (text)
		text[length] = '\0';
	return text;
}

char* GltfJson_Read(const char* path, size_t* size) {
	*size = 0;
	FILE* f = fopen(path, "rb");
	if (!f)
		return NULL;
	char* text = NULL;
	unsigned char header[20];
	const size_t read = fread(header, 1, sizeof header, f);
	if (read >= 4 && memcmp(header, "glTF", 4) == 0) {
		/* A GLB starts with a header, then the JSON chunk's length and type. */
		if (read == sizeof header && read_u32(header + 4) == 2 && memcmp(header + 16, "JSON", 4) == 0) {
			*size = read_u32(header + 12);
			text = read_text(f, *size);
		}
	} else if (fseek(f, 0, SEEK_END) == 0) {
		const long length = ftell(f);
		if (length >= 0 && fseek(f, 0, SEEK_SET) == 0) {
			*size = (size_t)length;
			text = read_text(f, *size);
		}
	}
	fclose(f);
	if (!text)
		*size = 0;
	return text;
}
