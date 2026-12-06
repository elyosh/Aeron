#include "aeron/scene/emissive_light.h"

#include "internal.h"

#include "aeron/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NO_VERTEX UINT32_MAX

static uint32_t float_bits(float f) {
	uint32_t u;
	memcpy(&u, &f, sizeof u);
	return u;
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

/* Tile records for the lightmap pass: x | y << 16, entry_first,
 * entry_count, 0. */
static uint32_t (*build_tile_records(const AeronFlightEmissiveLight* light))[4] {
	uint32_t (*records)[4] =
		(uint32_t (*)[4])calloc(light->tile_count ? light->tile_count : 1u, sizeof *records);
	for (uint32_t t = 0; records && t < light->tile_count; ++t) {
		const AeronFlightEmissiveTile* tile = &light->tiles[t];
		records[t][0] = tile->x | (uint32_t)tile->y << 16;
		records[t][1] = tile->entry_first;
		records[t][2] = tile->entry_count;
	}
	return records;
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
	AeronEmissiveLightSet* set = calloc(1, sizeof *set);
	uint32_t* uvs = NULL;
	uint16_t* zero = calloc((size_t)light->width * light->height * 4u, sizeof *zero);
	if (!set || !zero || !build_geometry(render, light, geometry, &uvs)) {
		Aeron_LogWarn("aeron.scene", "%s: out of memory for the emissive light; the model draws without it",
					  name);
		free(set);
		free(zero);
		return NULL;
	}
	uint32_t (*emitters)[4] = build_emitter_records(light);
	uint32_t (*tiles)[4] = build_tile_records(light);
	if (!emitters || !tiles) {
		Aeron_LogWarn("aeron.scene", "%s: out of memory for the emissive light; the model draws without it",
					  name);
		free(emitters);
		free(tiles);
		free(uvs);
		free(zero);
		free(set);
		AeronEmissiveLightGeometry_Free(geometry);
		return NULL;
	}
	set->width = light->width;
	set->height = light->height;
	set->copy_count = geometry->vertex_count - (uint32_t)base;
	set->emitter_count = light->emitter_count;
	set->tile_count = light->tile_count;
	set->part_count = light->part_count;
	memcpy(set->parts, light->parts, sizeof set->parts);
	set->lightmap = Aeron_CreateTexture(&lightmap_desc);
	set->sampler = Aeron_CreateSampler(&(AeronSamplerDesc) {
		.min_filter = AERON_FILTER_LINEAR,
		.mag_filter = AERON_FILTER_LINEAR,
		.mip_filter = AERON_FILTER_NEAREST,
		.address_u = AERON_ADDRESS_CLAMP_TO_EDGE,
		.address_v = AERON_ADDRESS_CLAMP_TO_EDGE,
		.address_w = AERON_ADDRESS_CLAMP_TO_EDGE,
	});
	const uint32_t uv_bytes = geometry->vertex_count * (uint32_t)sizeof *uvs;
	set->uvs = create_buffer(name, "uvs", uv_bytes, AERON_BUFFER_USAGE_STORAGE);
	/* The loader checks that the arrays fit in the blob, so their sizes fit
	 * in 32 bits. */
	const uint32_t read = AERON_BUFFER_USAGE_COMPUTE_STORAGE_READ;
	const uint32_t emitter_bytes =
		(2u * light->emitter_count + light->point_count) * (uint32_t)sizeof *emitters;
	const uint32_t tile_bytes = light->tile_count * (uint32_t)sizeof *tiles;
	const uint32_t entry_bytes = light->entry_count * (uint32_t)sizeof *light->entries;
	const uint32_t data_bytes = light->data_words * (uint32_t)sizeof *light->data;
	const uint32_t colour_bytes = light->emitter_count * 4u * (uint32_t)sizeof(float);
	set->emitters = create_buffer(name, "emitters", emitter_bytes, read);
	set->tiles = create_buffer(name, "tiles", tile_bytes, read);
	set->entries = create_buffer(name, "entries", entry_bytes, read);
	set->data = create_buffer(name, "data", data_bytes, read);
	set->colours =
		create_buffer(name, "colours", colour_bytes, read | AERON_BUFFER_USAGE_COMPUTE_STORAGE_WRITE);
	const AeronBufferUploadDesc uploads[5] = {
		{ set->uvs, 0, uvs, uv_bytes },
		{ set->emitters, 0, emitters, emitter_bytes },
		{ set->tiles, 0, tiles, tile_bytes },
		{ set->entries, 0, light->entries, entry_bytes },
		{ set->data, 0, light->data, data_bytes },
	};
	/* Empty buffers aren't uploaded. */
	AeronBufferUploadDesc batch[5];
	uint32_t batch_count = 0;
	bool ok = set->lightmap && set->sampler && set->colours;
	for (uint32_t k = 0; k < 5u; ++k) {
		ok = ok && uploads[k].buffer;
		if (uploads[k].size)
			batch[batch_count++] = uploads[k];
	}
	const uint32_t lightmap_bytes = light->width * light->height * 4u * (uint32_t)sizeof *zero;
	ok = ok && Aeron_UploadBufferBatchCmd(cmd, batch, batch_count) &&
		 Aeron_UploadTextureDataCmd(cmd, &(AeronTextureUploadDesc) {
											 .texture = set->lightmap,
											 .width = (int)light->width,
											 .height = (int)light->height,
											 .raw_data = zero,
											 .raw_size = lightmap_bytes,
										 });
	free(uvs);
	free(zero);
	free(emitters);
	free(tiles);
	if (!ok) {
		Aeron_LogWarn("aeron.scene", "%s: the emissive light failed to load; the model draws without it",
					  name);
		AeronEmissiveLightSet_Destroy(set);
		AeronEmissiveLightGeometry_Free(geometry);
		return NULL;
	}
	set->bytes = (uint64_t)lightmap_bytes + uv_bytes + emitter_bytes + tile_bytes + entry_bytes + data_bytes +
				 colour_bytes;
	return set;
}

bool AeronEmissiveLightSet_SetFrameRecords(AeronEmissiveLightSet* set, AeronCommandBuffer* cmd,
										   const AeronFlightEmissiveLight* light,
										   const uint32_t* frame_records, uint32_t record_count,
										   const char* name) {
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
	Aeron_DestroyTexture(set->lightmap);
	Aeron_DestroySampler(set->sampler);
	Aeron_DestroyBuffer(set->uvs);
	Aeron_DestroyBuffer(set->emitters);
	Aeron_DestroyBuffer(set->tables);
	Aeron_DestroyBuffer(set->tiles);
	Aeron_DestroyBuffer(set->entries);
	Aeron_DestroyBuffer(set->data);
	Aeron_DestroyBuffer(set->colours);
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

#define COLOUR_THREADS 64u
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
			.readwrite_storage_buffer_count = 1,
			.uniform_buffer_count = 1,
			.thread_count_x = COLOUR_THREADS,
			.thread_count_y = 1,
			.thread_count_z = 1,
		});
	if (!s->emissive_light_lightmap)
		s->emissive_light_lightmap = Aeron_CreateComputePipeline(&(AeronComputePipelineDesc) {
			.name = "scene_emissive_light_lightmap.comp",
			.readonly_storage_buffer_count = 4,
			.readwrite_storage_texture_count = 1,
			.uniform_buffer_count = 1,
			.thread_count_x = AERON_FLIGHT_EMISSIVE_LIGHT_TILE,
			.thread_count_y = AERON_FLIGHT_EMISSIVE_LIGHT_TILE,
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

	const AeronComputeBufferBinding output = { set->colours, 1 };
	AeronComputePass* pass = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd,
		.write_buffers = &output,
		.write_buffer_count = 1,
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
	Aeron_DispatchCompute(pass, (set->emitter_count + COLOUR_THREADS - 1u) / COLOUR_THREADS, 1, 1);
	Aeron_EndComputePass(pass);
	return true;
}

static bool lightmap_pass(AeronCommandBuffer* cmd, AeronScene3D* s, AeronEmissiveLightSet* set) {
	const uint32_t per_row = set->tile_count < MAX_GROUPS_PER_ROW ? set->tile_count : MAX_GROUPS_PER_ROW;
	const uint32_t counts[4] = { set->tile_count, per_row, 0, 0 };
	/* The pass writes every tile that the PBR shaders sample, so the old
	 * contents can be discarded. */
	const AeronComputeTextureBinding output = { set->lightmap, 0, 0, 1 };
	AeronComputePass* pass = Aeron_BeginComputePass(&(AeronComputePassDesc) {
		.command_buffer = cmd,
		.write_textures = &output,
		.write_texture_count = 1,
		.debug_label = "Emissive light lightmap",
	});
	if (!pass)
		return false;
	Aeron_BindComputePipeline(pass, s->emissive_light_lightmap);
	Aeron_BindComputeStorageBuffer(pass, 0, set->tiles);
	Aeron_BindComputeStorageBuffer(pass, 1, set->entries);
	Aeron_BindComputeStorageBuffer(pass, 2, set->data);
	Aeron_BindComputeStorageBuffer(pass, 3, set->colours);
	Aeron_BindComputeUniformData(pass, 0, counts, sizeof counts);
	Aeron_DispatchCompute(pass, per_row, (set->tile_count + per_row - 1u) / per_row, 1);
	Aeron_EndComputePass(pass);
	return true;
}

void AeronSceneEmissiveLight_Update(AeronScene3D* s, AeronCommandBuffer* cmd) {
	if (!(s->emissive_light.strength > 0.0f))
		return;
	const AeronSceneMeshInstance* in = NULL;
	for (int i = 0; i < s->instance_count && !in; ++i)
		if (s->prepared_instances[i].emissive_light)
			in = &s->instances[i];
	AeronEmissiveLightSet* set = in ? in->mesh->emissive_light : NULL;
	/* Without emitters or tiles, the lightmap keeps its zeros. */
	if (!set || !set->tables || !set->emitter_count || !set->tile_count || !ensure_pipelines(s))
		return;
	if (!colour_pass(s, cmd, in, set) || !lightmap_pass(cmd, s, set))
		Aeron_LogWarn("aeron.scene", "the emissive light's passes failed to start");
}

void AeronSceneEmissiveLight_Release(AeronScene3D* s) {
	Aeron_DestroyComputePipeline(s->emissive_light_colours);
	Aeron_DestroyComputePipeline(s->emissive_light_lightmap);
	s->emissive_light_colours = NULL;
	s->emissive_light_lightmap = NULL;
	s->emissive_light_failed = 0;
}
