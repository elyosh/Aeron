#ifndef AERON_GLTF_COOK_LIGHT_PACK_H
#define AERON_GLTF_COOK_LIGHT_PACK_H

/*
 * A light pack holds what one light bake added to one model. Another
 * machine that has the same model can then add that light without baking
 * it. A pack is found by the key of its bake (emissive_light.h,
 * interior_light.h), and its file is named <key as 32 hex digits>.aelp.
 *
 * The file is little-endian, with 4-byte alignment:
 *
 *   header (48 bytes):
 *     char magic[4] = "AELP", u32 version = 1,
 *     u32 flags           bit 0: the bake found no light, so there are no parts
 *     u32 part_count
 *     u64 key[2]          low half, then high half
 *     u64 checksum[2]     XXH3-128 of everything after the header, low then high
 *   part[part_count]: u32 id, u32 reserved, u64 size
 *   the parts' bytes, in the table's order, each padded to 4 bytes
 *
 * A pack's bytes never change once it is published, because a machine that
 * has a copy doesn't download it again.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LIGHT_PACK_EXTENSION ".aelp"
#define LIGHT_PACK_MAGIC "AELP"
#define LIGHT_PACK_VERSION 1u
#define LIGHT_PACK_HEADER_SIZE 48u
#define LIGHT_PACK_MAX_PARTS 8u

/* This flag says that the bake ended with nothing to write, such as for a
 * model where no surface gets light. The pack records it so that other
 * machines skip the bake. */
#define LIGHT_PACK_NO_LIGHT 1u

/* The parts' ids are in published files, so they never change. */
typedef enum LightPackPartId {
	/* This part is the emissive light block, as it is in the model. */
	LIGHT_PACK_LIGHT_BLOCK = 1,
	/* These three parts are the interior light bake's probes: the text of
	 * bake.json, probes.ktx2 and grid.ktx2. */
	LIGHT_PACK_PROBES_JSON = 2,
	LIGHT_PACK_PROBES_KTX2 = 3,
	LIGHT_PACK_GRID_KTX2 = 4,
	/* This part is the interior light bake's reflection plane. A pack has
	 * none when the bake set none. */
	LIGHT_PACK_REFLECTION_PLANE = 5,
	/* This part is the ship light bake's emissive light block. It has its
	 * own id so that a pack of one bake is never attached as another's. */
	LIGHT_PACK_SHIP_LIGHT_BLOCK = 6,
	/* This part lists the model's parts that were hidden for the bake, as
	 * u32[8]: bit c % 32 of word c / 32 is component c. A pack only has it
	 * when they aren't the ones that the model's own `Default` profile
	 * hides (ship_light.h). */
	LIGHT_PACK_HIDDEN_PARTS = 7,
	/* This part lists the variants that share the ship light, as u32[8] in
	 * the same way. A pack only has it when the light is for variants. */
	LIGHT_PACK_VARIANTS = 8,
} LightPackPartId;

typedef struct LightPackPart {
	uint32_t id;
	const uint8_t* bytes;
	size_t size;
} LightPackPart;

/* light_pack_read fills this after it checked the pack. The parts point
 * into the bytes that it read. */
typedef struct LightPack {
	uint64_t key[2];
	uint32_t flags;
	uint32_t part_count;
	LightPackPart parts[LIGHT_PACK_MAX_PARTS];
} LightPack;

/* Writes a pack. Returns false when out of memory, or when the parts can't
 * make a valid pack: too many of them, two with the same id, or parts with
 * LIGHT_PACK_NO_LIGHT. The caller frees *out. */
bool light_pack_write(const uint64_t key[2], uint32_t flags, const LightPackPart* parts, uint32_t part_count,
					  uint8_t** out, size_t* out_size);

/* Reads a pack and checks all of it: the magic, the version, the flags, the
 * checksum, and that the parts fill the file exactly. When `key` isn't
 * NULL, the pack must also have that key. Returns false with the reason in
 * `error` when a check fails. */
bool light_pack_read(const uint8_t* bytes, size_t size, const uint64_t* key, LightPack* pack, char* error,
					 size_t error_size);

/* Returns the pack's part with this id, or NULL. */
const LightPackPart* light_pack_find(const LightPack* pack, uint32_t id);

#endif
