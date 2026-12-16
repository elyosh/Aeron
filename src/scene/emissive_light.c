#include "aeron/scene/emissive_light.h"

#include "internal.h"

#include "aeron/log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NO_VERTEX UINT32_MAX
/* The textures of the entries' light are arrays of layers of
 * LIGHT_LAYER_TILES x LIGHT_LAYER_TILES tiles. Tile `slot` is in layer
 * slot / LIGHT_LAYER_TILES^2, in row order within the layer. The side is a
 * power of two, so that the lightmap pass finds a tile with shifts: it gets
 * LIGHT_LAYER_SHIFT in its uniforms. */
#define LIGHT_LAYER_SHIFT 7u
#define LIGHT_LAYER_TILES (1u << LIGHT_LAYER_SHIFT)

static uint32_t float_bits(float f) {
	uint32_t u;
	memcpy(&u, &f, sizeof u);
	return u;
}

/* Returns the half float of unorm8 value v. */
static uint16_t unorm8_half(uint8_t v) {
	if (!v)
		return 0;
	const uint32_t bits = float_bits((float)v / 255.0f);
	const uint32_t mantissa = bits & 0x7FFFFFu;
	/* Rounds to nearest. A carry out of the mantissa raises the exponent. */
	return (uint16_t)(((((bits >> 23) & 0xFFu) - 112u) << 10 | mantissa >> 13) + ((mantissa >> 12) & 1u));
}

/* Writes the sky visibility of the block's texels into the alpha of the
 * lightmap's RGBA16F texels, 1 without it. */
static void fill_sky(const AeronFlightEmissiveLight* light, uint16_t* texels) {
	const uint32_t side = AERON_FLIGHT_EMISSIVE_LIGHT_TILE;
	for (uint32_t t = 0; t < light->tile_count; ++t)
		for (uint32_t k = 0; k < AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS; ++k) {
			const uint32_t x = light->tiles[t].x * side + k % side, y = light->tiles[t].y * side + k / side;
			const uint8_t v = light->sky_visibility
								  ? light->sky_visibility[t * AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS + k]
								  : 255u;
			texels[((size_t)y * light->width + x) * 4u + 3u] = unorm8_half(v);
		}
}

/* Creates one of the set's buffers, named after the mesh. A buffer can't
 * have size 0, so an empty one gets 16 bytes. */
static AeronBuffer* create_buffer(const char* name, const char* what, uint64_t size, uint32_t usage) {
	char label[512];
	snprintf(label, sizeof label, "%s.emissive_light.%s", name, what);
	return Aeron_CreateBuffer(&(AeronBufferDesc) {
		.usage = usage,
		.size = size ? (uint32_t)size : 16u,
		.debug_name = label,
	});
}

/* Emitter records for the colour pass
 * (scene_emissive_light_colours.comp.hlsl): two uint4 per emitter, then the
 * colour points.
 *   a.x kind | channels << 8 | part << 16, a.y material, a.z tag groups,
 *   a.w screen: index of its first colour point in this buffer;
 *       lamp group: first word of its material's frame table;
 *   b.x screen: number of points; lamp group: words per table row;
 *   b.y screen: asuint(1 / point_power); lamp group: offset of the group's
 *       colour in a row;
 *   b.z lamp group: number of rows in the table.
 * A point is asuint(u, v, power, 0). */
static uint32_t (*build_emitter_records(const AeronFlightEmissiveLight* light))[4] {
	const size_t count = 2u * (size_t)light->emitter_count + light->point_count;
	uint32_t (*records)[4] = (uint32_t (*)[4])calloc(count ? count : 1u, sizeof *records);
	uint32_t* table_first = (uint32_t*)malloc((light->anim_material_count + 1u) * sizeof *table_first);
	if (!records || !table_first) {
		free(records);
		free(table_first);
		return NULL;
	}
	uint32_t word = 0;
	for (uint32_t k = 0; k < light->anim_material_count; ++k) {
		table_first[k] = word;
		word += light->anim_materials[k].row_count * (1u + 3u * light->anim_materials[k].group_count);
	}
	for (uint32_t e = 0; e < light->emitter_count; ++e) {
		const AeronFlightEmissiveEmitter* emitter = &light->emitters[e];
		uint32_t* a = records[2u * e];
		uint32_t* b = records[2u * e + 1u];
		a[0] = emitter->kind | (uint32_t)emitter->channels << 8 | (uint32_t)emitter->part << 16;
		a[1] = emitter->material;
		a[2] = emitter->tag_groups;
		if (emitter->kind == AERON_FLIGHT_EMISSIVE_SCREEN) {
			a[3] = 2u * light->emitter_count + emitter->point_first;
			b[0] = emitter->point_count;
			b[1] = float_bits(emitter->point_power > 0.0f ? 1.0f / emitter->point_power : 0.0f);
		} else if (emitter->kind == AERON_FLIGHT_EMISSIVE_LAMP_GROUP) {
			const AeronFlightEmissiveAnimMaterial* anim = &light->anim_materials[emitter->anim_material];
			a[3] = table_first[emitter->anim_material];
			b[0] = 1u + 3u * anim->group_count;
			b[1] = 1u + 3u * emitter->group;
			b[2] = anim->row_count;
		}
	}
	for (uint32_t p = 0; p < light->point_count; ++p) {
		uint32_t* record = records[2u * light->emitter_count + p];
		record[0] = float_bits(light->points[p].u);
		record[1] = float_bits(light->points[p].v);
		record[2] = float_bits(light->points[p].power);
	}
	free(table_first);
	return records;
}

/* For each tile, `words` u32 with a bit for each emitter that reaches it.
 * The lightmap pass updates a tile when one of these emitters changes
 * colour. */
static uint32_t* build_tile_emitters(const AeronFlightEmissiveLight* light, uint32_t words) {
	uint32_t* masks = calloc((size_t)(light->tile_count ? light->tile_count : 1u) * words, sizeof *masks);
	for (uint32_t t = 0; masks && t < light->tile_count; ++t) {
		const AeronFlightEmissiveTile* tile = &light->tiles[t];
		uint32_t* mask = &masks[(size_t)t * words];
		for (uint32_t k = tile->entry_first; k < tile->entry_first + tile->entry_count; ++k)
			mask[light->entries[k].emitter >> 5] |= 1u << (light->entries[k].emitter & 31u);
	}
	return masks;
}

/* The lightmap pass reads the block's tiles and entries as they are: a
 * uint4 per tile and a uint per entry. */
typedef char EmissiveLightTileSizeCheck[sizeof(AeronFlightEmissiveTile) == 16 ? 1 : -1];
typedef char EmissiveLightEntrySizeCheck[sizeof(AeronFlightEmissiveEntry) == 4 ? 1 : -1];

/* The description of a texture array that holds `count` tiles of light. */
static AeronTextureDesc light_texture_desc(AeronTextureFormat format, uint32_t count, const char* label) {
	const uint32_t per_layer = LIGHT_LAYER_TILES * LIGHT_LAYER_TILES;
	return (AeronTextureDesc) {
		.width = (int)(LIGHT_LAYER_TILES * AERON_FLIGHT_EMISSIVE_LIGHT_TILE),
		.height = (int)(LIGHT_LAYER_TILES * AERON_FLIGHT_EMISSIVE_LIGHT_TILE),
		.mip_count = 1,
		.format = format,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.layer_count = (int)((count + per_layer - 1u) / per_layer),
		.debug_name = label,
	};
}

/* Creates the texture array of `count` tiles of light, `tile_bytes` each,
 * and uploads them. A tile is four blocks: top left, top right, bottom
 * left, bottom right. Adds the texture's size to *bytes. Returns NULL when
 * count is 0 or on failure, with *ok false on failure. */
static AeronTexture* create_light_texture(AeronCommandBuffer* cmd, const AeronTextureDesc* desc,
										  const uint8_t* tiles, uint32_t count, uint32_t tile_bytes,
										  uint64_t* bytes, bool* ok) {
	if (!count || !*ok)
		return NULL;
	const uint32_t block_bytes = tile_bytes / 4u;
	const size_t row_bytes = (size_t)LIGHT_LAYER_TILES * 2u * block_bytes;
	const size_t layer_bytes = row_bytes * LIGHT_LAYER_TILES * 2u;
	const uint32_t per_layer = LIGHT_LAYER_TILES * LIGHT_LAYER_TILES;
	AeronTexture* texture = Aeron_CreateTexture(desc);
	uint8_t* layer = malloc(layer_bytes);
	*ok = texture && layer;
	for (uint32_t l = 0; *ok && l < (uint32_t)desc->layer_count; ++l) {
		memset(layer, 0, layer_bytes);
		const uint32_t first = l * per_layer;
		const uint32_t end = count - first < per_layer ? count : first + per_layer;
		for (uint32_t slot = first; slot < end; ++slot) {
			const uint32_t x = (slot - first) % LIGHT_LAYER_TILES, y = (slot - first) / LIGHT_LAYER_TILES;
			const uint8_t* tile = tiles + (size_t)slot * tile_bytes;
			for (uint32_t row = 0; row < 2u; ++row)
				memcpy(layer + (2u * y + row) * row_bytes + 2u * x * block_bytes,
					   tile + 2u * row * block_bytes, 2u * block_bytes);
		}
		*ok = Aeron_UploadTextureDataCmd(cmd, &(AeronTextureUploadDesc) {
												  .texture = texture,
												  .width = desc->width,
												  .height = desc->height,
												  .raw_data = layer,
												  .raw_size = (uint32_t)layer_bytes,
												  .layer = (int)l,
											  });
	}
	free(layer);
	*bytes += (uint64_t)layer_bytes * (uint32_t)desc->layer_count;
	return texture;
}

/* Gives each corner a vertex with its UV. The first corner that uses a
 * vertex gives the vertex its UV. A later corner with another UV uses a copy
 * of the vertex with that UV, made the first time it's needed. Fills
 * `geometry` and the UV of each of its vertices. */
static bool build_geometry(const AeronGltfModel* model, const AeronFlightEmissiveLight* light,
						   AeronEmissiveLightGeometry* geometry, uint32_t** out_uvs) {
	const uint32_t base = model->vertex_count + model->lod_vertex_count;
	const uint32_t corners = model->index_count;
	/* Each corner adds at most one copy. */
	const size_t capacity = (size_t)base + corners;
	uint32_t* uvs = malloc(capacity * sizeof *uvs);
	/* The copies of a vertex form a chain from the vertex: its next copy,
	 * or NO_VERTEX. */
	uint32_t* next = malloc(capacity * sizeof *next);
	uint32_t* source = malloc((corners ? corners : 1u) * sizeof *source);
	uint8_t* used = calloc(base ? base : 1u, 1);
	uint32_t* indices = malloc((corners ? corners : 1u) * sizeof *indices);
	bool ok = uvs && next && source && used && indices;
	uint32_t count = base;
	for (uint32_t v = 0; ok && v < base; ++v) {
		uvs[v] = AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV;
		next[v] = NO_VERTEX;
	}
	for (uint32_t i = 0; ok && i < corners; ++i) {
		const uint32_t vertex = model->indices[i];
		const uint32_t uv = light->corner_uvs[i];
		if (!used[vertex]) {
			used[vertex] = 1;
			uvs[vertex] = uv;
			indices[i] = vertex;
			continue;
		}
		uint32_t copy = vertex;
		while (copy != NO_VERTEX && uvs[copy] != uv)
			copy = next[copy];
		if (copy == NO_VERTEX) {
			copy = count++;
			uvs[copy] = uv;
			source[copy - base] = vertex;
			next[copy] = next[vertex];
			next[vertex] = copy;
		}
		indices[i] = copy;
	}
	AeronGltfVertex* vertices = ok ? malloc((size_t)count * sizeof *vertices) : NULL;
	if (vertices) {
		memcpy(vertices, model->vertices, (size_t)base * sizeof *vertices);
		for (uint32_t c = base; c < count; ++c)
			vertices[c] = model->vertices[source[c - base]];
	}
	free(next);
	free(source);
	free(used);
	if (!vertices) {
		free(uvs);
		free(indices);
		return false;
	}
	geometry->vertices = vertices;
	geometry->vertex_count = count;
	geometry->indices = indices;
	*out_uvs = uvs;
	return true;
}

/* Fills the indices of the light's levels of detail. A corner of such a
 * level is a corner of level 0, so it takes that corner's vertex in
 * `geometry`, which has its UV. The flight model's loader put these levels
 * first in the model's levels. A model that was loaded another way doesn't
 * have them, and then the levels draw without the lightmap. Returns false
 * when out of memory. */
static bool build_level_indices(const AeronGltfModel* model, const AeronFlightEmissiveLight* light,
								const AeronEmissiveLightGeometry* geometry, AeronEmissiveLightSet* set) {
	if (!light->level_count || model->lod_count < light->level_count)
		return true;
	const AeronFlightEmissiveLightLevel* last = &light->levels[light->level_count - 1];
	for (uint32_t l = 0; l < light->level_count; ++l)
		if (model->lods[l].index_offset != light->levels[l].corner_first ||
			model->lods[l].index_count != light->levels[l].corner_count)
			return true;
	const uint32_t count = last->corner_first + last->corner_count;
	set->level_indices = malloc((count ? count : 1u) * sizeof *set->level_indices);
	if (!set->level_indices)
		return false;
	for (uint32_t i = 0; i < count; ++i)
		set->level_indices[i] = geometry->indices[light->level_corners[i]];
	set->level_count = light->level_count;
	return true;
}

/* The sampler of a lightmap: linear and clamped to the edge. */
static AeronSampler* create_sampler(void) {
	return Aeron_CreateSampler(&(AeronSamplerDesc) {
		.min_filter = AERON_FILTER_LINEAR,
		.mag_filter = AERON_FILTER_LINEAR,
		.mip_filter = AERON_FILTER_NEAREST,
		.address_u = AERON_ADDRESS_CLAMP_TO_EDGE,
		.address_v = AERON_ADDRESS_CLAMP_TO_EDGE,
		.address_w = AERON_ADDRESS_CLAMP_TO_EDGE,
	});
}

/* Copies a tile's four blocks of `block_bytes` each (top left, top right,
 * bottom left, bottom right) to its place in a texture of `row_bytes` per
 * row of blocks, starting at block row `first_row`. */
static void place_tile(uint8_t* blocks, size_t row_bytes, size_t first_row, uint32_t x,
					   const uint8_t* source, uint32_t block_bytes) {
	for (uint32_t row = 0; row < 2u; ++row)
		memcpy(blocks + (first_row + row) * row_bytes + 2u * x * block_bytes, source + 2u * row * block_bytes,
			   2u * block_bytes);
}

/* Creates the set of a static lightmap (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC):
 * one BC6H texture with each tile's four blocks at the tile's place, which
 * the PBR shaders read as it is. The loader checked that each tile's entries
 * are at scale 1, so the blocks hold the final values. The texels of the
 * places without a tile are 0: a BC6H block of zeros decodes to 0.
 *
 * With sky visibility (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC_SKY), each tile
 * has a second entry. When it is BC4, its blocks go to a BC4 texture of the
 * same size, at the same places. In an older block, it is grey BC6H, and the
 * light's texture has two halves instead: the light, then the sky
 * visibility at the same places, `half` rows lower. Each half ends with one
 * row of empty tiles, so that the sampler's filter never mixes the two. The
 * vertices' V is scaled to the upper half, which puts a texel's sky
 * visibility at its UV plus (0, 0.5) in every lightmap. */
static AeronEmissiveLightSet* create_static(AeronCommandBuffer* cmd, const AeronFlightEmissiveLight* light,
											const AeronGltfModel* render, const char* name,
											AeronEmissiveLightGeometry* geometry) {
	char label[512], sky_label[512];
	snprintf(label, sizeof label, "%s.emissive_light.lightmap", name);
	snprintf(sky_label, sizeof sky_label, "%s.emissive_light.sky", name);
	const bool sky = (light->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC_SKY) != 0;
	/* The loader allows BC4 tiles in a static lightmap only for the sky. */
	const bool bc4_sky = sky && light->bc4_tile_count != 0;
	const bool lower_half = sky && !bc4_sky;
	const uint32_t half = light->height + AERON_FLIGHT_EMISSIVE_LIGHT_TILE;
	const uint32_t height = lower_half ? 2u * half : light->height;
	const AeronTextureDesc desc = {
		.width = (int)light->width,
		.height = (int)height,
		.mip_count = 1,
		.format = AERON_TEXTURE_FORMAT_BC6H_RGB_UFLOAT,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.debug_name = label,
	};
	const AeronTextureDesc sky_desc = {
		.width = (int)light->width,
		.height = (int)light->height,
		.mip_count = 1,
		.format = AERON_TEXTURE_FORMAT_BC4_R_UNORM,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
		.debug_name = sky_label,
	};
	if (!Aeron_TextureDescSupported(&desc) || (bc4_sky && !Aeron_TextureDescSupported(&sky_desc))) {
		Aeron_LogWarn("aeron.scene",
					  "%s: the device can't sample BC6H or BC4 textures; the model draws without its lightmap",
					  name);
		return NULL;
	}
	const uint32_t block_bytes = AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES / 4u;
	const size_t row_bytes = (size_t)(light->width / 4u) * block_bytes;
	const size_t texture_bytes = row_bytes * (height / 4u);
	const uint32_t sky_block_bytes = AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES / 4u;
	const size_t sky_row_bytes = (size_t)(light->width / 4u) * sky_block_bytes;
	const size_t sky_bytes = bc4_sky ? sky_row_bytes * (light->height / 4u) : 0u;
	AeronEmissiveLightSet* set = calloc(1, sizeof *set);
	uint8_t* blocks = calloc(texture_bytes, 1);
	uint8_t* sky_blocks = calloc(sky_bytes ? sky_bytes : 1u, 1);
	uint32_t* uvs = NULL;
	if (!set || !blocks || !sky_blocks || !build_geometry(render, light, geometry, &uvs) ||
		!build_level_indices(render, light, geometry, set)) {
		Aeron_LogWarn("aeron.scene", "%s: out of memory for the lightmap; the model draws without it", name);
		free(set ? set->level_indices : NULL);
		free(set);
		free(blocks);
		free(sky_blocks);
		free(uvs);
		AeronEmissiveLightGeometry_Free(geometry);
		return NULL;
	}
	for (uint32_t t = 0; t < light->tile_count; ++t) {
		const AeronFlightEmissiveTile* tile = &light->tiles[t];
		/* Entry 0 is the light, and entry 1 is the sky visibility. */
		place_tile(blocks, row_bytes, 2u * tile->y, tile->x,
				   light->bc6h_tiles + (size_t)tile->bc6h_first * AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES,
				   block_bytes);
		if (bc4_sky)
			place_tile(sky_blocks, sky_row_bytes, 2u * tile->y, tile->x,
					   light->bc4_tiles + (size_t)Aeron_FlightEmissiveLightSlot(tile, 1) *
											  AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES,
					   sky_block_bytes);
		else if (lower_half)
			place_tile(blocks, row_bytes, 2u * tile->y + half / 4u, tile->x,
					   light->bc6h_tiles +
						   (size_t)(tile->bc6h_first + 1u) * AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES,
					   block_bytes);
	}
	if (lower_half) {
		for (uint32_t v = 0; v < geometry->vertex_count; ++v) {
			if (uvs[v] == AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV)
				continue;
			const uint32_t scaled =
				(uint32_t)lrint((double)(uvs[v] >> 16) * (double)light->height / (double)height);
			uvs[v] = (uvs[v] & 0xFFFFu) | scaled << 16;
		}
	}
	set->is_static = true;
	set->with_probes = (light->flags & AERON_FLIGHT_EMISSIVE_LIGHT_WITH_PROBES) != 0;
	set->with_sky_visibility = sky;
	set->sky_lower_half = lower_half;
	set->width = light->width;
	set->height = light->height;
	set->texel_size = light->texel_size;
	set->copy_count = geometry->vertex_count - (render->vertex_count + render->lod_vertex_count);
	set->part_count = light->part_count;
	memcpy(set->parts, light->parts, sizeof set->parts);
	set->lightmap = Aeron_CreateTexture(&desc);
	if (bc4_sky)
		set->static_sky = Aeron_CreateTexture(&sky_desc);
	else if (lower_half)
		set->static_sky = set->lightmap;
	set->sampler = create_sampler();
	const uint32_t uv_bytes = geometry->vertex_count * (uint32_t)sizeof *uvs;
	set->uvs = create_buffer(name, "uvs", uv_bytes, AERON_BUFFER_USAGE_STORAGE);
	const AeronBufferUploadDesc upload = { set->uvs, 0, uvs, uv_bytes };
	const AeronTextureUploadDesc textures[2] = {
		{ .texture = set->lightmap,
		  .width = desc.width,
		  .height = desc.height,
		  .raw_data = blocks,
		  .raw_size = (uint32_t)texture_bytes },
		{ .texture = set->static_sky,
		  .width = sky_desc.width,
		  .height = sky_desc.height,
		  .raw_data = sky_blocks,
		  .raw_size = (uint32_t)sky_bytes },
	};
	const bool ok = set->lightmap && (!sky || set->static_sky) && set->sampler && set->uvs &&
					Aeron_UploadBufferBatchCmd(cmd, &upload, 1) &&
					Aeron_UploadTextureBatchCmd(cmd, textures, bc4_sky ? 2u : 1u);
	free(uvs);
	free(blocks);
	free(sky_blocks);
	if (!ok) {
		Aeron_LogWarn("aeron.scene", "%s: the lightmap failed to load; the model draws without it", name);
		AeronEmissiveLightSet_Destroy(set);
		AeronEmissiveLightGeometry_Free(geometry);
		return NULL;
	}
	set->bytes = (uint64_t)texture_bytes + sky_bytes + uv_bytes;
	return set;
}

AeronEmissiveLightSet* AeronEmissiveLightSet_Create(AeronCommandBuffer* cmd, const AeronFlightModel* model,
													const char* name, AeronEmissiveLightGeometry* geometry) {
	memset(geometry, 0, sizeof *geometry);
	const AeronFlightEmissiveLight* light = model ? model->emissive_light : NULL;
	const AeronGltfModel* render = model ? &model->render : NULL;
	if (!cmd || !light || light->corner_count != render->index_count || render->vertex_count == 0)
		return NULL;
	const uint64_t base = (uint64_t)render->vertex_count + render->lod_vertex_count;
	if (base + render->index_count > UINT32_MAX / sizeof(AeronGltfVertex)) {
		Aeron_LogWarn("aeron.scene", "%s: too many vertices for the emissive light; it draws without it",
					  name);
		return NULL;
	}
	if (light->flags & AERON_FLIGHT_EMISSIVE_LIGHT_STATIC)
		return create_static(cmd, light, render, name, geometry);
	char lightmap_label[512];
	snprintf(lightmap_label, sizeof lightmap_label, "%s.emissive_light.lightmap", name);
	const AeronTextureDesc lightmap_desc = {
		.width = (int)light->width,
		.height = (int)light->height,
		.mip_count = 1,
		.format = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE |
				 AERON_TEXTURE_USAGE_TRANSFER_DST,
		.debug_name = lightmap_label,
	};
	if (!Aeron_TextureDescSupported(&lightmap_desc)) {
		Aeron_LogWarn(
			"aeron.scene",
			"%s: the device can't write an RGBA16F lightmap; the model draws without its emissive light",
			name);
		return NULL;
	}
	char bc4_label[512], bc6h_label[512];
	snprintf(bc4_label, sizeof bc4_label, "%s.emissive_light.bc4", name);
	snprintf(bc6h_label, sizeof bc6h_label, "%s.emissive_light.bc6h", name);
	const AeronTextureDesc bc4_desc =
		light_texture_desc(AERON_TEXTURE_FORMAT_BC4_R_UNORM, light->bc4_tile_count, bc4_label);
	const AeronTextureDesc bc6h_desc =
		light_texture_desc(AERON_TEXTURE_FORMAT_BC6H_RGB_UFLOAT, light->bc6h_tile_count, bc6h_label);
	if ((light->bc4_tile_count && !Aeron_TextureDescSupported(&bc4_desc)) ||
		(light->bc6h_tile_count && !Aeron_TextureDescSupported(&bc6h_desc))) {
		Aeron_LogWarn("aeron.scene",
					  "%s: the device can't sample BC4 or BC6H texture arrays; the model draws without its "
					  "emissive light",
					  name);
		return NULL;
	}
	AeronEmissiveLightSet* set = calloc(1, sizeof *set);
	uint32_t* uvs = NULL;
	/* The lightmap's first texels: no light, and the sky visibility. */
	uint16_t* texels = calloc((size_t)light->width * light->height * 4u + 1u, sizeof *texels);
	if (!set || !texels || !build_geometry(render, light, geometry, &uvs)) {
		Aeron_LogWarn("aeron.scene", "%s: out of memory for the emissive light; the model draws without it",
					  name);
		free(set);
		free(texels);
		return NULL;
	}
	const uint32_t mask_words = light->emitter_count > 32u ? (light->emitter_count + 31u) / 32u : 1u;
	uint32_t (*emitters)[4] = build_emitter_records(light);
	uint32_t* tile_emitters = build_tile_emitters(light, mask_words);
	if (!emitters || !tile_emitters) {
		Aeron_LogWarn("aeron.scene", "%s: out of memory for the emissive light; the model draws without it",
					  name);
		free(emitters);
		free(tile_emitters);
		free(uvs);
		free(texels);
		free(set);
		AeronEmissiveLightGeometry_Free(geometry);
		return NULL;
	}
	set->width = light->width;
	set->height = light->height;
	set->texel_size = light->texel_size;
	set->copy_count = geometry->vertex_count - (uint32_t)base;
	set->emitter_count = light->emitter_count;
	set->tile_count = light->tile_count;
	set->mask_words = mask_words;
	set->part_count = light->part_count;
	memcpy(set->parts, light->parts, sizeof set->parts);
	set->lightmap = Aeron_CreateTexture(&lightmap_desc);
	set->sampler = create_sampler();
	const uint32_t uv_bytes = geometry->vertex_count * (uint32_t)sizeof *uvs;
	set->uvs = create_buffer(name, "uvs", uv_bytes, AERON_BUFFER_USAGE_STORAGE);
	/* The loader checks that the arrays fit in the blob, so their sizes fit
	 * in 32 bits. */
	const uint32_t read = AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ;
	const uint32_t emitter_bytes =
		(2u * light->emitter_count + light->point_count) * (uint32_t)sizeof *emitters;
	const uint32_t tile_bytes = light->tile_count * (uint32_t)sizeof *light->tiles;
	const uint32_t entry_bytes = light->entry_count * (uint32_t)sizeof *light->entries;
	const uint32_t mask_bytes = light->tile_count * mask_words * (uint32_t)sizeof *tile_emitters;
	const uint32_t colour_bytes = light->emitter_count * 4u * (uint32_t)sizeof(float);
	const uint32_t changed_bytes = 8u * (uint32_t)sizeof(uint32_t);
	const uint32_t sky_bytes =
		light->sky_visibility ? light->tile_count * AERON_FLIGHT_EMISSIVE_LIGHT_TILE_TEXELS : 0u;
	const uint32_t read_write = read | AERON_BUFFER_USAGE_COMPUTE_STORAGE_WRITE;
	set->emitters = create_buffer(name, "emitters", emitter_bytes, read);
	set->tiles = create_buffer(name, "tiles", tile_bytes, read);
	set->entries = create_buffer(name, "entries", entry_bytes, read);
	set->tile_emitters = create_buffer(name, "tile_emitters", mask_bytes, read);
	set->colours = create_buffer(name, "colours", colour_bytes, read_write);
	set->changed = create_buffer(name, "changed", changed_bytes, read_write);
	set->sky = create_buffer(name, "sky", sky_bytes, read);
	set->has_sky = light->sky_visibility != NULL;
	fill_sky(light, texels);
	/* The colours start at 0, as the lightmap's light. */
	static const float zero_colours[4 * AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS];
	const AeronBufferUploadDesc uploads[7] = {
		{ set->uvs, 0, uvs, uv_bytes },
		{ set->emitters, 0, emitters, emitter_bytes },
		{ set->tiles, 0, light->tiles, tile_bytes },
		{ set->entries, 0, light->entries, entry_bytes },
		{ set->tile_emitters, 0, tile_emitters, mask_bytes },
		{ set->colours, 0, zero_colours, colour_bytes },
		{ set->sky, 0, light->sky_visibility, sky_bytes },
	};
	/* Empty buffers aren't uploaded. */
	AeronBufferUploadDesc batch[7];
	uint32_t batch_count = 0;
	bool ok = set->lightmap && set->sampler && set->changed;
	for (uint32_t k = 0; k < 7u; ++k) {
		ok = ok && uploads[k].buffer;
		if (uploads[k].size)
			batch[batch_count++] = uploads[k];
	}
	const uint32_t lightmap_bytes = light->width * light->height * 4u * (uint32_t)sizeof *texels;
	ok = ok && Aeron_UploadBufferBatchCmd(cmd, batch, batch_count) &&
		 Aeron_UploadTextureDataCmd(cmd, &(AeronTextureUploadDesc) {
											 .texture = set->lightmap,
											 .width = (int)light->width,
											 .height = (int)light->height,
											 .raw_data = texels,
											 .raw_size = lightmap_bytes,
										 });
	uint64_t light_bytes = 0;
	set->bc4_light = create_light_texture(cmd, &bc4_desc, light->bc4_tiles, light->bc4_tile_count,
										  AERON_FLIGHT_EMISSIVE_LIGHT_BC4_TILE_BYTES, &light_bytes, &ok);
	set->bc6h_light = create_light_texture(cmd, &bc6h_desc, light->bc6h_tiles, light->bc6h_tile_count,
										   AERON_FLIGHT_EMISSIVE_LIGHT_BC6H_TILE_BYTES, &light_bytes, &ok);
	free(uvs);
	free(texels);
	free(emitters);
	free(tile_emitters);
	if (!ok) {
		Aeron_LogWarn("aeron.scene", "%s: the emissive light failed to load; the model draws without it",
					  name);
		AeronEmissiveLightSet_Destroy(set);
		AeronEmissiveLightGeometry_Free(geometry);
		return NULL;
	}
	set->bytes = (uint64_t)lightmap_bytes + uv_bytes + emitter_bytes + tile_bytes + entry_bytes + mask_bytes +
				 light_bytes + colour_bytes + changed_bytes + sky_bytes;
	return set;
}

bool AeronEmissiveLightSet_SetFrameRecords(AeronEmissiveLightSet* set, AeronCommandBuffer* cmd,
										   const AeronFlightEmissiveLight* light,
										   const uint32_t* frame_records, uint32_t record_count,
										   const char* name) {
	if (set->is_static)
		return true;
	const uint64_t words = (uint64_t)light->table_word_count + record_count;
	uint32_t* tables = words <= UINT32_MAX / sizeof *tables
						   ? (uint32_t*)malloc((words ? words : 1u) * sizeof *tables)
						   : NULL;
	if (!tables) {
		Aeron_LogWarn("aeron.scene", "%s: out of memory for the emissive light; the model draws without it",
					  name);
		return false;
	}
	if (light->table_word_count)
		memcpy(tables, light->table, (size_t)light->table_word_count * sizeof *tables);
	uint32_t* rows = tables + light->table_word_count;
	for (uint32_t r = 0; r < record_count; ++r)
		rows[r] = AERON_FLIGHT_EMISSIVE_LIGHT_NONE;
	for (uint32_t f = 0; frame_records && f < light->frame_count; ++f)
		if (frame_records[f] < record_count)
			rows[frame_records[f]] = light->frame_rows[f];
	const uint32_t bytes = (uint32_t)(words * sizeof *tables);
	set->tables = create_buffer(name, "tables", bytes, AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ);
	const AeronBufferUploadDesc upload = { set->tables, 0, tables, bytes };
	const bool ok = set->tables && (!bytes || Aeron_UploadBufferBatchCmd(cmd, &upload, 1));
	free(tables);
	if (!ok) {
		Aeron_LogWarn("aeron.scene", "%s: the emissive light failed to load; the model draws without it",
					  name);
		return false;
	}
	set->table_word_count = light->table_word_count;
	set->bytes += bytes;
	return true;
}

void AeronEmissiveLightSet_Destroy(AeronEmissiveLightSet* set) {
	if (!set)
		return;
	/* An older block's sky visibility is in the light's texture. */
	if (set->static_sky != set->lightmap)
		Aeron_DestroyTexture(set->static_sky);
	Aeron_DestroyTexture(set->lightmap);
	Aeron_DestroySampler(set->sampler);
	Aeron_DestroyBuffer(set->uvs);
	Aeron_DestroyBuffer(set->emitters);
	Aeron_DestroyBuffer(set->tables);
	Aeron_DestroyBuffer(set->tiles);
	Aeron_DestroyBuffer(set->entries);
	Aeron_DestroyBuffer(set->tile_emitters);
	Aeron_DestroyTexture(set->bc4_light);
	Aeron_DestroyTexture(set->bc6h_light);
	Aeron_DestroyBuffer(set->colours);
	Aeron_DestroyBuffer(set->changed);
	Aeron_DestroyBuffer(set->sky);
	free(set->level_indices);
	free(set);
}

void AeronEmissiveLightGeometry_Free(AeronEmissiveLightGeometry* geometry) {
	free(geometry->vertices);
	free(geometry->indices);
	memset(geometry, 0, sizeof *geometry);
}

/* ---- The passes ---------------------------------------------------------- */

/* Mirrors `cbuffer EmissiveLightColours` in
 * scene_emissive_light_colours.comp.hlsl. */
typedef struct EmissiveLightColoursBlock {
	float anim_time[4]; /* time, effect page size, 1 when flipbooks play, 0 */
	uint32_t state[4];  /* state mask, dark tag groups, hidden tag groups, shown parts */
	float emission[4];  /* emissive scale, image radiance, 0, 0 */
	uint32_t counts[4]; /* emitters, the first record row in the tables, 0, 0 */
	float onsets[32];
} EmissiveLightColoursBlock; /* 192 B */

typedef char EmissiveLightColoursBlockSizeCheck[sizeof(EmissiveLightColoursBlock) == 192 ? 1 : -1];

/* The colour pass runs as one group, with a thread per emitter. */
#define COLOUR_THREADS AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS
/* The threads of the lightmap pass per tile (scene_emissive_light_lightmap.comp.hlsl). */
#define LIGHTMAP_THREADS 32u
/* The lightmap pass lays out its thread groups in rows of at most this
 * many. */
#define MAX_GROUPS_PER_ROW 4096u

/* Creates both pipelines on first use. After a failure it logs once and
 * stops trying. */
static bool ensure_pipelines(AeronScene3D* s) {
	if (s->emissive_light_colours && s->emissive_light_lightmap)
		return true;
	if (s->emissive_light_failed)
		return false;
	if (!s->emissive_light_colours)
		s->emissive_light_colours = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
			.name = "scene_emissive_light_colours.comp",
			.sampler_count = 4,
			.readonly_storage_buffer_count = 6,
			.readwrite_storage_buffer_count = 2,
			.uniform_buffer_count = 1,
			.thread_count_x = COLOUR_THREADS,
			.thread_count_y = 1,
			.thread_count_z = 1,
		});
	if (!s->emissive_light_lightmap)
		s->emissive_light_lightmap = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
			.name = "scene_emissive_light_lightmap.comp",
			.sampler_count = 2,
			.readonly_storage_buffer_count = 6,
			.readwrite_storage_texture_count = 1,
			.uniform_buffer_count = 1,
			.thread_count_x = LIGHTMAP_THREADS,
			.thread_count_y = 1,
			.thread_count_z = 1,
		});
	if (s->emissive_light_colours && s->emissive_light_lightmap)
		return true;
	Aeron_LogWarn("aeron.scene",
				  "the emissive light's compute shaders failed to load; models draw without it");
	s->emissive_light_failed = 1;
	return false;
}

/* Bit mask of the optional parts that the instance shows. A part is hidden
 * when the visibility lane of its component is 0, the same test as
 * AeronScene_MeshLight. */
static uint32_t shown_parts(const AeronEmissiveLightSet* set, const AeronSceneMeshInstance* in) {
	const AeronSceneMeshTable* table = in->mesh_table;
	const uint32_t components = in->mesh->component_count ? in->mesh->component_count : 1u;
	uint32_t shown = 0;
	for (uint32_t p = 0; p < set->part_count; ++p) {
		const uint32_t c = set->parts[p];
		if (!table || c >= components || table->visibility_packed[c >> 2][c & 3] != 0.0f)
			shown |= 1u << p;
	}
	return shown;
}

static bool colour_pass(AeronScene3D* s, AeronCommandBuffer* cmd, const AeronSceneMeshInstance* in,
						AeronEmissiveLightSet* set) {
	const AeronSceneMesh* mesh = in->mesh;
	EmissiveLightColoursBlock block;
	memset(&block, 0, sizeof block);
	block.anim_time[0] = s->animation_time;
	block.anim_time[1] = s->effect_atlas ? (float)AeronEffectAtlas_PageSize(s->effect_atlas) : 1.0f;
	/* Flipbooks play only when the PBR draws animate them, as in
	 * pbr_anim_level. */
	block.anim_time[2] = mesh->anim_buffer && s->effect_atlas ? 1.0f : 0.0f;
	block.state[1] = in->dark_tag_groups;
	block.state[2] = in->hidden_tag_groups;
	block.state[3] = shown_parts(set, in);
	if (in->anim) {
		block.state[0] = in->anim->state_mask;
		memcpy(block.onsets, in->anim->onset, sizeof block.onsets);
	}
	block.emission[0] = AeronScene_EmissiveScale();
	block.emission[1] = s->image_radiance;
	block.counts[0] = set->emitter_count;
	block.counts[1] = set->table_word_count;

	/* The pass compares the colours with the ones that it wrote last, so
	 * they keep their contents. */
	const AeronComputeBufferBinding outputs[2] = { { set->colours, 0 }, { set->changed, 0 } };
	AeronComputePass* pass = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd,
		.write_buffers = outputs,
		.write_buffer_count = 2,
		.debug_label = "Emissive light colours",
	});
	if (!pass)
		return false;
	AeronSampler* atlas_sampler = s->mesh_sampler ? s->mesh_sampler : s->pbr_sampler;
	AeronSampler* screen_sampler = s->post_linear_sampler ? s->post_linear_sampler : s->pbr_sampler;
	AeronTexture* base = mesh->atlas[AERON_GLTF_CHANNEL_BASE_COLOR];
	AeronTexture* effect = s->effect_atlas ? AeronEffectAtlas_Texture(s->effect_atlas, 0) : NULL;
	Aeron_BindComputePipeline(pass, s->emissive_light_colours);
	Aeron_BindComputeTextureSampler(pass, 0, base ? base : AeronSceneInternal_WhiteArrayTexture(),
									atlas_sampler);
	Aeron_BindComputeTextureSampler(pass, 1, effect ? effect : AeronSceneInternal_WhiteArrayTexture(),
									atlas_sampler);
	Aeron_BindComputeTextureSampler(
		pass, 2, s->screen_graphics ? s->screen_graphics : AeronSceneInternal_WhiteTexture(), screen_sampler);
	Aeron_BindComputeTextureSampler(
		pass, 3, s->screen_text ? s->screen_text : AeronSceneInternal_WhiteTexture(), screen_sampler);
	/* A mesh without animation records or screen rects binds another
	 * buffer in their slot. The shader doesn't read it then. */
	Aeron_BindComputeStorageBuffer(pass, 0, set->emitters);
	Aeron_BindComputeStorageBuffer(pass, 1, set->tables);
	Aeron_BindComputeStorageBuffer(pass, 2, mesh->material_buffer);
	Aeron_BindComputeStorageBuffer(pass, 3, mesh->anim_buffer ? mesh->anim_buffer : set->tables);
	Aeron_BindComputeStorageBuffer(
		pass, 4, mesh->screen_rect_buffer ? mesh->screen_rect_buffer : s->screen_frame_buffer);
	Aeron_BindComputeStorageBuffer(pass, 5, s->screen_frame_buffer);
	Aeron_BindComputeUniformData(pass, 0, &block, sizeof block);
	Aeron_DispatchCompute(pass, 1, 1, 1);
	Aeron_EndComputePass(pass);
	return true;
}

static bool lightmap_pass(AeronCommandBuffer* cmd, AeronScene3D* s, AeronEmissiveLightSet* set) {
	const uint32_t per_row = set->tile_count < MAX_GROUPS_PER_ROW ? set->tile_count : MAX_GROUPS_PER_ROW;
	const uint32_t counts[8] = {
		set->tile_count,   per_row,
		LIGHT_LAYER_SHIFT, float_bits(1.0f / (float)(LIGHT_LAYER_TILES * AERON_FLIGHT_EMISSIVE_LIGHT_TILE)),
		set->mask_words,   set->refresh,
		set->has_sky,
	};
	/* The pass only writes the tiles that an emitter whose colour changed
	 * reaches, so the lightmap keeps its contents. */
	const AeronComputeTextureBinding output = { set->lightmap, 0, 0, 0 };
	AeronComputePass* pass = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd,
		.write_textures = &output,
		.write_texture_count = 1,
		.debug_label = "Emissive light lightmap",
	});
	if (!pass)
		return false;
	Aeron_BindComputePipeline(pass, s->emissive_light_lightmap);
	/* The shader reads the light with gathers, which don't filter. A block
	 * without tiles of a kind binds another texture in its slot, which the
	 * shader doesn't read then. */
	Aeron_BindComputeTextureSampler(
		pass, 0, set->bc4_light ? set->bc4_light : AeronSceneInternal_WhiteArrayTexture(), set->sampler);
	Aeron_BindComputeTextureSampler(
		pass, 1, set->bc6h_light ? set->bc6h_light : AeronSceneInternal_WhiteArrayTexture(), set->sampler);
	Aeron_BindComputeStorageBuffer(pass, 0, set->tiles);
	Aeron_BindComputeStorageBuffer(pass, 1, set->entries);
	Aeron_BindComputeStorageBuffer(pass, 2, set->colours);
	Aeron_BindComputeStorageBuffer(pass, 3, set->tile_emitters);
	Aeron_BindComputeStorageBuffer(pass, 4, set->changed);
	Aeron_BindComputeStorageBuffer(pass, 5, set->sky);
	Aeron_BindComputeUniformData(pass, 0, counts, sizeof counts);
	Aeron_DispatchCompute(pass, per_row, (set->tile_count + per_row - 1u) / per_row, 1);
	Aeron_EndComputePass(pass);
	set->refresh = false;
	return true;
}

void AeronSceneEmissiveLight_Update(AeronScene3D* s, AeronCommandBuffer* cmd) {
	AeronSceneEmissiveLightStats* stats = &s->emissive_light_stats;
	const AeronSceneMeshInstance* in = NULL;
	for (int i = 0; i < s->instance_count && !in; ++i)
		if (s->prepared_instances[i].emissive_light & AERON_SCENE_EMISSIVE_ANIMATED)
			in = &s->instances[i];
	AeronEmissiveLightSet* set = in ? in->mesh->emissive_light : NULL;
	memset(stats, 0, sizeof *stats);
	if (!set)
		return;
	stats->emitter_count = set->emitter_count;
	stats->width = set->width;
	stats->height = set->height;
	stats->texel_size = set->texel_size;
	stats->bytes = set->bytes;
	if (!(s->emissive_light.strength > 0.0f)) {
		stats->state = AERON_SCENE_EMISSIVE_LIGHT_OFF;
		return;
	}
	/* Without emitters or tiles, the lightmap keeps its zeros. */
	if (!set->tables || !set->emitter_count || !set->tile_count) {
		stats->state = AERON_SCENE_EMISSIVE_LIGHT_EMPTY;
		return;
	}
	if (!ensure_pipelines(s)) {
		stats->state = AERON_SCENE_EMISSIVE_LIGHT_FAILED;
		return;
	}
	/* When only the colour pass runs, the lightmap misses the light of the
	 * colours that changed, so the next lightmap pass updates every tile. */
	const bool coloured = colour_pass(s, cmd, in, set);
	if (!coloured || !lightmap_pass(cmd, s, set)) {
		set->refresh = set->refresh || coloured;
		Aeron_LogWarn("aeron.scene", "the emissive light's passes failed to start");
		stats->state = AERON_SCENE_EMISSIVE_LIGHT_FAILED;
		return;
	}
	stats->state = AERON_SCENE_EMISSIVE_LIGHT_ON;
}

void AeronSceneEmissiveLight_Release(AeronScene3D* s) {
	Aeron_DestroyComputePipeline(s->emissive_light_colours);
	Aeron_DestroyComputePipeline(s->emissive_light_lightmap);
	s->emissive_light_colours = NULL;
	s->emissive_light_lightmap = NULL;
	s->emissive_light_failed = 0;
}
