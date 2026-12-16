/*
 * Reads the cooked emissive light of a flight model (`emissiveLightData` on
 * the model root) and checks it, on its own and against the model. The
 * format is in aeron/asset/flight_emissive_light.h.
 */

#include "aeron/asset/flight_emissive_light.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

static uint32_t read_u32(const uint8_t* p) {
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t read_u16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }

static float read_f32(const uint8_t* p) {
	const uint32_t bits = read_u32(p);
	float value;
	memcpy(&value, &bits, sizeof value);
	return value;
}

static bool finite_positive_or_zero(float value) { return isfinite(value) && value >= 0.0f; }

/* Adds `text` and a zero byte to an FNV-1a hash. */
static uint32_t fnv1a(uint32_t hash, const char* text) {
	for (const char* c = text ? text : ""; *c; ++c)
		hash = (hash ^ (uint8_t)*c) * 16777619u;
	return hash * 16777619u;
}

uint32_t Aeron_FlightEmissiveLightFrameKeysHash(const AeronGltfModel* render) {
	uint32_t hash = 2166136261u;
	if (!render)
		return hash;
	for (uint32_t b = 0; b < render->flipbook_count; ++b) {
		const AeronGltfFlipbook* flipbook = &render->flipbooks[b];
		for (uint32_t f = 0; f < flipbook->frame_count; ++f) {
			hash = fnv1a(hash, flipbook->library);
			hash = fnv1a(hash, render->flipbook_frames[flipbook->frame_first + f].key);
		}
	}
	return hash;
}

void Aeron_FlightEmissiveLightFree(AeronFlightEmissiveLight* light) {
	if (!light)
		return;
	free(light->emitters);
	free(light->points);
	free(light->anim_materials);
	free(light->table);
	free(light->frame_rows);
	free(light->corner_uvs);
	free(light->tiles);
	free(light->entries);
	free(light->bc4_tiles);
	free(light->bc6h_tiles);
	free(light->sky_visibility);
	free(light->level_corners);
	memset(light, 0, sizeof *light);
}

/* ---- Reading ---------------------------------------------------------------- */

typedef struct Reader {
	const uint8_t* bytes;
	size_t size;
	size_t at;
	const AeronGltfModel* render;
	uint32_t component_count;
	AeronFlightEmissiveLight* out;
	char* detail;
	size_t detail_size;
	/* For each material, its entry in anim_materials, or NONE. */
	uint32_t* material_anim;
	/* For each flipbook frame, the material that owns its flipbook. */
	uint32_t* frame_material;
	/* The block after its header, unpacked. */
	uint8_t* unpacked;
} Reader;

static AeronFlightEmissiveLightResult fail(Reader* r, AeronFlightEmissiveLightResult result,
										   const char* format, ...) {
	if (r->detail && r->detail_size) {
		va_list args;
		va_start(args, format);
		vsnprintf(r->detail, r->detail_size, format, args);
		va_end(args);
	}
	return result;
}

/* Returns the next `count` items of `item_size` bytes and moves past them,
 * or NULL when the blob ends before them. */
static const uint8_t* take(Reader* r, uint64_t count, size_t item_size) {
	const uint64_t bytes = count * item_size;
	if (count > (uint64_t)SIZE_MAX / item_size || bytes > r->size - r->at)
		return NULL;
	const uint8_t* p = r->bytes + r->at;
	r->at += (size_t)bytes;
	return p;
}

/* Allocates an array for `count` items; one item when count is 0, so that a
 * NULL result always means out of memory. */
static void* alloc_array(uint64_t count, size_t item_size) {
	return malloc((size_t)(count ? count : 1) * item_size);
}

#define TAKE(r, p, count, item_size, what)                                                                   \
	do {                                                                                                     \
		(p) = take((r), (count), (item_size));                                                               \
		if (!(p))                                                                                            \
			return fail((r), AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,                                          \
						"the block ends in the middle of its %s", (what));                                   \
	} while (0)

#define ALLOC(r, field, count)                                                                               \
	do {                                                                                                     \
		(field) = alloc_array((count), sizeof *(field));                                                     \
		if (!(field))                                                                                        \
			return fail((r), AERON_FLIGHT_EMISSIVE_LIGHT_OUT_OF_MEMORY, "out of memory");                    \
	} while (0)

static AeronFlightEmissiveLightResult read_parts(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p;
	TAKE(r, p, out->part_count, 4, "optional parts");
	for (uint32_t k = 0; k < out->part_count; ++k) {
		out->parts[k] = read_u32(p + 4 * (size_t)k);
		if (out->parts[k] >= r->component_count)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"optional part %u is component %u, which the model doesn't have", k, out->parts[k]);
		for (uint32_t j = 0; j < k; ++j)
			if (out->parts[j] == out->parts[k])
				return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
							"component %u is listed twice as an optional part", out->parts[k]);
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

/* Reads the emitters. check_emitters checks them later, because it needs
 * the points and the animated materials. */
static AeronFlightEmissiveLightResult read_emitters(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p;
	TAKE(r, p, out->emitter_count, 32, "emitters");
	ALLOC(r, out->emitters, out->emitter_count);
	for (uint32_t k = 0; k < out->emitter_count; ++k, p += 32) {
		AeronFlightEmissiveEmitter* e = &out->emitters[k];
		e->kind = p[0];
		e->channels = p[1];
		e->part = p[2];
		e->reserved = p[3];
		e->material = read_u32(p + 4);
		e->tag_groups = read_u32(p + 8);
		e->point_first = read_u32(p + 12);
		e->point_count = read_u32(p + 16);
		e->point_power = read_f32(p + 20);
		e->group = read_u32(p + 24);
		e->anim_material = read_u32(p + 28);
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult read_points(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p;
	TAKE(r, p, out->point_count, 16, "colour points");
	ALLOC(r, out->points, out->point_count);
	for (uint32_t k = 0; k < out->point_count; ++k, p += 16) {
		AeronFlightEmissivePoint* point = &out->points[k];
		point->u = read_f32(p);
		point->v = read_f32(p + 4);
		point->power = read_f32(p + 8);
		point->reserved = read_u32(p + 12);
		if (!isfinite(point->u) || !isfinite(point->v) || !finite_positive_or_zero(point->power))
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "colour point %u is not finite", k);
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult read_anim_materials(Reader* r, uint64_t* table_words) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p;
	TAKE(r, p, out->anim_material_count, 16, "animated materials");
	ALLOC(r, out->anim_materials, out->anim_material_count);
	uint64_t rows = 0;
	*table_words = 0;
	for (uint32_t k = 0; k < out->anim_material_count; ++k, p += 16) {
		AeronFlightEmissiveAnimMaterial* m = &out->anim_materials[k];
		m->material = read_u32(p);
		m->row_first = read_u32(p + 4);
		m->row_count = read_u32(p + 8);
		m->group_count = read_u32(p + 12);
		if (m->material >= r->render->material_count ||
			(k && m->material <= out->anim_materials[k - 1].material))
			return fail(
				r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
				"animated material %u is material %u, which the model doesn't have or which is out of order",
				k, m->material);
		if (!r->render->materials[m->material].flipbook_count)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"animated material %u: material %u has no flipbooks", k, m->material);
		if (m->row_first != rows)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"animated material %u's rows start at row %u, not where the previous material's end",
						k, m->row_first);
		if (m->row_count == 0 || m->group_count == 0 ||
			m->group_count > AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS)
			return fail(
				r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
				"animated material %u has %u rows and %u groups: it needs at least 1 row and 1 to %u groups",
				k, m->row_count, m->group_count, AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS);
		rows += m->row_count;
		*table_words += (uint64_t)m->row_count * (1u + 3u * m->group_count);
		r->material_anim[m->material] = k;
	}
	if (rows != out->table_row_count)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
					"the animated materials have %llu rows, but the header says %u", (unsigned long long)rows,
					out->table_row_count);
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult read_table(Reader* r, uint64_t table_words) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p;
	TAKE(r, p, table_words, 4, "frame tables");
	ALLOC(r, out->table, table_words);
	out->table_word_count = (uint32_t)table_words;
	for (uint64_t w = 0; w < table_words; ++w)
		out->table[w] = read_u32(p + 4 * (size_t)w);
	uint32_t at = 0;
	for (uint32_t k = 0; k < out->anim_material_count; ++k) {
		const AeronFlightEmissiveAnimMaterial* m = &out->anim_materials[k];
		for (uint32_t row = 0; row < m->row_count; ++row) {
			if (out->table[at] & ~AERON_FLIGHT_EMISSIVE_LIGHT_ROW_COLOUR_FRAME)
				return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
							"row %u of animated material %u has unknown flags", row, k);
			for (uint32_t v = 0; v < 3 * m->group_count; ++v)
				if (!finite_positive_or_zero(read_f32(p + 4 * ((size_t)at + 1 + v))))
					return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
								"row %u of animated material %u has a negative or infinite value", row, k);
			at += 1 + 3 * m->group_count;
		}
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult read_frame_rows(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p;
	TAKE(r, p, out->frame_count, 4, "frame rows");
	ALLOC(r, out->frame_rows, out->frame_count);
	for (uint32_t f = 0; f < out->frame_count; ++f) {
		const uint32_t row = out->frame_rows[f] = read_u32(p + 4 * (size_t)f);
		if (row == AERON_FLIGHT_EMISSIVE_LIGHT_NONE)
			continue;
		const uint32_t material = r->frame_material[f];
		const uint32_t anim = material == AERON_FLIGHT_EMISSIVE_LIGHT_NONE ? AERON_FLIGHT_EMISSIVE_LIGHT_NONE
																		   : r->material_anim[material];
		if (anim == AERON_FLIGHT_EMISSIVE_LIGHT_NONE || row >= out->anim_materials[anim].row_count)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"flipbook frame %u gives row %u, which its material's frame table doesn't have", f,
						row);
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult read_corner_uvs(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p;
	TAKE(r, p, out->corner_count, 4, "corner UVs");
	ALLOC(r, out->corner_uvs, out->corner_count);
	for (uint32_t c = 0; c < out->corner_count; ++c)
		out->corner_uvs[c] = read_u32(p + 4 * (size_t)c);
	for (uint32_t t = 0; t < out->corner_count / 3; ++t) {
		const uint32_t* uv = &out->corner_uvs[3 * t];
		uint32_t none = 0;
		for (int k = 0; k < 3; ++k) {
			if (uv[k] == AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV)
				++none;
			else if ((uv[k] & 0xFFFFu) > AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV ||
					 (uv[k] >> 16) > AERON_FLIGHT_EMISSIVE_LIGHT_MAX_UV)
				return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
							"corner %u of triangle %u has an invalid UV", k, t);
		}
		if (none != 0 && none != 3)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"triangle %u has a UV at only some of its corners", t);
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult read_tiles(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const uint32_t tiles_x = out->width / AERON_FLIGHT_EMISSIVE_LIGHT_TILE;
	const uint32_t tiles_y = out->height / AERON_FLIGHT_EMISSIVE_LIGHT_TILE;
	const uint8_t* p;
	TAKE(r, p, out->tile_count, 16, "tiles");
	ALLOC(r, out->tiles, out->tile_count);
	uint8_t* listed = calloc((size_t)tiles_x * tiles_y, 1);
	if (!listed)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_OUT_OF_MEMORY, "out of memory");
	uint64_t entries = 0, rgb_entries = 0;
	AeronFlightEmissiveLightResult result = AERON_FLIGHT_EMISSIVE_LIGHT_OK;
	for (uint32_t k = 0; k < out->tile_count && result == AERON_FLIGHT_EMISSIVE_LIGHT_OK; ++k, p += 16) {
		AeronFlightEmissiveTile* tile = &out->tiles[k];
		tile->x = read_u16(p);
		tile->y = read_u16(p + 2);
		tile->entry_first = read_u32(p + 4);
		tile->entry_count = read_u16(p + 8);
		tile->rgb_count = read_u16(p + 10);
		tile->bc6h_first = read_u32(p + 12);
		if (tile->x >= tiles_x || tile->y >= tiles_y)
			result = fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						  "tile %u at (%u, %u) is outside the lightmap", k, tile->x, tile->y);
		else if (listed[(size_t)tile->y * tiles_x + tile->x]++)
			result = fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "tile (%u, %u) is listed twice", tile->x,
						  tile->y);
		else if (tile->entry_first != entries)
			result = fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						  "tile %u's entries start at entry %u, not where the previous tile's end", k,
						  tile->entry_first);
		else if (tile->rgb_count > tile->entry_count || tile->bc6h_first != rgb_entries)
			result = fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						  "tile %u has %u RGB entries of %u, with their light from BC6H tile %u, which "
						  "doesn't follow the previous tile's",
						  k, tile->rgb_count, tile->entry_count, tile->bc6h_first);
		entries += tile->entry_count;
		rgb_entries += tile->rgb_count;
	}
	free(listed);
	if (result == AERON_FLIGHT_EMISSIVE_LIGHT_OK && entries != out->entry_count)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
					"the tiles have %llu entries, but the header says %u", (unsigned long long)entries,
					out->entry_count);
	return result;
}

/* An fp16 above 0 and finite. */
static bool positive_half(uint16_t bits) { return bits != 0 && bits < 0x7C00u; }

/* 1 as an fp16. */
#define HALF_ONE 0x3C00u

static AeronFlightEmissiveLightResult read_entries(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p;
	TAKE(r, p, out->entry_count, 4, "entries");
	ALLOC(r, out->entries, out->entry_count);
	for (uint32_t k = 0; k < out->entry_count; ++k) {
		out->entries[k].emitter = read_u16(p + 4 * (size_t)k);
		out->entries[k].scale = read_u16(p + 4 * (size_t)k + 2);
	}
	/* read_tiles checked the tiles' entry ranges and their BC6H tiles. */
	uint32_t bc4 = 0, bc6h = 0;
	for (uint32_t t = 0; t < out->tile_count; ++t) {
		const AeronFlightEmissiveTile* tile = &out->tiles[t];
		for (uint32_t i = 0; i < tile->entry_count; ++i) {
			const uint32_t k = tile->entry_first + i;
			const AeronFlightEmissiveEntry* entry = &out->entries[k];
			const bool rgb = i < tile->rgb_count;
			if (entry->emitter >= out->emitter_count ||
				(i != 0 && i != tile->rgb_count && entry->emitter <= out->entries[k - 1].emitter))
				return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
							"tile %u lists emitter %u, which doesn't exist or is out of order", t,
							entry->emitter);
			if ((out->emitters[entry->emitter].channels == 3) != rgb)
				return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
							"tile %u lists emitter %u with the %s entries", t, entry->emitter,
							rgb ? "RGB" : "one-channel");
			if (!positive_half(entry->scale))
				return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
							"entry %u's scale isn't a finite number above 0", k);
			++*(rgb ? &bc6h : &bc4);
		}
	}
	if (bc4 != out->bc4_tile_count || bc6h != out->bc6h_tile_count)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
					"the entries have %u BC4 and %u BC6H tiles, but the header says %u and %u", bc4, bc6h,
					out->bc4_tile_count, out->bc6h_tile_count);
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

/* Reads the entries' light. Any BC4 UNORM or BC6H UFLOAT block decodes to
 * finite values of at least 0, so the blocks aren't checked. */
static AeronFlightEmissiveLightResult read_data(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p;
	TAKE(r, p, out->bc4_tile_count, AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES, "BC4 tiles");
	ALLOC(r, out->bc4_tiles, (uint64_t)out->bc4_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES);
	memcpy(out->bc4_tiles, p, (size_t)out->bc4_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES);
	TAKE(r, p, out->bc6h_tile_count, AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES, "BC6H tiles");
	ALLOC(r, out->bc6h_tiles, (uint64_t)out->bc6h_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES);
	memcpy(out->bc6h_tiles, p, (size_t)out->bc6h_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES);
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult read_sky_visibility(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	if (!(out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_SKY_VISIBILITY))
		return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
	const uint8_t* p;
	TAKE(r, p, out->tile_count, AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS, "sky visibility");
	ALLOC(r, out->sky_visibility, (uint64_t)out->tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS);
	memcpy(out->sky_visibility, p, (size_t)out->tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS);
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

/* Reads the levels of detail and checks them: each corner is a corner of
 * level 0 of the same class, and a triangle has a UV at all its corners or
 * at none. */
static AeronFlightEmissiveLightResult read_levels(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const AeronGltfModel* render = r->render;
	const uint8_t* p;
	TAKE(r, p, out->level_count, 32, "levels");
	uint64_t corners = 0;
	for (uint32_t l = 0; l < out->level_count; ++l, p += 32) {
		AeronFlightEmissiveLightLevel* level = &out->levels[l];
		level->error = read_f32(p);
		level->corner_first = (uint32_t)corners;
		level->corner_count = read_u32(p + 4);
		uint64_t ranges = 0;
		for (int k = 0; k < 6; ++k) {
			level->ranges[k] = read_u32(p + 8 + 4 * (size_t)k);
			if (k % 2 == 0)
				ranges += level->ranges[k];
		}
		if (!finite_positive_or_zero(level->error) || level->corner_count == 0 || level->corner_count % 3 ||
			ranges != level->corner_count || level->ranges[1] > level->ranges[0] ||
			level->ranges[3] > level->ranges[2] || level->ranges[5] > level->ranges[4] ||
			level->ranges[0] % 3 || level->ranges[2] % 3)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "level %u has an invalid error or ranges",
						l + 1);
		corners += level->corner_count;
	}
	if (corners > UINT32_MAX)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "the levels have too many corners");
	TAKE(r, p, corners, 4, "level corners");
	ALLOC(r, out->level_corners, corners);
	out->level_corner_count = (uint32_t)corners;
	for (uint64_t c = 0; c < corners; ++c)
		out->level_corners[c] = read_u32(p + 4 * (size_t)c);
	/* These are level 0's classes: opaque, mask and blend. */
	const uint32_t class_first[3] = { 0, render->mask_index_offset, render->blend_index_offset };
	const uint32_t class_count[3] = { render->opaque_index_count, render->mask_index_count,
									  render->blend_index_count };
	for (uint32_t l = 0; l < out->level_count; ++l) {
		const AeronFlightEmissiveLightLevel* level = &out->levels[l];
		const uint32_t* corner = &out->level_corners[level->corner_first];
		uint32_t at = 0;
		for (int c = 0; c < 3; ++c) {
			for (const uint32_t end = at + level->ranges[2 * c]; at < end; at += 3) {
				uint32_t none = 0;
				for (int k = 0; k < 3; ++k) {
					const uint32_t source = corner[at + (uint32_t)k];
					if (source >= out->corner_count || source < class_first[c] ||
						source - class_first[c] >= class_count[c])
						return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
									"level %u has a corner that isn't a corner of level 0 of the same class",
									l + 1);
					none += out->corner_uvs[source] == AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV;
				}
				if (none != 0 && none != 3)
					return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
								"level %u has a triangle with a UV at only some of its corners", l + 1);
			}
		}
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult check_emitters(Reader* r) {
	const AeronFlightEmissiveLight* out = r->out;
	const AeronGltfModel* render = r->render;
	const uint32_t tags = render->tag_groups.count;
	for (uint32_t k = 0; k < out->emitter_count; ++k) {
		const AeronFlightEmissiveEmitter* e = &out->emitters[k];
		const bool lamp_group = e->kind == AERON_FLIGHT_EMISSIVE_LAMP_GROUP;
		if (e->kind > AERON_FLIGHT_EMISSIVE_SCREEN || (e->channels != 1 && e->channels != 3))
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"emitter %u has kind %u and %u channels: kinds are 0 to 2, and channels 1 or 3", k,
						e->kind, e->channels);
		if (e->part != AERON_FLIGHT_EMISSIVE_LIGHT_NO_PART && e->part >= out->part_count)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"emitter %u is on optional part %u, which doesn't exist", k, e->part);
		if (e->kind == AERON_FLIGHT_EMISSIVE_STATIC && e->material != AERON_FLIGHT_EMISSIVE_LIGHT_NONE)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "static emitter %u has a material", k);
		if (e->kind != AERON_FLIGHT_EMISSIVE_STATIC && e->material >= render->material_count)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"emitter %u has material %u, which the model doesn't have", k, e->material);
		if (e->kind == AERON_FLIGHT_EMISSIVE_SCREEN && !render->materials[e->material].screen_count)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"screen emitter %u is on material %u, which isn't a screen", k, e->material);
		if (tags < 32 && (e->tag_groups >> tags))
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"emitter %u names tag groups the model doesn't have", k);
		if ((e->kind != AERON_FLIGHT_EMISSIVE_SCREEN && e->point_count) ||
			e->point_first > out->point_count || e->point_count > out->point_count - e->point_first ||
			!finite_positive_or_zero(e->point_power))
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "emitter %u has invalid colour points", k);
		if (lamp_group) {
			const uint32_t anim = e->anim_material;
			if (anim >= out->anim_material_count || out->anim_materials[anim].material != e->material ||
				e->group >= out->anim_materials[anim].group_count)
				return fail(
					r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
					"lamp group emitter %u: animated material %u doesn't exist, has another material, or "
					"has no group %u",
					k, anim, e->group);
		} else if (e->group != AERON_FLIGHT_EMISSIVE_LIGHT_NONE ||
				   e->anim_material != AERON_FLIGHT_EMISSIVE_LIGHT_NONE)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"emitter %u isn't a lamp group but names a group or an animated material", k);
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult read_header(Reader* r) {
	AeronFlightEmissiveLight* out = r->out;
	const uint8_t* p = r->bytes;
	if (r->size < AERON_FLIGHT_EMISSIVE_LIGHT_HEADER_SIZE ||
		memcmp(p, AERON_FLIGHT_EMISSIVE_LIGHT_MAGIC, 4) != 0 ||
		read_u32(p + 4) != AERON_FLIGHT_EMISSIVE_LIGHT_VERSION)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "not version %u emissive light data",
					AERON_FLIGHT_EMISSIVE_LIGHT_VERSION);
	out->width = read_u32(p + 8);
	out->height = read_u32(p + 12);
	out->texel_size = read_f32(p + 16);
	out->tile_count = read_u32(p + 20);
	out->emitter_count = read_u32(p + 24);
	out->point_count = read_u32(p + 28);
	out->entry_count = read_u32(p + 32);
	out->bc4_tile_count = read_u32(p + 36);
	out->anim_material_count = read_u32(p + 40);
	out->table_row_count = read_u32(p + 44);
	out->frame_count = read_u32(p + 48);
	out->frame_keys_hash = read_u32(p + 52);
	out->corner_count = read_u32(p + 56);
	out->part_count = read_u32(p + 60);
	out->flags = read_u32(p + 64);
	out->decode_width = read_u32(p + 68);
	out->bc6h_tile_count = read_u32(p + 72);
	out->level_count = read_u32(p + 76);
	r->at = AERON_FLIGHT_EMISSIVE_LIGHT_HEADER_SIZE;

	/* The model's flipbooks changed since the bake. */
	if (out->frame_count != r->render->flipbook_frame_count ||
		out->frame_keys_hash != Aeron_FlightEmissiveLightFrameKeysHash(r->render))
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_STALE, "baked for other flipbook frames");

	const uint32_t tile = AERON_FLIGHT_EMISSIVE_LIGHT_TILE, max_size = AERON_FLIGHT_EMISSIVE_LIGHT_MAX_SIZE;
	if (out->width == 0 || out->height == 0 || out->width > max_size || out->height > max_size ||
		out->width % tile || out->height % tile)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
					"the lightmap is %ux%u: its sides must be multiples of %u, at most %u", out->width,
					out->height, tile, max_size);
	if (!isfinite(out->texel_size) || !(out->texel_size > 0.0f))
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "the texel size isn't a positive number");
	if (out->tile_count > (out->width / tile) * (out->height / tile))
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "%u tiles is more than a %ux%u lightmap holds",
					out->tile_count, out->width, out->height);
	if (out->emitter_count > AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "%u emitters: the most allowed is %u",
					out->emitter_count, AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS);
	if (out->part_count > AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "%u optional parts: the most allowed is %u",
					out->part_count, AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS);
	const uint32_t known = AERON_FLIGHT_EMISSIVE_LIGHT_SKY_VISIBILITY | AERON_FLIGHT_EMISSIVE_LIGHT_STATIC |
						   AERON_FLIGHT_EMISSIVE_LIGHT_WITH_PROBES | AERON_FLIGHT_EMISSIVE_LIGHT_STATIC_SKY |
						   AERON_FLIGHT_EMISSIVE_LIGHT_LEVELS;
	if (out->flags & ~known)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "unknown flags 0x%x", out->flags);
	if ((out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_WITH_PROBES) &&
		!(out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC))
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "the WITH_PROBES flag needs the STATIC flag");
	if ((out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC_SKY) &&
		!(out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC))
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "the STATIC_SKY flag needs the STATIC flag");
	const bool levels = (out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_LEVELS) != 0;
	if (levels && !(out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC))
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "the LEVELS flag needs the STATIC flag");
	if (levels ? out->level_count == 0 || out->level_count > AERON_GLTF_MAX_LODS : out->level_count != 0)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
					"%u levels: a block has 1 to %u with the LEVELS flag, and none without it",
					out->level_count, AERON_GLTF_MAX_LODS);
	if (out->corner_count != r->render->index_count || out->corner_count % 3)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "%u corner UVs for a model of %u indices",
					out->corner_count, r->render->index_count);
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

/* Unpacks the rest of the block, after the header, which zstd packed as one
 * frame. The next reads come from the unpacked bytes. */
static AeronFlightEmissiveLightResult unpack(Reader* r) {
	const uint8_t* packed = r->bytes + r->at;
	const size_t packed_size = r->size - r->at;
	const unsigned long long size = ZSTD_getFrameContentSize(packed, packed_size);
	if (size == ZSTD_CONTENTSIZE_ERROR || size == ZSTD_CONTENTSIZE_UNKNOWN || size >= UINT32_MAX)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
					"the header isn't followed by a zstd frame of known size");
	const size_t frame = ZSTD_findFrameCompressedSize(packed, packed_size);
	if (ZSTD_isError(frame) || frame != packed_size)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "the block doesn't end with its zstd frame");
	ALLOC(r, r->unpacked, size);
	const size_t got = ZSTD_decompress(r->unpacked, (size_t)size, packed, packed_size);
	if (ZSTD_isError(got) || got != size)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "the block doesn't unpack (%s)",
					ZSTD_isError(got) ? ZSTD_getErrorName(got) : "wrong size");
	r->bytes = r->unpacked;
	r->size = (size_t)size;
	r->at = 0;
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

/* Finds the material of each flipbook frame, and sets each material's
 * animated material to NONE until read_anim_materials fills it. */
static AeronFlightEmissiveLightResult map_model(Reader* r) {
	const AeronGltfModel* render = r->render;
	r->material_anim = alloc_array(render->material_count, sizeof *r->material_anim);
	r->frame_material = alloc_array(render->flipbook_frame_count, sizeof *r->frame_material);
	if (!r->material_anim || !r->frame_material)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_OUT_OF_MEMORY, "out of memory");
	for (uint32_t m = 0; m < render->material_count; ++m)
		r->material_anim[m] = AERON_FLIGHT_EMISSIVE_LIGHT_NONE;
	for (uint32_t f = 0; f < render->flipbook_frame_count; ++f)
		r->frame_material[f] = AERON_FLIGHT_EMISSIVE_LIGHT_NONE;
	for (uint32_t m = 0; m < render->material_count; ++m) {
		const AeronGltfMaterial* material = &render->materials[m];
		for (uint32_t b = material->flipbook_first;
			 b < material->flipbook_first + material->flipbook_count && b < render->flipbook_count; ++b) {
			const AeronGltfFlipbook* flipbook = &render->flipbooks[b];
			for (uint32_t f = flipbook->frame_first;
				 f < flipbook->frame_first + flipbook->frame_count && f < render->flipbook_frame_count; ++f)
				r->frame_material[f] = m;
		}
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

/* A static lightmap (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC) has one static RGB
 * emitter, one entry per tile at scale 1 and no sky visibility array, so
 * that its BC6H tiles are its light. With STATIC_SKY, a second static
 * emitter holds the sky visibility. It has either three channels, with no
 * BC4 tiles (the older layout), or one channel, with one BC4 tile per tile
 * (the newer layout). */
static AeronFlightEmissiveLightResult check_static(Reader* r) {
	const AeronFlightEmissiveLight* out = r->out;
	if (!(out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC))
		return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
	/* The light has one emitter and one entry per tile. With STATIC_SKY, the
	 * sky visibility has a second of each. */
	const uint32_t count = out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC_SKY ? 2u : 1u;
	bool emitters = out->emitter_count == count;
	for (uint32_t k = 0; emitters && k < count; ++k)
		emitters = out->emitters[k].kind == AERON_FLIGHT_EMISSIVE_STATIC;
	emitters = emitters && out->emitters[0].channels == 3;
	/* The sky visibility's tiles: BC6H in the older layout, BC4 in the newer. */
	const bool bc4_sky = count == 2 && emitters && out->emitters[1].channels == 1;
	if (!emitters || out->bc4_tile_count != (bc4_sky ? out->tile_count : 0u) ||
		(out->flags & AERON_FLIGHT_EMISSIVE_LIGHT_SKY_VISIBILITY))
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
					"a static lightmap must have %s, and no sky visibility array",
					count == 2 ? "a static RGB emitter for its light, and a static emitter for its sky "
								 "visibility with either 3 channels and no BC4 tiles, or 1 channel and one "
								 "BC4 tile per tile"
							   : "one static RGB emitter and no BC4 tiles");
	for (uint32_t t = 0; t < out->tile_count; ++t) {
		const AeronFlightEmissiveTile* tile = &out->tiles[t];
		bool entries = tile->entry_count == count;
		for (uint32_t i = 0; entries && i < count; ++i)
			entries = out->entries[tile->entry_first + i].scale == HALF_ONE;
		if (!entries)
			return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED,
						"tile %u of a static lightmap must have %s, at scale 1", t,
						count == 2 ? "two entries" : "one entry");
	}
	return AERON_FLIGHT_EMISSIVE_LIGHT_OK;
}

static AeronFlightEmissiveLightResult read_all(Reader* r) {
	const AeronFlightEmissiveLightResult ok = AERON_FLIGHT_EMISSIVE_LIGHT_OK;
	AeronFlightEmissiveLightResult result;
	uint64_t table_words = 0;
	if ((result = read_header(r)) != ok || (result = unpack(r)) != ok || (result = map_model(r)) != ok ||
		(result = read_parts(r)) != ok || (result = read_emitters(r)) != ok ||
		(result = read_points(r)) != ok || (result = read_anim_materials(r, &table_words)) != ok ||
		(result = read_table(r, table_words)) != ok || (result = read_frame_rows(r)) != ok ||
		(result = read_corner_uvs(r)) != ok || (result = read_tiles(r)) != ok ||
		(result = check_emitters(r)) != ok || (result = read_entries(r)) != ok ||
		(result = read_data(r)) != ok || (result = read_sky_visibility(r)) != ok ||
		(result = read_levels(r)) != ok || (result = check_static(r)) != ok)
		return result;
	if (r->at != r->size)
		return fail(r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "%zu extra bytes at the end of the block",
					r->size - r->at);
	return ok;
}

AeronFlightEmissiveLightResult Aeron_FlightEmissiveLightRead(const void* bytes, size_t size,
															 const AeronGltfModel* render,
															 uint32_t component_count,
															 AeronFlightEmissiveLight* out, char* detail,
															 size_t detail_size) {
	if (!out)
		return AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED;
	memset(out, 0, sizeof *out);
	Reader r = {
		.bytes = bytes,
		.size = bytes ? size : 0,
		.render = render,
		.component_count = component_count,
		.out = out,
		.detail = detail,
		.detail_size = detail_size,
	};
	if (detail && detail_size)
		detail[0] = '\0';
	if (!render)
		return fail(&r, AERON_FLIGHT_EMISSIVE_LIGHT_MALFORMED, "no model");
	const AeronFlightEmissiveLightResult result = read_all(&r);
	free(r.material_anim);
	free(r.frame_material);
	free(r.unpacked);
	if (result != AERON_FLIGHT_EMISSIVE_LIGHT_OK)
		Aeron_FlightEmissiveLightFree(out);
	return result;
}
