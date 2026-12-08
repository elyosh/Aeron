#include "tza.h"

#include <string.h>

static float half_to_float(uint16_t h) {
	const uint32_t sign = (uint32_t)(h & 0x8000u) << 16, exponent = (h >> 10) & 0x1Fu, mantissa = h & 0x3FFu;
	uint32_t bits;
	if (exponent == 0) {
		if (mantissa == 0) {
			bits = sign;
		} else {
			/* A subnormal: shift the mantissa up until its leading 1 is the
			 * implicit bit. */
			int shift = 0;
			uint32_t m = mantissa;
			while (!(m & 0x400u)) {
				m <<= 1;
				++shift;
			}
			bits = sign | (uint32_t)(127 - 15 + 1 - shift) << 23 | (m & 0x3FFu) << 13;
		}
	} else if (exponent == 31) {
		bits = sign | 0x7F800000u | mantissa << 13;
	} else {
		bits = sign | (exponent + 127 - 15) << 23 | mantissa << 13;
	}
	float f;
	memcpy(&f, &bits, sizeof f);
	return f;
}

/* Finds tensor `name` in a TZA file (version 2). The file starts with a
 * header that holds the magic 0x41D7, the version, and at byte 4 the offset
 * of the table. For each tensor, the table holds its name, rank, dims,
 * layout, type and the offset of its data. All numbers are little
 * endian. */
bool tza_find(const uint8_t* file, size_t size, const char* name, TzaTensor* out) {
	uint64_t table;
	uint32_t count;
	if (size < 12 || file[0] != 0xD7 || file[1] != 0x41 || file[2] != 2)
		return false;
	memcpy(&table, file + 4, 8);
	if (table > size - 4)
		return false;
	memcpy(&count, file + table, 4);
	const uint8_t* at = file + table + 4;
	const uint8_t* end = file + size;
	const size_t name_length = strlen(name);
	for (uint32_t i = 0; i < count; ++i) {
		uint16_t length;
		if (end - at < 2)
			return false;
		memcpy(&length, at, 2);
		at += 2;
		if (end - at < (ptrdiff_t)length + 1)
			return false;
		const bool match = length == name_length && memcmp(at, name, length) == 0;
		at += length;
		const uint32_t rank = *at++;
		if (rank > 4 || end - at < (ptrdiff_t)(4 * rank + rank + 1 + 8))
			return false;
		TzaTensor t = { .rank = rank, .count = 1 };
		for (uint32_t r = 0; r < rank; ++r) {
			memcpy(&t.dims[r], at, 4);
			at += 4;
			t.count *= t.dims[r];
		}
		at += rank; /* skips the layout */
		t.type = (char)*at++;
		uint64_t offset;
		memcpy(&offset, at, 8);
		at += 8;
		if (!match)
			continue;
		const uint64_t bytes = t.count * (t.type == 'h' ? 2u : 4u);
		if ((t.type != 'h' && t.type != 'f') || offset > size || bytes > size - offset)
			return false;
		t.data = file + offset;
		*out = t;
		return true;
	}
	return false;
}

float tza_value(const TzaTensor* t, uint64_t i) {
	if (t->type == 'h') {
		uint16_t h;
		memcpy(&h, t->data + 2 * i, 2);
		return half_to_float(h);
	}
	float f;
	memcpy(&f, t->data + 4 * i, 4);
	return f;
}
