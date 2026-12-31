#include "xwau_hdr_cube.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aeron/byte_order.h"
#include "util.h"
#include "xwau_config.h"
#include "xwau_cube_faces.h"

/* The pixels start after "DDS ", the header and the DX10 header. */
#define DDS_HEADER_SIZE 148
#define DDS_HEIGHT 12
#define DDS_WIDTH 16
#define DDS_MIP_COUNT 28
#define DDS_FOURCC 84
#define DDS_DXGI_FORMAT 128
#define DXGI_FORMAT_R16G16B16A16_FLOAT 10
#define TEXEL_SIZE 8
/* environment_bake only makes specular cubes of these sizes. */
#define LIGHT_MIN_SIZE 16
#define LIGHT_MAX_SIZE 2048

static bool set_error_message(char* err, size_t errsz, const char* format, ...) {
	if (err && errsz) {
		va_list args;
		va_start(args, format);
		vsnprintf(err, errsz, format, args);
		va_end(args);
	}
	return false;
}

/* ===== light.txt ========================================================= */

/* Reads the `count` numbers of `key`, separated by commas. */
static bool read_numbers(const XwauLines* lines, const char* key, int count, float* out) {
	char value[256];
	XwauLines_Value(lines, key, XWAU_RULES_CPP, value, sizeof value);
	const int found =
		count == 3 ? sscanf(value, "%f , %f , %f", &out[0], &out[1], &out[2]) : sscanf(value, "%f", &out[0]);
	bool ok = found == count;
	for (int i = 0; ok && i < count; ++i)
		ok = isfinite(out[i]);
	return ok;
}

/* Reads light.txt. ddraw doesn't load a cube when one of the 14 values is
 * missing, so the values that the import doesn't use are checked too. */
static bool read_sun(const char* path, XwauHdrSun* out, char* err, size_t errsz) {
	memset(out, 0, sizeof *out);
	XwauLines lines = { 0 };
	XwauLines_Read(path, "", XWAU_RULES_CPP, &lines);
	float has_sun = 0.0f, unused[3];
	const char* bad = NULL;
	if (!read_numbers(&lines, "has_sun", 1, &has_sun))
		bad = "has_sun";
	else if (!read_numbers(&lines, "sun_dir", 3, out->direction))
		bad = "sun_dir";
	else if (!read_numbers(&lines, "sun_color", 3, out->color))
		bad = "sun_color";
	else if (!read_numbers(&lines, "sun_solid_angle", 1, &out->solid_angle))
		bad = "sun_solid_angle";
	else if (!read_numbers(&lines, "sun_energy_fraction", 1, unused))
		bad = "sun_energy_fraction";
	char sh[16];
	for (int i = 0; !bad && i < 9; ++i) {
		snprintf(sh, sizeof sh, "sky_sh%d", i);
		if (!read_numbers(&lines, sh, 3, unused))
			bad = sh;
	}
	XwauLines_Free(&lines);
	if (bad)
		return set_error_message(err, errsz, "%s doesn't have a valid %s", path, bad);

	const float* d = out->direction;
	const float* c = out->color;
	out->present = has_sun != 0.0f && c[0] >= 0.0f && c[1] >= 0.0f && c[2] >= 0.0f &&
				   c[0] + c[1] + c[2] > 0.0f && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 1e-6f;
	if (!out->present)
		memset(out, 0, sizeof *out);
	return true;
}

/* ===== light.dds ========================================================= */

static float half_to_float(uint16_t half) {
	const int exponent = half >> 10 & 0x1F, mantissa = half & 0x3FF;
	const float sign = half & 0x8000 ? -1.0f : 1.0f;
	if (exponent == 0x1F)
		return mantissa ? NAN : sign * INFINITY;
	return sign *
		   (exponent ? ldexpf((float)(mantissa | 0x400), exponent - 25) : ldexpf((float)mantissa, -24));
}

/* Checks the header of light.dds and returns its face size, or 0 after setting
 * `err`. `face_bytes` gets the size of a face with its mip levels. */
static int check_header(const char* path, const uint8_t* header, size_t* face_bytes, char* err,
						size_t errsz) {
	if (memcmp(header, "DDS ", 4) != 0 || memcmp(header + DDS_FOURCC, "DX10", 4) != 0 ||
		Aeron_ReadU32Le(header + DDS_DXGI_FORMAT) != DXGI_FORMAT_R16G16B16A16_FLOAT) {
		set_error_message(err, errsz, "%s isn't an RGBA16F .dds file with a DX10 header", path);
		return 0;
	}
	const uint32_t size = Aeron_ReadU32Le(header + DDS_WIDTH);
	uint32_t levels = Aeron_ReadU32Le(header + DDS_MIP_COUNT);
	if (size != Aeron_ReadU32Le(header + DDS_HEIGHT) || size < LIGHT_MIN_SIZE || size > LIGHT_MAX_SIZE ||
		(size & (size - 1)) != 0) {
		set_error_message(err, errsz,
						  "the faces of %s must be square, with a power of two from %d to %d as their size",
						  path, LIGHT_MIN_SIZE, LIGHT_MAX_SIZE);
		return 0;
	}
	*face_bytes = 0;
	levels = levels ? levels : 1;
	for (uint32_t level = 0, n = size; level < levels && n; ++level, n /= 2)
		*face_bytes += (size_t)n * n * TEXEL_SIZE;
	return (int)size;
}

bool XwauHdrCube_LightPath(const char* dir, char* out, size_t cap) {
	return Xwau_FindFile(dir, "hdr\\light.dds", out, cap);
}

XwauHdrCube XwauHdrCube_Read(const char* dir, XwauHdrSun* sun, char* err, size_t errsz) {
	memset(sun, 0, sizeof *sun);
	char hdr[1024], text[1024], light[1024];
	if (!Xwau_FindDir(dir, "hdr", hdr, sizeof hdr))
		return XWAU_HDR_CUBE_NONE;
	if (!Xwau_FindFile(dir, "hdr\\light.txt", text, sizeof text) ||
		!XwauHdrCube_LightPath(dir, light, sizeof light)) {
		set_error_message(
			err, errsz,
			"%s doesn't have both light.txt and light.dds. XWAU makes them from the .hdr images when it "
			"loads a mission that uses this cube",
			hdr);
		return XWAU_HDR_CUBE_BAD;
	}
	if (!read_sun(text, sun, err, errsz))
		return XWAU_HDR_CUBE_BAD;
	uint8_t header[DDS_HEADER_SIZE];
	FILE* f = fopen(light, "rb");
	size_t face_bytes = 0;
	const bool read = f && fread(header, 1, sizeof header, f) == sizeof header;
	bool ok = read ? check_header(light, header, &face_bytes, err, errsz) != 0
				   : set_error_message(err, errsz, "%s is too short", light);
	if (ok && (fseek(f, 0, SEEK_END) != 0 || ftell(f) < (long)(DDS_HEADER_SIZE + 6 * face_bytes)))
		ok = set_error_message(err, errsz, "%s is too short", light);
	if (f)
		fclose(f);
	return ok ? XWAU_HDR_CUBE_FOUND : XWAU_HDR_CUBE_BAD;
}

bool XwauHdrCube_ReadLight(const char* dir, XwauHdrLight* out, char* err, size_t errsz) {
	memset(out, 0, sizeof *out);
	char path[1024];
	if (!XwauHdrCube_LightPath(dir, path, sizeof path))
		return set_error_message(err, errsz, "%s has no hdr/light.dds", dir);
	size_t size = 0, face_bytes = 0;
	uint8_t* data = (uint8_t*)ReadWholeFile(path, &size);
	bool ok = data && size >= DDS_HEADER_SIZE;
	if (!ok)
		set_error_message(err, errsz, "%s can't be read", path);
	else
		ok = (out->size = check_header(path, data, &face_bytes, err, errsz)) != 0;
	if (ok && size < DDS_HEADER_SIZE + 6 * face_bytes)
		ok = set_error_message(err, errsz, "%s is too short", path);
	const size_t texels = (size_t)out->size * (size_t)out->size;
	void* faces[6] = { NULL };
	for (int face = 0; ok && face < 6; ++face) {
		float* rgb = (float*)(faces[face] = malloc(texels * 3 * sizeof(float)));
		if (!rgb)
			ok = set_error_message(err, errsz, "%s: out of memory", path);
		const uint8_t* source = data + DDS_HEADER_SIZE + (size_t)face * face_bytes;
		for (size_t i = 0; ok && i < texels * 3; ++i) {
			rgb[i] = half_to_float(Aeron_ReadU16Le(source + i / 3 * TEXEL_SIZE + i % 3 * 2));
			if (!isfinite(rgb[i]) || rgb[i] < 0.0f)
				ok = set_error_message(err, errsz, "%s has a negative or infinite pixel", path);
		}
	}
	free(data);
	if (ok)
		XwauCubeFaces_Convert(faces, out->size, 3 * sizeof(float));
	for (int face = 0; face < 6; ++face)
		out->rgb[face] = (float*)faces[face];
	if (!ok)
		XwauHdrCube_FreeLight(out);
	return ok;
}

void XwauHdrCube_FreeLight(XwauHdrLight* light) {
	for (int face = 0; face < 6; ++face)
		free(light->rgb[face]);
	memset(light, 0, sizeof *light);
}
