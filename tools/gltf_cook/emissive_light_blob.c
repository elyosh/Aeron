#include "emissive_light_blob.h"

#include <stdlib.h>
#include <string.h>
#include <zstd.h>

/* The block is packed at the highest zstd level. It is packed once and
 * then downloaded by many machines in a light pack (light_pack.h), so its
 * size counts more than the packing time: on the X-wing's cockpit, level
 * 22 gives 30.9 MiB in 14 s, and level 9 gives 33.8 MiB in 0.6 s.
 * Unpacking is as fast at any level. */
#define PACK_LEVEL 22

typedef struct Writer {
	uint8_t* p;
} Writer;

static void put_u8(Writer* w, uint8_t value) { *w->p++ = value; }

static void put_u16(Writer* w, uint16_t value) {
	w->p[0] = (uint8_t)value;
	w->p[1] = (uint8_t)(value >> 8);
	w->p += 2;
}

static void put_u32(Writer* w, uint32_t value) {
	w->p[0] = (uint8_t)value;
	w->p[1] = (uint8_t)(value >> 8);
	w->p[2] = (uint8_t)(value >> 16);
	w->p[3] = (uint8_t)(value >> 24);
	w->p += 4;
}

static void put_f32(Writer* w, float value) {
	uint32_t bits;
	memcpy(&bits, &value, sizeof bits);
	put_u32(w, bits);
}

static uint64_t block_size(const AeronFlightEmissiveLight* l) {
	uint64_t size = AERON_FLIGHT_EMISSIVE_LIGHT_HEADER_SIZE;
	size += 4ull * l->part_count + 32ull * l->emitter_count + 16ull * l->point_count;
	size += 16ull * l->anim_material_count + 4ull * l->table_word_count + 4ull * l->frame_count;
	size += 4ull * l->corner_count + 16ull * l->tile_count + 4ull * l->entry_count;
	size += Aeron_FlightEmissiveLightDataBytes(l);
	if (l->flags & AERON_FLIGHT_EMISSIVE_LIGHT_SKY_VISIBILITY)
		size += (uint64_t)AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS * l->tile_count;
	size += 32ull * l->level_count + 4ull * l->level_corner_count;
	return size;
}

bool aeron_emissive_light_write(const AeronFlightEmissiveLight* l, uint8_t** out, size_t* out_size) {
	*out = NULL;
	*out_size = 0;
	const uint64_t size = block_size(l);
	if (l->part_count > AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS || l->level_count > AERON_GLTF_MAX_LODS ||
		size >= UINT32_MAX)
		return false;
	uint8_t* bytes = malloc((size_t)size);
	if (!bytes)
		return false;
	Writer w = { bytes };

	memcpy(w.p, AERON_FLIGHT_EMISSIVE_LIGHT_MAGIC, 4);
	w.p += 4;
	put_u32(&w, AERON_FLIGHT_EMISSIVE_LIGHT_VERSION);
	put_u32(&w, l->width);
	put_u32(&w, l->height);
	put_f32(&w, l->texel_size);
	put_u32(&w, l->tile_count);
	put_u32(&w, l->emitter_count);
	put_u32(&w, l->point_count);
	put_u32(&w, l->entry_count);
	put_u32(&w, l->bc4_tile_count);
	put_u32(&w, l->anim_material_count);
	put_u32(&w, l->table_row_count);
	put_u32(&w, l->frame_count);
	put_u32(&w, l->frame_keys_hash);
	put_u32(&w, l->corner_count);
	put_u32(&w, l->part_count);
	put_u32(&w, l->flags);
	put_u32(&w, l->decode_width);
	put_u32(&w, l->bc6h_tile_count);
	put_u32(&w, l->level_count);

	for (uint32_t k = 0; k < l->part_count; ++k)
		put_u32(&w, l->parts[k]);
	for (uint32_t k = 0; k < l->emitter_count; ++k) {
		const AeronFlightEmissiveEmitter* e = &l->emitters[k];
		put_u8(&w, e->kind);
		put_u8(&w, e->channels);
		put_u8(&w, e->part);
		put_u8(&w, 0);
		put_u32(&w, e->material);
		put_u32(&w, e->tag_groups);
		put_u32(&w, e->point_first);
		put_u32(&w, e->point_count);
		put_f32(&w, e->point_power);
		put_u32(&w, e->group);
		put_u32(&w, e->anim_material);
	}
	for (uint32_t k = 0; k < l->point_count; ++k) {
		put_f32(&w, l->points[k].u);
		put_f32(&w, l->points[k].v);
		put_f32(&w, l->points[k].power);
		put_u32(&w, 0);
	}
	for (uint32_t k = 0; k < l->anim_material_count; ++k) {
		const AeronFlightEmissiveAnimMaterial* m = &l->anim_materials[k];
		put_u32(&w, m->material);
		put_u32(&w, m->row_first);
		put_u32(&w, m->row_count);
		put_u32(&w, m->group_count);
	}
	for (uint32_t k = 0; k < l->table_word_count; ++k)
		put_u32(&w, l->table[k]);
	for (uint32_t k = 0; k < l->frame_count; ++k)
		put_u32(&w, l->frame_rows[k]);
	for (uint32_t k = 0; k < l->corner_count; ++k)
		put_u32(&w, l->corner_uvs[k]);
	for (uint32_t k = 0; k < l->tile_count; ++k) {
		put_u16(&w, l->tiles[k].x);
		put_u16(&w, l->tiles[k].y);
		put_u32(&w, l->tiles[k].entry_first);
		put_u16(&w, l->tiles[k].entry_count);
		put_u16(&w, l->tiles[k].rgb_count);
		put_u32(&w, l->tiles[k].bc6h_first);
	}
	for (uint32_t k = 0; k < l->entry_count; ++k) {
		put_u16(&w, l->entries[k].emitter);
		put_u16(&w, l->entries[k].scale);
	}
	const size_t bc4 = (size_t)l->bc4_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES;
	const size_t bc6h = (size_t)l->bc6h_tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES;
	if (bc4)
		memcpy(w.p, l->bc4_tiles, bc4);
	w.p += bc4;
	if (bc6h)
		memcpy(w.p, l->bc6h_tiles, bc6h);
	w.p += bc6h;
	if (l->flags & AERON_FLIGHT_EMISSIVE_LIGHT_SKY_VISIBILITY) {
		const size_t visibility = (size_t)AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS * l->tile_count;
		if (visibility)
			memcpy(w.p, l->sky_visibility, visibility);
		w.p += visibility;
	}
	for (uint32_t k = 0; k < l->level_count; ++k) {
		put_f32(&w, l->levels[k].error);
		put_u32(&w, l->levels[k].corner_count);
		for (int c = 0; c < 6; ++c)
			put_u32(&w, l->levels[k].ranges[c]);
	}
	for (uint32_t k = 0; k < l->level_corner_count; ++k)
		put_u32(&w, l->level_corners[k]);

	/* zstd packs everything after the header. */
	const size_t header = AERON_FLIGHT_EMISSIVE_LIGHT_HEADER_SIZE;
	const size_t bound = header + ZSTD_compressBound((size_t)size - header);
	uint8_t* packed = malloc(bound);
	const size_t body = packed ? ZSTD_compress(packed + header, bound - header, bytes + header,
											   (size_t)size - header, PACK_LEVEL)
							   : 0;
	if (!packed || ZSTD_isError(body)) {
		free(packed);
		free(bytes);
		return false;
	}
	memcpy(packed, bytes, header);
	free(bytes);
	*out = packed;
	*out_size = header + body;
	return true;
}
