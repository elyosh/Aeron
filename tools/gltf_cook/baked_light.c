#include "baked_light.h"

#include "cooked_glb.h"
#include "emissive_light.h"
#include "interior_light.h"
#include "light_block.h"
#include "light_pack.h"
#include "ship_light.h"

#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>

bool aeron_gltf_cook_baked_light_extract(const uint8_t* glb, size_t size, const uint64_t key[2],
										 uint8_t** pack, size_t* pack_size, char* error, size_t error_size) {
	Glb g = { 0 };
	int* components = NULL;
	int count = 0, root = 0;
	*pack = NULL;
	*pack_size = 0;
	if (!glb_parse(glb, size, &g) || !glb_uses_flight_extension(g.json) ||
		!glb_flight_hierarchy(g.json, &root, &components, &count)) {
		snprintf(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
		free(components);
		glb_free(&g);
		return false;
	}
	/* The interior light bake marks what it writes with an `interiorLight`
	 * key. */
	const cJSON* cooked = glb_cooked_extension(g.json, root);
	const bool interior_probes =
		cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(cooked, "probeData"),
										 "interiorLight") != NULL;
	const bool other_block = light_block_from_other_bake(cooked, LIGHT_BLOCK_INTERIOR_MARKER);
	const bool ship_block = light_block_is_from(cooked, LIGHT_BLOCK_SHIP_MARKER);
	free(components);
	glb_free(&g);
	if (interior_probes && other_block) {
		snprintf(error, error_size,
				 "the model has the light of two bakes, and a pack holds the light of one");
		return false;
	}
	if (interior_probes)
		return interior_light_extract(glb, size, key, pack, pack_size, error, error_size);
	if (ship_block)
		return ship_light_extract(glb, size, key, pack, pack_size, error, error_size);
	return aeron_gltf_cook_emissive_light_extract(glb, size, key, pack, pack_size, error, error_size);
}

bool aeron_gltf_cook_baked_light_attach(const uint8_t* glb, size_t size, const uint8_t* pack_bytes,
										size_t pack_size, const uint64_t* key, uint8_t** out,
										size_t* out_size, bool* has_light, char* error, size_t error_size) {
	LightPack pack;
	*out = NULL;
	*out_size = 0;
	*has_light = false;
	if (!light_pack_read(pack_bytes, pack_size, key, &pack, error, error_size))
		return false;
	if (pack.flags & LIGHT_PACK_NO_LIGHT)
		return true;
	/* Only the interior light bake writes probes, and the ship light bake's
	 * block has its own part id. */
	if (light_pack_find(&pack, LIGHT_PACK_PROBES_JSON))
		*has_light =
			interior_light_attach(glb, size, pack_bytes, pack_size, key, out, out_size, error, error_size);
	else if (light_pack_find(&pack, LIGHT_PACK_SHIP_LIGHT_BLOCK))
		*has_light = ship_light_write(glb, size, &(ShipLightPack) { pack_bytes, pack_size }, 1, out, out_size,
									  error, error_size);
	else
		*has_light = aeron_gltf_cook_emissive_light_attach(glb, size, pack_bytes, pack_size, key, out,
														   out_size, error, error_size);
	return *has_light;
}
