#include "light_block.h"

#include "light_pack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Every marker that a bake writes. The cockpit bake writes none, so its
 * blocks are the ones with none of these. */
static const char* const kMarkers[] = { LIGHT_BLOCK_INTERIOR_MARKER, LIGHT_BLOCK_SHIP_MARKER };

/* Tells whether the bake of `marker` wrote the block of `reference`. */
static bool block_is_from(const cJSON* reference, const char* marker) {
	if (marker)
		return cJSON_GetObjectItemCaseSensitive(reference, marker) != NULL;
	for (size_t i = 0; i < sizeof kMarkers / sizeof *kMarkers; ++i)
		if (cJSON_GetObjectItemCaseSensitive(reference, kMarkers[i]))
			return false;
	return true;
}

bool light_block_is_from(const cJSON* cooked, const char* marker) {
	const cJSON* reference = cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_KEY);
	return reference && block_is_from(reference, marker);
}

bool light_block_from_other_bake(const cJSON* cooked, const char* marker) {
	const cJSON* reference = cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_KEY);
	return reference && !block_is_from(reference, marker);
}

/* Removes a block's bytes when they are at the end of the file. */
static void drop_view(Glb* glb, const cJSON* reference) {
	const cJSON* view = cJSON_GetObjectItemCaseSensitive(reference, "bufferView");
	if (cJSON_IsNumber(view))
		glb_drop_last_view(glb, view->valueint);
}

bool light_block_drop(Glb* glb, cJSON* cooked, const char* marker) {
	const cJSON* reference = cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_KEY);
	if (!reference || !block_is_from(reference, marker))
		return false;
	if (marker && strcmp(marker, LIGHT_BLOCK_SHIP_MARKER) == 0) {
		/* Start with the last block, because only the bytes at the end of the
		 * file can be removed. */
		const cJSON* looks = cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_SHIP_LOOKS);
		for (int i = cJSON_GetArraySize(looks); i-- > 0;)
			drop_view(glb, cJSON_GetArrayItem(looks, i));
		cJSON_DeleteItemFromObjectCaseSensitive(cooked, LIGHT_BLOCK_SHIP_LOOKS);
	}
	drop_view(glb, reference);
	cJSON_DeleteItemFromObjectCaseSensitive(cooked, LIGHT_BLOCK_KEY);
	return true;
}

bool light_block_remove(const uint8_t* glb, size_t size, const char* marker, uint8_t** out, size_t* out_size,
						bool* removed, char* error, size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int count = 0, root = 0;
	*out = NULL;
	*out_size = 0;
	*removed = false;
	bool ok = glb_parse(glb, size, &g) && glb_uses_flight_extension(g.json) &&
			  glb_flight_hierarchy(g.json, &root, &components, &count);
	if (!ok) {
		snprintf(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
	} else {
		*removed = light_block_drop(&g, glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION),
									marker);
		/* The output must be the same whether the model was already baked or
		 * not, because ship_light_input_hash computes the bake's key from
		 * it. Removing a block sets the buffer's length to the size of the
		 * binary chunk, which can be up to 3 bytes more than the length
		 * that the cooker wrote. So set it for a model without a block
		 * too. */
		cJSON* buffer = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(g.json, "buffers"), 0);
		if (g.bin && buffer && !cJSON_GetObjectItemCaseSensitive(buffer, "uri")) {
			cJSON_DeleteItemFromObjectCaseSensitive(buffer, "byteLength");
			ok = cJSON_AddNumberToObject(buffer, "byteLength", (double)g.bin_size) != NULL;
		}
		ok = ok && glb_serialize(&g, out, out_size);
		if (!ok)
			snprintf(error, error_size, "out of memory");
	}
	free(components);
	glb_free(&g);
	return ok;
}

const char* light_block_add(Glb* glb, int root, const LightBlockKind* kind, const uint8_t* block,
							size_t block_size, uint64_t mesh_hash, uint8_t** out, size_t* out_size) {
	*out = NULL;
	*out_size = 0;
	cJSON* cooked = glb_cooked_extension(glb->json, root);
	if (cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_KEY))
		return "the model already has a light block";
	uint32_t view = 0;
	if (!glb_append_view(glb, block, block_size, &view) ||
		!glb_add_reference(cooked, LIGHT_BLOCK_KEY, "meshHash", view, mesh_hash) ||
		(kind->marker && !cJSON_AddNumberToObject(cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_KEY),
												  kind->marker, kind->marker_version)) ||
		!glb_serialize(glb, out, out_size))
		return "out of memory";
	AeronFlightModel model;
	const char* problem = NULL;
	if (!Aeron_FlightModelBuildMemory(*out, *out_size, kind->name, &model)) {
		problem = "the model doesn't load with its block";
	} else {
		if (!model.emissive_light)
			problem = "the model loads without its block";
		else if (kind->needs_probes && !model.probes)
			problem = "the block needs the model's probes, and the model has none";
		Aeron_FlightModelFree(&model);
	}
	if (problem) {
		free(*out);
		*out = NULL;
		*out_size = 0;
	}
	return problem;
}

AeronFaceBvhGeometry light_block_render_geometry(const AeronFlightModel* model) {
	const AeronGltfModel* render = &model->render;
	return (AeronFaceBvhGeometry) {
		.positions = render->vertex_count ? render->vertices[0].pos : NULL,
		.position_stride = sizeof *render->vertices,
		.position_count = render->vertex_count,
		.triangles = render->indices,
		.triangle_stride = 3 * sizeof *render->indices,
		.triangle_count = render->index_count / 3,
	};
}

bool light_block_extract(const uint8_t* glb, size_t size, const LightBlockKind* kind, const uint64_t key[2],
						 uint8_t** pack, size_t* pack_size, char* error, size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int count = 0;
	int root = 0;
	bool ok = false;
	*pack = NULL;
	*pack_size = 0;
	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &count)) {
		snprintf(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
		goto done;
	}
	const cJSON* cooked = glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	const cJSON* reference = cJSON_GetObjectItemCaseSensitive(cooked, LIGHT_BLOCK_KEY);
	LightPackPart block = { kind->pack_part, NULL, 0 };
	if (light_block_from_other_bake(cooked, kind->marker)) {
		snprintf(error, error_size, "the model's light block comes from another bake than the %s bake",
				 kind->name);
		goto done;
	}
	if (reference && !glb_view_bytes(&g, cJSON_GetObjectItemCaseSensitive(reference, "bufferView"),
									 &block.bytes, &block.size)) {
		snprintf(error, error_size, "the model's light block isn't inside the file");
		goto done;
	}
	ok = light_pack_write(key, reference ? 0 : LIGHT_PACK_NO_LIGHT, &block, reference ? 1 : 0, pack,
						  pack_size);
	if (!ok)
		snprintf(error, error_size, "out of memory");

done:
	free(components);
	glb_free(&g);
	return ok;
}

bool light_block_attach(const uint8_t* glb, size_t size, const LightBlockKind* kind,
						const uint8_t* pack_bytes, size_t pack_size, const uint64_t* key, uint8_t** out,
						size_t* out_size, char* error, size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int count = 0;
	int root = 0;
	uint8_t* stripped = NULL;
	size_t stripped_size = 0;
	AeronFlightModel model;
	LightPack pack;
	bool ok = false;
	*out = NULL;
	*out_size = 0;
	if (!light_pack_read(pack_bytes, pack_size, key, &pack, error, error_size))
		return false;
	const LightPackPart* block = light_pack_find(&pack, kind->pack_part);
	if (pack.part_count != 1u || !block) {
		snprintf(error, error_size, "the pack doesn't come from the %s bake", kind->name);
		return false;
	}
	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &count)) {
		snprintf(error, error_size, "the model isn't a cooked AERON_flight_model GLB");
		goto done;
	}
	cJSON* cooked = glb_root_extension(g.json, root, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
	if (light_block_from_other_bake(cooked, kind->marker)) {
		snprintf(error, error_size, "the model already has the light block of another bake");
		goto done;
	}
	/* The mesh hash comes from the model without its old block, as it does
	 * in the bake. */
	light_block_drop(&g, cooked, kind->marker);
	if (!glb_serialize(&g, &stripped, &stripped_size)) {
		snprintf(error, error_size, "out of memory");
		goto done;
	}
	if (!glb_load_uncooked(stripped, stripped_size, &model)) {
		snprintf(error, error_size, "the model doesn't load");
		goto done;
	}
	const AeronFaceBvhGeometry geometry = light_block_render_geometry(&model);
	const uint64_t mesh_hash = AeronFaceBvh_MeshHash(&geometry);
	Aeron_FlightModelFree(&model);
	const char* problem =
		light_block_add(&g, root, kind, block->bytes, block->size, mesh_hash, out, out_size);
	if (problem) {
		snprintf(error, error_size, "the pack's light doesn't fit the model: %s", problem);
		goto done;
	}
	ok = true;

done:
	free(stripped);
	free(components);
	glb_free(&g);
	return ok;
}
