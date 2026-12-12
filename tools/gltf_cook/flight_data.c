/*
 * aeron_gltf_cook — cooked AERON_flight_model data, stored in each node's
 * AERON_flight_model_cooked object.
 *
 * Runs on the cooked GLB. For each component it writes `simulationData` (the
 * face BVH and the 256-entry farthest-point vertex sample over the simulation
 * topology). For the model root it writes `renderData` (a box-only BVH over
 * the merged render triangles), `lodData` (the generated levels of detail)
 * unless the root's `lods.generate` is false, and, when given a probes
 * bake, `probeData` (the bake layout and its two KTX2 images). The probe authoring fields are
 * only input to the bake, so they are removed. The data is appended to the
 * GLB's binary chunk as new buffer views, and existing references are
 * replaced. The result is reloaded and verified exactly as a game loads it.
 */

#include "flight_data.h"
#include "cooked_glb.h"
#include "lod_generate.h"

#include "aeron/asset/flight_model.h"
#include "aeron/asset/opt_sim_model.h"
#include "aeron/collision/face_bvh.h"
#include "cJSON.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool cook_error(char* error, size_t error_size, const char* message) {
	if (error && error_size)
		snprintf(error, error_size, "%s", message);
	return false;
}

/* ===== Flight-model hierarchy ======================================== */

/* Removes the reflection probes and the light grid. They are only input to
 * the bake, and a cooked file uses `probeData` instead. The reflection plane
 * is kept because the game reads it. */
static void strip_probe_authoring(cJSON* json) {
	cJSON* node = NULL;
	cJSON_ArrayForEach(node, cJSON_GetObjectItemCaseSensitive(json, "nodes")) {
		cJSON* extension = cJSON_GetObjectItemCaseSensitive(
			cJSON_GetObjectItemCaseSensitive(node, "extensions"), AERON_FLIGHT_MODEL_EXTENSION);
		cJSON_DeleteItemFromObjectCaseSensitive(extension, "reflectionProbes");
		cJSON_DeleteItemFromObjectCaseSensitive(extension, "lightGrid");
	}
}

/* Removes the nodes' cooked data, so that cooking a cooked file writes it
 * again. */
static void strip_cooked_references(cJSON* json) {
	cJSON* nodes = cJSON_GetObjectItemCaseSensitive(json, "nodes");
	cJSON* node = NULL;
	cJSON_ArrayForEach(node, nodes) {
		cJSON* extensions = cJSON_GetObjectItemCaseSensitive(node, "extensions");
		cJSON_DeleteItemFromObjectCaseSensitive(extensions, AERON_FLIGHT_MODEL_COOKED_EXTENSION);
		if (extensions && !extensions->child)
			cJSON_DeleteItemFromObjectCaseSensitive(node, "extensions");
	}
}

/* ===== Cooked data =================================================== */

static bool read_file(const char* dir, const char* name, uint8_t** bytes, size_t* size) {
	char path[2048];
	snprintf(path, sizeof path, "%s/%s", dir, name);
	FILE* file = fopen(path, "rb");
	*bytes = NULL;
	if (!file)
		return false;
	long length = -1;
	if (fseek(file, 0, SEEK_END) == 0)
		length = ftell(file);
	rewind(file);
	*bytes = length > 0 ? malloc((size_t)length) : NULL;
	const bool ok = *bytes && fread(*bytes, 1, (size_t)length, file) == (size_t)length;
	fclose(file);
	if (!ok) {
		free(*bytes);
		*bytes = NULL;
		return false;
	}
	*size = (size_t)length;
	return true;
}

/* Adds a probes bake to the root extension as `probeData`: its layout (the
 * text of bake.json) and its two images (probes.ktx2 and grid.ktx2). The
 * layout is checked against the images, and the images are appended as
 * buffer views. `source` names the bake in error messages. With
 * `interior_light` above 0, probeData gets an `interiorLight` key with that
 * version, which marks a bake of the interior light. */
static bool add_probe_bytes(Glb* glb, cJSON* extension, const char* source, const uint8_t* const bytes[3],
							const size_t sizes[3], int interior_light, char* error, size_t error_size) {
	AeronFlightProbes probes;
	cJSON* probe_data = NULL;
	uint32_t views[2];
	bool ok = extension != NULL;
	memset(&probes, 0, sizeof probes);
	if (ok) {
		char detail[256];
		ok = Aeron_FlightProbesBuild((const char*)bytes[0], sizes[0], bytes[1], sizes[1], bytes[2], sizes[2],
									 &probes, detail, sizeof detail);
		if (!ok) {
			char message[2400];
			snprintf(message, sizeof message, "probes bake %s: %s", source, detail);
			cook_error(error, error_size, message);
		}
	}
	if (ok) {
		probe_data = cJSON_ParseWithLength((const char*)bytes[0], sizes[0]);
		ok = probe_data && glb_append_view(glb, bytes[1], sizes[1], &views[0]) &&
			 glb_append_view(glb, bytes[2], sizes[2], &views[1]);
		if (ok) {
			cJSON_DeleteItemFromObjectCaseSensitive(probe_data, "version");
			cJSON_DeleteItemFromObjectCaseSensitive(probe_data, "cubes");
			cJSON_DeleteItemFromObjectCaseSensitive(probe_data, "grid");
			cJSON_DeleteItemFromObjectCaseSensitive(probe_data, "interiorLight");
			cJSON_AddNumberToObject(probe_data, "version", 1);
			cJSON_AddNumberToObject(probe_data, "cubes", views[0]);
			cJSON_AddNumberToObject(probe_data, "grid", views[1]);
			if (interior_light > 0)
				cJSON_AddNumberToObject(probe_data, "interiorLight", interior_light);
			cJSON_AddItemToObject(extension, "probeData", probe_data);
			probe_data = NULL;
		} else {
			cook_error(error, error_size, "adding the probes failed");
		}
	}
	cJSON_Delete(probe_data);
	Aeron_FlightProbesFree(&probes);
	return ok;
}

/* Adds the probes bake in `dir` to the root extension as `probeData`. */
static bool add_probes(Glb* glb, cJSON* extension, const char* dir, char* error, size_t error_size) {
	static const char* const names[3] = { "bake.json", "probes.ktx2", "grid.ktx2" };
	uint8_t* bytes[3] = { NULL, NULL, NULL };
	size_t sizes[3] = { 0, 0, 0 };
	bool ok = true;
	for (int i = 0; ok && i < 3; ++i)
		if (!read_file(dir, names[i], &bytes[i], &sizes[i])) {
			char message[2304];
			snprintf(message, sizeof message, "cannot read %s/%s", dir, names[i]);
			ok = cook_error(error, error_size, message);
		}
	ok =
		ok && add_probe_bytes(glb, extension, dir, (const uint8_t* const*)bytes, sizes, 0, error, error_size);
	for (int i = 0; i < 3; ++i)
		free(bytes[i]);
	return ok;
}

static bool cook_component(const AeronFlightComponent* component, uint8_t** bytes, size_t* size,
						   uint64_t* hash) {
	const AeronFlightTopology* topology = &component->topology;
	uint32_t* remap = malloc((size_t)topology->position_count * sizeof *remap);
	uint32_t* unique = malloc((size_t)topology->position_count * sizeof *unique);
	uint32_t sample[AERON_FACE_BVH_SAMPLE_MAX];
	AeronFaceBvh* bvh = NULL;
	bool ok = false;
	if (!remap || !unique)
		goto done;
	const uint32_t unique_count = Aeron_FlightTopologyDeduplicate(topology, remap, unique);
	const uint32_t sample_count = unique_count ? Aeron_FlightTopologySample(topology, unique, unique_count,
																			AERON_FACE_BVH_SAMPLE_MAX, sample)
											   : UINT32_MAX;
	if (sample_count == UINT32_MAX)
		goto done;
	const AeronFaceBvhGeometry geometry = {
		.positions = &topology->positions[0].x,
		.position_stride = sizeof *topology->positions,
		.position_count = topology->position_count,
		.triangles = topology->faces[0].indices,
		.triangle_stride = sizeof *topology->faces,
		.triangle_count = topology->face_count,
		.normals = &topology->faces[0].normal.x,
		.normal_stride = sizeof *topology->faces,
	};
	bvh = AeronFaceBvh_Build(&geometry);
	ok = bvh && AeronFaceBvh_WriteCooked(bvh, unique_count, sample, sample_count, bytes, size);
	*hash = AeronFaceBvh_TopologyHash(&geometry);
done:
	AeronFaceBvh_Free(bvh);
	free(remap);
	free(unique);
	return ok;
}

/* False when the model root's AERON_flight_model sets `lods.generate` to
 * false. */
static bool lods_wanted(cJSON* json, int root) {
	const cJSON* node = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(json, "nodes"), root);
	const cJSON* extensions = cJSON_GetObjectItemCaseSensitive(node, "extensions");
	const cJSON* extension = cJSON_GetObjectItemCaseSensitive(extensions, AERON_FLIGHT_MODEL_EXTENSION);
	const cJSON* lods = cJSON_GetObjectItemCaseSensitive(extension, "lods");
	return !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(lods, "generate"));
}

/* An added vertex in lodData: source, primitive, uv[2], normal[3],
 * tangent[4]. */
#define LOD_ADDED_VERTEX_SIZE 44

static void put_u32(uint8_t* p, uint32_t value) {
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
	p[2] = (uint8_t)(value >> 16);
	p[3] = (uint8_t)(value >> 24);
}

static void put_float(uint8_t* p, float value) {
	uint32_t bits;
	memcpy(&bits, &value, sizeof bits);
	put_u32(p, bits);
}

/* Writes the generated levels in the lodData layout
 * (tools/extensions/AERON_flight_model_cooked/README.md). An added vertex
 * is stored as the level 0 vertex whose position it has, with the fields
 * the generator sets: its primitive, UV, normal and tangent. */
static bool cook_lods(const AeronGltfModel* render, const AeronLodLevel* levels, int count, uint8_t** bytes,
					  size_t* size) {
	size_t total = 16 + (size_t)count * 36;
	for (int l = 0; l < count; l++)
		total += 4 * (size_t)levels[l].index_count + LOD_ADDED_VERTEX_SIZE * (size_t)levels[l].vertex_count;
	uint8_t* p = malloc(total);
	if (!p)
		return false;
	memcpy(p, "ALOD", 4);
	put_u32(p + 4, 1);
	put_u32(p + 8, (uint32_t)count);
	put_u32(p + 12, render->vertex_count);
	for (int l = 0; l < count; l++) {
		uint8_t* h = p + 16 + (size_t)l * 36;
		put_float(h, levels[l].error);
		put_u32(h + 4, levels[l].index_count);
		for (int k = 0; k < 6; k++)
			put_u32(h + 8 + 4 * (size_t)k, levels[l].ranges[k]);
		put_u32(h + 32, levels[l].vertex_count);
	}
	uint8_t* q = p + 16 + (size_t)count * 36;
	for (int l = 0; l < count; l++) {
		for (uint32_t i = 0; i < levels[l].index_count; i++, q += 4)
			put_u32(q, levels[l].indices[i]);
		for (uint32_t a = 0; a < levels[l].vertex_count; a++, q += LOD_ADDED_VERTEX_SIZE) {
			const AeronGltfVertex* v = &levels[l].vertices[a];
			put_u32(q, levels[l].vertex_sources[a]);
			put_u32(q + 4, v->prim_id);
			put_float(q + 8, v->uv[0]);
			put_float(q + 12, v->uv[1]);
			for (int k = 0; k < 3; k++)
				put_float(q + 16 + 4 * (size_t)k, v->normal[k]);
			for (int k = 0; k < 4; k++)
				put_float(q + 28 + 4 * (size_t)k, v->tangent[k]);
		}
	}
	*bytes = p;
	*size = total;
	return true;
}

static bool cook_render(const AeronGltfModel* render, uint8_t** bytes, size_t* size, uint64_t* hash) {
	const AeronFaceBvhGeometry geometry = {
		.positions = render->vertices[0].pos,
		.position_stride = sizeof *render->vertices,
		.position_count = render->vertex_count,
		.triangles = render->indices,
		.triangle_stride = 3 * sizeof *render->indices,
		.triangle_count = render->index_count / 3,
	};
	AeronFaceBvh* bvh = AeronFaceBvh_BuildBoxes(&geometry);
	const bool ok = bvh && AeronFaceBvh_WriteCooked(bvh, render->vertex_count, NULL, 0, bytes, size);
	*hash = AeronFaceBvh_MeshHash(&geometry);
	AeronFaceBvh_Free(bvh);
	return ok;
}

/* Loads the result the way a game does; every BVH must come from cooked
 * data. */
static bool verify(const uint8_t* bytes, size_t size, bool expect_render_data, bool expect_probes,
				   uint32_t expect_lods, char* error, size_t error_size) {
	AeronFlightModel model;
	if (!Aeron_FlightModelBuildMemory(bytes, size, "cooked flight data", &model))
		return cook_error(error, error_size, "cooked GLB failed to load");
	AeronOptSimModel sim;
	const AeronOptSimOptions options = { 0, AERON_OPT_TRAILING_BOX_GEOMETRY };
	char detail[256];
	bool ok = Aeron_OptSimModelBuild(&model, &options, &sim, detail, sizeof detail);
	if (!ok)
		cook_error(error, error_size, detail);
	for (uint32_t index = 0; ok && index < sim.mesh_count; ++index)
		if (sim.meshes[index].face_count && !sim.meshes[index].bvh_cooked)
			ok = cook_error(error, error_size, "a component still loads without cooked simulation data");
	if (ok && expect_render_data && (!model.has_render_data || !model.render_bvh))
		ok = cook_error(error, error_size, "the model still loads without cooked render data");
	if (ok && expect_probes && !model.probes)
		ok = cook_error(error, error_size, "the model loads without its probes");
	if (ok && model.render.lod_count != expect_lods)
		ok = cook_error(error, error_size, "the model loads without its levels of detail");
	if (sim.meshes)
		Aeron_OptSimModelFree(&sim);
	Aeron_FlightModelFree(&model);
	return ok;
}

bool aeron_gltf_cook_flight_data(const uint8_t* in, size_t in_size, const char* probes_dir,
								 const uint64_t* source_hash, uint8_t** out, size_t* out_size, bool* applied,
								 char* error, size_t error_size) {
	Glb glb = { 0 };
	int* components = NULL;
	uint8_t* stripped = NULL;
	size_t stripped_size = 0;
	AeronFlightModel model;
	bool have_model = false;
	bool ok = false;
	*applied = false;
	if (!glb_parse(in, in_size, &glb))
		return cook_error(error, error_size, "output is not a valid GLB");
	if (!glb_uses_flight_extension(glb.json)) {
		glb_free(&glb);
		return probes_dir ? cook_error(error, error_size, "--probes needs an AERON_flight_model asset")
						  : true;
	}
	/* Drop stale references before loading: re-cooking a cooked asset carries
	 * old bufferView indices through. */
	strip_cooked_references(glb.json);
	if (!glb_serialize(&glb, &stripped, &stripped_size)) {
		cook_error(error, error_size, "out of memory serializing GLB");
		goto done;
	}
	if (!glb_load_uncooked(stripped, stripped_size, &model)) {
		cook_error(error, error_size, "cooked GLB has an invalid AERON_flight_model contract");
		goto done;
	}
	have_model = true;
	int root = 0, component_count = 0;
	if (!glb_flight_hierarchy(glb.json, &root, &components, &component_count) ||
		(uint32_t)component_count != model.component_count) {
		cook_error(error, error_size, "flight-model hierarchy does not match the loaded model");
		goto done;
	}
	for (int index = 0; index < component_count; ++index) {
		uint8_t* bytes = NULL;
		size_t size = 0;
		uint64_t hash = 0;
		uint32_t view = 0;
		/* A component without collision faces has no BVH to cook. */
		if (!model.components[index].topology.face_count)
			continue;
		const bool added = cook_component(&model.components[index], &bytes, &size, &hash) &&
						   glb_append_view(&glb, bytes, size, &view) &&
						   glb_add_reference(glb_cooked_extension(glb.json, components[index]),
											 "simulationData", "topologyHash", view, hash);
		free(bytes);
		if (!added) {
			cook_error(error, error_size, "cooking simulation data failed");
			goto done;
		}
	}
	const bool has_render = model.render.vertex_count && model.render.index_count >= 3;
	uint64_t mesh_hash = 0;
	if (has_render) {
		uint8_t* bytes = NULL;
		size_t size = 0;
		uint32_t view = 0;
		cJSON* cooked = glb_cooked_extension(glb.json, root);
		const bool added = cook_render(&model.render, &bytes, &size, &mesh_hash) &&
						   glb_append_view(&glb, bytes, size, &view) &&
						   glb_add_reference(cooked, "renderData", "meshHash", view, mesh_hash);
		free(bytes);
		if (!added) {
			cook_error(error, error_size, "cooking render data failed");
			goto done;
		}
	}
	int lod_count = 0;
	if (has_render && lods_wanted(glb.json, root)) {
		AeronLodLevel levels[AERON_LOD_MAX_GENERATED];
		const AeronLodGenerateOptions options = aeron_lod_default_options();
		lod_count = aeron_lod_generate(&model.render, &options, levels);
		if (lod_count < 0) {
			cook_error(error, error_size, "out of memory generating levels of detail");
			goto done;
		}
		uint8_t* bytes = NULL;
		size_t size = 0;
		uint32_t view = 0;
		cJSON* cooked = glb_cooked_extension(glb.json, root);
		const bool added =
			lod_count == 0 || (cook_lods(&model.render, levels, lod_count, &bytes, &size) &&
							   glb_append_view(&glb, bytes, size, &view) &&
							   glb_add_reference(cooked, "lodData", "meshHash", view, mesh_hash));
		free(bytes);
		for (int l = 0; l < lod_count; l++)
			aeron_lod_level_free(&levels[l]);
		if (!added) {
			cook_error(error, error_size, "cooking levels of detail failed");
			goto done;
		}
	}
	if (probes_dir && !add_probes(&glb, glb_cooked_extension(glb.json, root), probes_dir, error, error_size))
		goto done;
	if (source_hash && !glb_set_source_hash(glb.json, root, source_hash)) {
		cook_error(error, error_size, "out of memory adding the source hash");
		goto done;
	}
	strip_probe_authoring(glb.json);
	if (!glb_serialize(&glb, out, out_size)) {
		cook_error(error, error_size, "out of memory serializing GLB");
		goto done;
	}
	if (!verify(*out, *out_size, has_render, probes_dir != NULL, (uint32_t)lod_count, error, error_size)) {
		free(*out);
		*out = NULL;
		goto done;
	}
	*applied = true;
	ok = true;
done:
	if (have_model)
		Aeron_FlightModelFree(&model);
	free(components);
	free(stripped);
	glb_free(&glb);
	return ok;
}

/* ===== Probes from memory ============================================ */

/* Removes buffer view `view` and its bytes when it is the last view and
 * ends the binary chunk, as after an earlier bake. The chunk can end with up
 * to 3 bytes of padding after it. Returns false when it isn't the last. */
static bool drop_last_view(Glb* glb, int view) {
	cJSON* views = cJSON_GetObjectItemCaseSensitive(glb->json, "bufferViews");
	if (view != cJSON_GetArraySize(views) - 1)
		return false;
	const cJSON* last = cJSON_GetArrayItem(views, view);
	const cJSON* offset = cJSON_GetObjectItemCaseSensitive(last, "byteOffset");
	const cJSON* length = cJSON_GetObjectItemCaseSensitive(last, "byteLength");
	const cJSON* buffer_index = cJSON_GetObjectItemCaseSensitive(last, "buffer");
	cJSON* buffer = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(glb->json, "buffers"), 0);
	if (!cJSON_IsNumber(offset) || !cJSON_IsNumber(length) || !buffer ||
		offset->valuedouble + length->valuedouble > (double)glb->bin_size ||
		offset->valuedouble + length->valuedouble + 4.0 <= (double)glb->bin_size ||
		(buffer_index && (!cJSON_IsNumber(buffer_index) || buffer_index->valueint != 0)))
		return false;
	glb->bin_size = (size_t)offset->valuedouble;
	cJSON_DeleteItemFromArray(views, view);
	cJSON_DeleteItemFromObjectCaseSensitive(buffer, "byteLength");
	cJSON_AddNumberToObject(buffer, "byteLength", (double)glb->bin_size);
	return true;
}

/* The root's cooked extension, or NULL when the GLB isn't a flight model. */
static cJSON* cooked_root(Glb* glb) {
	int root = 0, count = 0;
	int* components = NULL;
	cJSON* cooked = NULL;
	if (glb_uses_flight_extension(glb->json) && glb_flight_hierarchy(glb->json, &root, &components, &count))
		cooked = glb_cooked_extension(glb->json, root);
	free(components);
	return cooked;
}

AeronCookedProbes aeron_gltf_cook_probe_source(const uint8_t* bytes, size_t size) {
	Glb glb = { 0 };
	AeronCookedProbes source = AERON_COOKED_PROBES_NONE;
	if (glb_parse(bytes, size, &glb)) {
		const cJSON* probe_data = cJSON_GetObjectItemCaseSensitive(cooked_root(&glb), "probeData");
		if (probe_data)
			source = cJSON_GetObjectItemCaseSensitive(probe_data, "interiorLight")
						 ? AERON_COOKED_PROBES_INTERIOR_LIGHT
						 : AERON_COOKED_PROBES_OTHER;
	}
	glb_free(&glb);
	return source;
}

/* Removes the `probeData` of the root's cooked object `cooked`. Its images
 * go too when they end the file, as after an earlier bake: the grid's view,
 * then the cubes' view. */
static void remove_probes(Glb* glb, cJSON* cooked) {
	const cJSON* old = cJSON_GetObjectItemCaseSensitive(cooked, "probeData");
	const cJSON* cubes = cJSON_GetObjectItemCaseSensitive(old, "cubes");
	const cJSON* grid = cJSON_GetObjectItemCaseSensitive(old, "grid");
	if (cJSON_IsNumber(cubes) && cJSON_IsNumber(grid) && grid->valueint == cubes->valueint + 1 &&
		drop_last_view(glb, grid->valueint))
		drop_last_view(glb, cubes->valueint);
	cJSON_DeleteItemFromObjectCaseSensitive(cooked, "probeData");
}

/* Removes the interior light bake's lightmap from the root's cooked object
 * `cooked`: the `emissiveLightData` with an `interiorLight` key. Its view
 * goes too when it ends the file, as after the bake. Returns false when
 * there is no such lightmap. */
static bool remove_interior_lightmap(Glb* glb, cJSON* cooked) {
	const cJSON* block = cJSON_GetObjectItemCaseSensitive(cooked, "emissiveLightData");
	const cJSON* view = cJSON_GetObjectItemCaseSensitive(block, "bufferView");
	if (!cJSON_GetObjectItemCaseSensitive(block, "interiorLight"))
		return false;
	if (cJSON_IsNumber(view))
		drop_last_view(glb, view->valueint);
	cJSON_DeleteItemFromObjectCaseSensitive(cooked, "emissiveLightData");
	return true;
}

/* Sets the model root's `reflectionPlane` to `plane`, or removes it when
 * `plane` is NULL. The file holds the plane in glTF axes, its size along
 * glTF x and z (build_model_reflection_plane in flight_model.c). */
static bool set_reflection_plane(Glb* glb, const AeronFlightReflectionPlane* plane) {
	int root = 0, count = 0;
	int* components = NULL;
	const bool found = glb_flight_hierarchy(glb->json, &root, &components, &count);
	free(components);
	if (!found)
		return false;
	cJSON* node = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(glb->json, "nodes"), root);
	cJSON* extensions = cJSON_GetObjectItemCaseSensitive(node, "extensions");
	cJSON* extension = cJSON_GetObjectItemCaseSensitive(extensions, AERON_FLIGHT_MODEL_EXTENSION);
	cJSON_DeleteItemFromObjectCaseSensitive(extension, "reflectionPlane");
	if (!plane)
		return true;
	if (!extensions)
		extensions = cJSON_AddObjectToObject(node, "extensions");
	if (!extension)
		extension = cJSON_AddObjectToObject(extensions, AERON_FLIGHT_MODEL_EXTENSION);
	cJSON* item = cJSON_AddObjectToObject(extension, "reflectionPlane");
	/* The model's (x, y, z) is glTF's (-x, z, -y). The values are rounded
	 * to the millimetre. */
	const double position[3] = { -round(1000.0 * plane->center[0]) / 1000.0,
								 round(1000.0 * plane->center[2]) / 1000.0,
								 -round(1000.0 * plane->center[1]) / 1000.0 };
	const double size[2] = { round(1000.0 * plane->size[0]) / 1000.0,
							 round(1000.0 * plane->size[1]) / 1000.0 };
	return item && cJSON_AddItemToObject(item, "position", cJSON_CreateDoubleArray(position, 3)) &&
		   cJSON_AddItemToObject(item, "size", cJSON_CreateDoubleArray(size, 2)) &&
		   cJSON_AddNumberToObject(item, "distance", round(1000.0 * plane->distance) / 1000.0);
}

bool aeron_gltf_cook_reflection_plane(const uint8_t* in, size_t in_size, AeronFlightReflectionPlane* plane,
									  bool* has_plane, char* error, size_t error_size) {
	Glb glb = { 0 };
	int root = 0, count = 0;
	int* components = NULL;
	*has_plane = false;
	memset(plane, 0, sizeof *plane);
	if (!glb_parse(in, in_size, &glb) || !glb_flight_hierarchy(glb.json, &root, &components, &count)) {
		free(components);
		glb_free(&glb);
		return cook_error(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
	}
	free(components);
	const cJSON* node = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(glb.json, "nodes"), root);
	const cJSON* item = cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(node, "extensions"),
										 AERON_FLIGHT_MODEL_EXTENSION),
		"reflectionPlane");
	bool ok = true;
	if (item) {
		const cJSON* position = cJSON_GetObjectItemCaseSensitive(item, "position");
		const cJSON* size = cJSON_GetObjectItemCaseSensitive(item, "size");
		const cJSON* distance = cJSON_GetObjectItemCaseSensitive(item, "distance");
		double p[3] = { 0 }, s[2] = { 0 };
		ok = cJSON_GetArraySize(position) == 3 && cJSON_GetArraySize(size) == 2 && cJSON_IsNumber(distance);
		for (int i = 0; ok && i < 3; ++i) {
			const cJSON* value = cJSON_GetArrayItem(position, i);
			ok = cJSON_IsNumber(value);
			p[i] = ok ? value->valuedouble : 0.0;
		}
		for (int i = 0; ok && i < 2; ++i) {
			const cJSON* value = cJSON_GetArrayItem(size, i);
			ok = cJSON_IsNumber(value);
			s[i] = ok ? value->valuedouble : 0.0;
		}
		if (ok) {
			/* glTF's (x, y, z) is the model's (-x, -z, y): the opposite of
			 * set_reflection_plane. */
			plane->center[0] = (float)-p[0];
			plane->center[1] = (float)-p[2];
			plane->center[2] = (float)p[1];
			plane->size[0] = (float)s[0];
			plane->size[1] = (float)s[1];
			plane->distance = (float)distance->valuedouble;
			*has_plane = true;
		} else {
			cook_error(error, error_size, "the model's reflection plane lacks a value");
		}
	}
	glb_free(&glb);
	return ok;
}

bool aeron_gltf_cook_replace_probes(const uint8_t* in, size_t in_size, const uint8_t* const probe_bytes[3],
									const size_t probe_sizes[3], int interior_light,
									const AeronFlightReflectionPlane* plane, uint8_t** out, size_t* out_size,
									char* error, size_t error_size) {
	Glb glb = { 0 };
	*out = NULL;
	*out_size = 0;
	if (!glb_parse(in, in_size, &glb))
		return cook_error(error, error_size, "the file isn't a valid GLB");
	cJSON* cooked = cooked_root(&glb);
	bool ok = cooked != NULL;
	if (!ok)
		cook_error(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
	if (ok) {
		remove_probes(&glb, cooked);
		ok = add_probe_bytes(&glb, cooked, "in memory", probe_bytes, probe_sizes, interior_light, error,
							 error_size) &&
			 (set_reflection_plane(&glb, plane) || cook_error(error, error_size, "out of memory")) &&
			 (glb_serialize(&glb, out, out_size) || cook_error(error, error_size, "out of memory"));
	}
	if (ok) {
		AeronFlightModel model;
		ok = Aeron_FlightModelBuildMemory(*out, *out_size, "probes", &model);
		if (!ok) {
			cook_error(error, error_size, "the model doesn't load with its probes");
		} else {
			if (!model.probes)
				ok = cook_error(error, error_size, "the model loads without its probes");
			else if (model.has_reflection_plane != (plane != NULL))
				ok = cook_error(error, error_size, "the model doesn't load with the right reflection plane");
			Aeron_FlightModelFree(&model);
		}
	}
	if (!ok) {
		free(*out);
		*out = NULL;
		*out_size = 0;
	}
	glb_free(&glb);
	return ok;
}

bool aeron_gltf_cook_remove_interior_light(const uint8_t* in, size_t in_size, uint8_t** out, size_t* out_size,
										   bool* removed, char* error, size_t error_size) {
	Glb glb = { 0 };
	*out = NULL;
	*out_size = 0;
	*removed = false;
	if (!glb_parse(in, in_size, &glb))
		return cook_error(error, error_size, "the file isn't a valid GLB");
	cJSON* cooked = cooked_root(&glb);
	bool ok = cooked != NULL;
	if (!ok)
		cook_error(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
	/* The lightmap goes first: the bake adds it after the probes. */
	if (ok && remove_interior_lightmap(&glb, cooked))
		*removed = true;
	const cJSON* probe_data = cJSON_GetObjectItemCaseSensitive(cooked, "probeData");
	if (ok && cJSON_GetObjectItemCaseSensitive(probe_data, "interiorLight")) {
		remove_probes(&glb, cooked);
		ok = set_reflection_plane(&glb, NULL) || cook_error(error, error_size, "out of memory");
		*removed = true;
	}
	/* The buffer's length becomes the size of the binary chunk, which is
	 * what removing the images sets. Otherwise the cooker's length, which
	 * can be up to 3 bytes shorter, would remain in a GLB without a bake. */
	cJSON* buffer = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(glb.json, "buffers"), 0);
	if (ok && glb.bin && buffer && !cJSON_GetObjectItemCaseSensitive(buffer, "uri")) {
		cJSON_DeleteItemFromObjectCaseSensitive(buffer, "byteLength");
		ok = cJSON_AddNumberToObject(buffer, "byteLength", (double)glb.bin_size) ||
			 cook_error(error, error_size, "out of memory");
	}
	ok = ok && (glb_serialize(&glb, out, out_size) || cook_error(error, error_size, "out of memory"));
	glb_free(&glb);
	return ok;
}

/* Returns `value` as the double of its shortest decimal text, so that the
 * JSON holds "12.3" and not the float's exact value. */
static double shortest_double(float value) {
	char text[32];
	for (int digits = 1; digits < 9; ++digits) {
		snprintf(text, sizeof text, "%.*g", digits, (double)value);
		if (strtof(text, NULL) == value)
			return strtod(text, NULL);
	}
	return (double)value;
}

bool aeron_gltf_cook_set_probe_intensity(const uint8_t* in, size_t in_size, float intensity, uint8_t** out,
										 size_t* out_size, char* error, size_t error_size) {
	Glb glb = { 0 };
	*out = NULL;
	*out_size = 0;
	if (!glb_parse(in, in_size, &glb))
		return cook_error(error, error_size, "the file isn't a valid GLB");
	cJSON* cooked = cooked_root(&glb);
	bool ok = cooked != NULL;
	if (!ok)
		cook_error(error, error_size, "the file isn't a cooked AERON_flight_model GLB");
	cJSON* probe_data = cJSON_GetObjectItemCaseSensitive(cooked, "probeData");
	cJSON* item = cJSON_GetObjectItemCaseSensitive(probe_data, "intensity");
	if (ok && probe_data && !(cJSON_IsNumber(item) && (float)item->valuedouble == intensity)) {
		if (cJSON_IsNumber(item)) {
			cJSON_SetNumberValue(item, shortest_double(intensity));
		} else {
			cJSON_DeleteItemFromObjectCaseSensitive(probe_data, "intensity");
			ok = cJSON_AddNumberToObject(probe_data, "intensity", shortest_double(intensity)) != NULL;
		}
		ok = (ok && glb_serialize(&glb, out, out_size)) || cook_error(error, error_size, "out of memory");
	}
	glb_free(&glb);
	return ok;
}
