#include "aeron/scene/emissive_light.h"

#include "aeron/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NO_VERTEX UINT32_MAX

/* Gives each corner a vertex with its UV. The first corner that uses a
 * vertex gives the vertex its UV. A later corner with another UV uses a copy
 * of the vertex with that UV, made the first time it's needed. Fills
 * `geometry` and the UV of each of its vertices. */
static bool build_geometry(const AeronGltfModel* model, const AeronFlightEmissiveLight* light,
						   AeronEmissiveLightGeometry* geometry, uint32_t** out_uvs) {
	const uint32_t base    = model->vertex_count + model->lod_vertex_count;
	const uint32_t corners = model->index_count;
	/* Each corner adds at most one copy. */
	const size_t capacity = (size_t)base + corners;
	uint32_t*    uvs      = malloc(capacity * sizeof *uvs);
	/* The copies of a vertex form a chain from the vertex: its next copy,
	 * or NO_VERTEX. */
	uint32_t* next    = malloc(capacity * sizeof *next);
	uint32_t* source  = malloc((corners ? corners : 1u) * sizeof *source);
	uint8_t*  used    = calloc(base ? base : 1u, 1);
	uint32_t* indices = malloc((corners ? corners : 1u) * sizeof *indices);
	bool      ok      = uvs && next && source && used && indices;
	uint32_t  count   = base;
	for (uint32_t v = 0; ok && v < base; ++v) {
		uvs[v]  = AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV;
		next[v] = NO_VERTEX;
	}
	for (uint32_t i = 0; ok && i < corners; ++i) {
		const uint32_t vertex = model->indices[i];
		const uint32_t uv     = light->corner_uvs[i];
		if (!used[vertex]) {
			used[vertex] = 1;
			uvs[vertex]  = uv;
			indices[i]   = vertex;
			continue;
		}
		uint32_t copy = vertex;
		while (copy != NO_VERTEX && uvs[copy] != uv)
			copy = next[copy];
		if (copy == NO_VERTEX) {
			copy                = count++;
			uvs[copy]           = uv;
			source[copy - base] = vertex;
			next[copy]          = next[vertex];
			next[vertex]        = copy;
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
	geometry->vertices     = vertices;
	geometry->vertex_count = count;
	geometry->indices      = indices;
	*out_uvs               = uvs;
	return true;
}

AeronEmissiveLightSet* AeronEmissiveLightSet_Create(AeronCommandBuffer* cmd, const AeronFlightModel* model,
													const char* name, AeronEmissiveLightGeometry* geometry) {
	memset(geometry, 0, sizeof *geometry);
	const AeronFlightEmissiveLight* light  = model ? model->emissive_light : NULL;
	const AeronGltfModel*           render = model ? &model->render : NULL;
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
		.width      = (int)light->width,
		.height     = (int)light->height,
		.mip_count  = 1,
		.format     = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
		.usage      = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_COMPUTE_STORAGE_WRITE |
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
	AeronEmissiveLightSet* set  = calloc(1, sizeof *set);
	uint32_t*              uvs  = NULL;
	uint16_t*              zero = calloc((size_t)light->width * light->height * 4u, sizeof *zero);
	if (!set || !zero || !build_geometry(render, light, geometry, &uvs)) {
		Aeron_LogWarn("aeron.scene", "%s: out of memory for the emissive light; the model draws without it",
					  name);
		free(set);
		free(zero);
		return NULL;
	}
	char label[512];
	set->width              = light->width;
	set->height             = light->height;
	set->copy_count         = geometry->vertex_count - (uint32_t)base;
	set->lightmap           = Aeron_CreateTexture(&lightmap_desc);
	set->sampler            = Aeron_CreateSampler(&(AeronSamplerDesc) {
		.min_filter = AERON_FILTER_LINEAR,
		.mag_filter = AERON_FILTER_LINEAR,
		.mip_filter = AERON_FILTER_NEAREST,
		.address_u  = AERON_ADDRESS_CLAMP_TO_EDGE,
		.address_v  = AERON_ADDRESS_CLAMP_TO_EDGE,
		.address_w  = AERON_ADDRESS_CLAMP_TO_EDGE,
	});
	const uint32_t uv_bytes = geometry->vertex_count * (uint32_t)sizeof *uvs;
	snprintf(label, sizeof label, "%s.emissive_light.uvs", name);
	set->uvs = Aeron_CreateBuffer(
		&(AeronBufferDesc) { .usage = AERON_BUFFER_USAGE_STORAGE, .size = uv_bytes, .debug_name = label });
	const uint32_t              lightmap_bytes = light->width * light->height * 4u * (uint32_t)sizeof *zero;
	const AeronBufferUploadDesc upload         = { .buffer = set->uvs, .data = uvs, .size = uv_bytes };
	const bool                  ok = set->lightmap && set->sampler && set->uvs &&
									 Aeron_UploadBufferBatchCmd(cmd, &upload, 1) &&
									 Aeron_UploadTextureDataCmd(cmd, &(AeronTextureUploadDesc) {
																		 .texture  = set->lightmap,
																		 .width    = (int)light->width,
																		 .height   = (int)light->height,
																		 .raw_data = zero,
																		 .raw_size = lightmap_bytes,
																	 });
	free(uvs);
	free(zero);
	if (!ok) {
		Aeron_LogWarn("aeron.scene", "%s: the emissive light failed to load; the model draws without it",
					  name);
		AeronEmissiveLightSet_Destroy(set);
		AeronEmissiveLightGeometry_Free(geometry);
		return NULL;
	}
	set->bytes = (uint64_t)lightmap_bytes + uv_bytes;
	return set;
}

void AeronEmissiveLightSet_Destroy(AeronEmissiveLightSet* set) {
	if (!set)
		return;
	Aeron_DestroyTexture(set->lightmap);
	Aeron_DestroySampler(set->sampler);
	Aeron_DestroyBuffer(set->uvs);
	free(set);
}

void AeronEmissiveLightGeometry_Free(AeronEmissiveLightGeometry* geometry) {
	free(geometry->vertices);
	free(geometry->indices);
	memset(geometry, 0, sizeof *geometry);
}
