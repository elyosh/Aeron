#include "emissive_light_compress.h"

#include "bc5_codec.h"
#include "bc6h_codec.h"
#include "envmap.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TILE AERON_FLIGHT_EMISSIVE_LIGHT_TILE
#define TILE_TEXELS AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS
/* Tiles per task. */
#define CHUNK 64u
/* The largest finite fp16, and 1. */
#define HALF_MAX 0x7BFFu
#define HALF_ONE 0x3C00u

/* Converts a value of at least 0 to fp16, rounding to nearest even and
 * clamping to the largest finite fp16. */
static uint16_t half(float value) {
	if (!(value > 0.0f))
		return 0;
	if (value >= 65504.0f)
		return HALF_MAX;
	uint32_t bits;
	memcpy(&bits, &value, 4);
	const int exponent = (int)((bits >> 23) & 0xFF) - 127 + 15;
	uint32_t mantissa = bits & 0x7FFFFF;
	if (exponent <= 0) {
		if (exponent < -10)
			return 0;
		mantissa |= 0x800000;
		const int shift = 14 - exponent;
		uint32_t h = mantissa >> shift;
		const uint32_t rest = mantissa & ((1u << shift) - 1), middle = 1u << (shift - 1);
		if (rest > middle || (rest == middle && (h & 1)))
			++h;
		return (uint16_t)h;
	}
	uint32_t h = (uint32_t)exponent << 10 | mantissa >> 13;
	const uint32_t rest = mantissa & 0x1FFF;
	if (rest > 0x1000 || (rest == 0x1000 && (h & 1)))
		++h;
	return (uint16_t)h;
}

/* The value of an fp16 of at least 0. */
static float half_value(uint16_t h) {
	const int exponent = h >> 10 & 0x1F;
	const float mantissa = (float)(h & 0x3FF);
	return exponent ? ldexpf(1024.0f + mantissa, exponent - 25) : ldexpf(mantissa, -24);
}

/* The scale of an entry whose largest value is `most`: the smallest fp16
 * of at least `most`, so that the values divided by it are at most 1. */
static uint16_t entry_scale(float most) {
	uint16_t h = half(most);
	if (h == 0)
		return 1;
	if (half_value(h) < most && h < HALF_MAX)
		++h;
	return h;
}

/* Finds, for each texel k of a tile, the texel whose value it takes before
 * compression: itself when a triangle reads it (bit k of `used`). Otherwise,
 * the nearest texel of its 4 x 4 block that a triangle reads, the first in
 * row order among the nearest. BC6H and BC4 encode each block's values
 * along one line, so a 0 at a texel that nothing reads would bend that line
 * away from the texels that show, and change their colour. The game never
 * reads these texels. A block where no texel is read keeps its values. */
static void block_sources(uint64_t used, uint8_t source[TILE_TEXELS]) {
	for (uint32_t k = 0; k < TILE_TEXELS; ++k) {
		source[k] = (uint8_t)k;
		if (used >> k & 1u)
			continue;
		const int x = (int)(k % TILE), y = (int)(k / TILE);
		int best = INT32_MAX;
		for (uint32_t j = 0; j < 16; ++j) {
			const int jx = (x & ~3) + (int)(j % 4), jy = (y & ~3) + (int)(j / 4);
			const uint32_t at = (uint32_t)(jy * TILE + jx);
			const int d = (jx - x) * (jx - x) + (jy - y) * (jy - y);
			if (used >> at & 1u && d < best) {
				best = d;
				source[k] = (uint8_t)at;
			}
		}
	}
}

typedef struct CompressJob {
	AeronFlightEmissiveLight* light;
	const float* const* values;
	const uint64_t* used;
	/* The BC6H entries' light divided by their scale: an RGB image 8 texels
	 * wide, one tile under the other, by slot. */
	float* rgb;
} CompressJob;

/* Encodes a BC4 entry's light into BC4 tile `slot`. Texel k takes the value
 * of texel source[k]. Each value is stored as its square root, which keeps
 * more precision in the dark. In a static lightmap
 * (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC), the entry is the sky visibility,
 * from 0 to 1. It is stored as it is, at scale 1: the renderer reads the
 * BC4 tiles as one texture, and its filter mixes the stored values. */
static void encode_bc4(const CompressJob* job, AeronFlightEmissiveEntry* entry, uint32_t slot, const float* v,
					   const uint8_t* source) {
	const bool linear = (job->light->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC) != 0;
	float most = 0.0f;
	for (uint32_t k = 0; k < TILE_TEXELS; ++k)
		most = fmaxf(most, v[k]);
	entry->scale = linear ? HALF_ONE : entry_scale(most);
	const float inverse = 1.0f / half_value(entry->scale);
	uint8_t* out = &job->light->bc4_tiles[(size_t)slot * AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES];
	for (uint32_t b = 0; b < 4; ++b) {
		const uint32_t bx = (b & 1) * 4, by = (b >> 1) * 4;
		uint8_t block[16];
		for (uint32_t y = 0; y < 4; ++y)
			for (uint32_t x = 0; x < 4; ++x) {
				const float value = fminf(fmaxf(v[source[(by + y) * TILE + bx + x]] * inverse, 0.0f), 1.0f);
				const float d = linear ? value : sqrtf(value);
				block[y * 4 + x] = (uint8_t)lrintf(d * 255.0f);
			}
		bc5_codec_encode_bc4_block(out + 8 * b, block);
	}
}

/* Writes a BC6H entry's light, divided by its scale, into tile `slot` of the
 * RGB image. Texel k takes the value of texel source[k]. In a static
 * lightmap (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC), the scale is 1, so that
 * the BC6H tiles hold the light itself: the renderer reads them as one
 * texture, and its filter mixes texels of neighbouring tiles. */
static void place_bc6h(const CompressJob* job, AeronFlightEmissiveEntry* entry, uint32_t slot, const float* v,
					   const uint8_t* source) {
	const bool unit = (job->light->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC) != 0;
	float most = 0.0f;
	for (uint32_t k = 0; k < 3 * TILE_TEXELS; ++k)
		most = fmaxf(most, v[k]);
	entry->scale = unit ? HALF_ONE : entry_scale(most);
	const float inverse = 1.0f / half_value(entry->scale);
	const float top = unit ? 65504.0f : 1.0f;
	float* out = &job->rgb[(size_t)slot * TILE_TEXELS * 3];
	for (uint32_t k = 0; k < TILE_TEXELS; ++k)
		for (uint32_t c = 0; c < 3; ++c)
			out[3 * k + c] = fminf(fmaxf(v[c * TILE_TEXELS + source[k]] * inverse, 0.0f), top);
}

static void compress_chunk(void* context, int index) {
	const CompressJob* job = context;
	AeronFlightEmissiveLight* light = job->light;
	const uint32_t first = (uint32_t)index * CHUNK;
	const uint32_t end = light->tile_count - first < CHUNK ? light->tile_count : first + CHUNK;
	for (uint32_t t = first; t < end; ++t) {
		const AeronFlightEmissiveTile* tile = &light->tiles[t];
		uint8_t source[TILE_TEXELS];
		block_sources(job->used ? job->used[t] : UINT64_MAX, source);
		for (uint32_t i = 0; i < tile->entry_count; ++i) {
			const uint32_t k = tile->entry_first + i;
			const uint32_t slot = Aeron_FlightEmissiveLightSlot(tile, i);
			if (i < tile->rgb_count)
				place_bc6h(job, &light->entries[k], slot, job->values[k], source);
			else
				encode_bc4(job, &light->entries[k], slot, job->values[k], source);
		}
	}
}

bool emissive_compress(AeronFlightEmissiveLight* light, const float* const* values, const uint64_t* used,
					   int jobs) {
	const size_t bc4_bytes = (size_t)light->bc4_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES;
	const size_t bc6h_bytes = (size_t)light->bc6h_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES;
	CompressJob job = { .light = light, .values = values, .used = used };
	light->bc4_tiles = malloc(bc4_bytes ? bc4_bytes : 1);
	light->bc6h_tiles = malloc(bc6h_bytes ? bc6h_bytes : 1);
	job.rgb = malloc(((size_t)light->bc6h_tile_count * TILE_TEXELS * 3 + 1) * sizeof *job.rgb);
	bool ok = light->bc4_tiles && light->bc6h_tiles && job.rgb;
	if (ok)
		envmap_parallel_for((int)((light->tile_count + CHUNK - 1) / CHUNK), jobs, compress_chunk, &job);
	/* The image's blocks come in rows of two, so each tile's four blocks are
	 * in a row: top left, top right, bottom left, bottom right. */
	if (ok && light->bc6h_tile_count) {
		bc6h_codec_init();
		ok = bc6h_codec_encode_image(light->bc6h_tiles, bc6h_bytes, job.rgb, TILE,
									 (int)(TILE * light->bc6h_tile_count), BC6H_QUALITY_MED) == bc6h_bytes;
	}
	free(job.rgb);
	return ok;
}
