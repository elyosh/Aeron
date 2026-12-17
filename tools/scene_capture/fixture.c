#include "aeron/asset/flight_model.h"
#include "aeron/asset/opt_model.h"
#include "aeron/config_file.h"
#include "aeron/scene/billboard.h"
#include "aeron/scene/environment.h"
#include "aeron/scene/image_cache.h"
#include "aeron/scene/lens_flare.h"
#include "aeron/scene/mesh_overlay.h"
#include "aeron/scene/particles.h"
#include "aeron/scene/probe_set.h"
#include "aeron/scene/sprite_atlas.h"
#include "aeron/scene/view_rig.h"
#include "aeron/scene/volume_effect.h"
#include "capture.h"

#include <SDL3/SDL.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static AeronSceneMesh* create_cube(AeronCommandBuffer* cmd) {
	static const float corners[8][3] = { { -1, -1, -1 }, { 1, -1, -1 }, { 1, 1, -1 }, { -1, 1, -1 },
										 { -1, -1, 1 },  { 1, -1, 1 },  { 1, 1, 1 },  { -1, 1, 1 } };
	static const int faces[6][4] = { { 0, 3, 2, 1 }, { 4, 5, 6, 7 }, { 0, 4, 7, 3 },
									 { 1, 2, 6, 5 }, { 0, 1, 5, 4 }, { 3, 7, 6, 2 } };
	static const float normals[6][3] = { { 0, 0, -1 }, { 0, 0, 1 },  { -1, 0, 0 },
										 { 1, 0, 0 },  { 0, -1, 0 }, { 0, 1, 0 } };
	AeronGltfVertex vertices[24] = { 0 };
	uint32_t indices[36];
	for (int f = 0; f < 6; ++f) {
		for (int v = 0; v < 4; ++v) {
			memcpy(vertices[f * 4 + v].pos, corners[faces[f][v]], sizeof vertices[0].pos);
			memcpy(vertices[f * 4 + v].normal, normals[f], sizeof vertices[0].normal);
			vertices[f * 4 + v].tangent[3] = 1;
		}
		const int triangle[6] = { 0, 1, 2, 0, 2, 3 };
		for (int i = 0; i < 6; ++i)
			indices[f * 6 + i] = (uint32_t)(f * 4 + triangle[i]);
	}
	/* Black base colour and specular factor 0: the cube shows only its
	 * emission, without lighting. add_objects sets each shape's strength in
	 * its mesh table. */
	AeronGltfMaterial material = { .base_color_factor = { 0, 0, 0, 1 },
								   .emissive_factor = { .8f, .8f, .8f },
								   .emissive_strength = 1,
								   .roughness_factor = 1,
								   .double_sided = 1,
								   .specular_factor = 0,
								   .specular_color_factor = { 1, 1, 1 } };
	uint32_t variant = 0;
	AeronFlightModel model = { .render = { .vertices = vertices,
										   .vertex_count = 24,
										   .indices = indices,
										   .index_count = 36,
										   .opaque_index_count = 36,
										   .mask_index_offset = 36,
										   .blend_index_offset = 36,
										   .material_count = 1,
										   .materials = &material,
										   .variant_columns = 1,
										   .total_prim_count = 1,
										   .prim_variant_material = &variant },
							   .bounds = { .min = { -1, -1, -1 }, .max = { 1, 1, 1 } },
							   .max_extent = 2 };
	return AeronScene_MeshCreate(cmd, &model, "capture.cube", NULL);
}

static int create_screen_textures(Fixture* f, AeronCommandBuffer* cmd);
static int load_volume_effects(Fixture* f);
static void add_volume_effects(Fixture* f, AeronScene3D* scene, double time);

/* A model whose game_scene instances give markings values gets one variant
 * index per markings value up to the highest: a used value shows its
 * markings list entry, as the game maps markings, any other the own
 * materials, and only the used variants' textures are loaded. Others get
 * their whole markings list. When an instance of a model has a
 * profile or markings, the mesh loads all the model's looks. */
static AeronSceneMesh* create_mesh(AeronCommandBuffer* cmd, const Fixture* f, int model_index,
								   const AeronFlightModel* model, const char* path) {
	uint32_t light_looks[256];
	uint32_t light_look_count = 0;
	bool used[CAPTURE_MAX_MARKINGS + 1] = { false };
	int highest = -1;
	for (int i = 0; i < f->config.game.instance_count; ++i) {
		const CaptureInstance* in = &f->config.game.instances[i];
		if (in->model == model_index && in->markings >= 0) {
			used[in->markings] = true;
			highest = in->markings > highest ? in->markings : highest;
		}
		if (in->model == model_index && (in->profile[0] || in->markings >= 0) && !light_look_count)
			for (uint32_t look = 1; look < model->light_look_count && look < 256u; ++look)
				light_looks[light_look_count++] = look;
	}
	AeronSceneMeshCreateInfo info = {
		.model = model,
		.debug_name = path,
		.effect_atlas = f->effect_atlas,
		.effect_data = f->effect_data,
		.light_looks = light_looks,
		.light_look_count = light_look_count,
	};
	if (highest < 0)
		return AeronScene_MeshCreateEx(cmd, &info, NULL);
	const AeronGltfModel* render = &model->render;
	uint32_t variants[CAPTURE_MAX_MARKINGS + 1];
	for (int m = 0; m <= highest; ++m)
		variants[m] = used[m] ? Aeron_GltfMarkingsVariant(render, (uint32_t)m) : AERON_GLTF_NO_VARIANT;
	info.variants = &(AeronSceneMeshVariants) { .variants = variants, .count = (uint32_t)highest + 1u };
	return AeronScene_MeshCreateEx(cmd, &info, NULL);
}

/* Makes the mesh tables of the model's instances that have a profile, and
 * chooses the looks of those that have a profile or markings. */
static int apply_profiles(Fixture* f, int model_index, const AeronFlightModel* model, const char* path) {
	const AeronSceneMesh* mesh = f->meshes[model_index].mesh;
	for (int i = 0; i < f->config.game.instance_count; ++i) {
		const CaptureInstance* in = &f->config.game.instances[i];
		const uint32_t markings = in->markings >= 0 ? (uint32_t)in->markings : 0;
		if (in->model != model_index)
			continue;
		if (!in->profile[0]) {
			static const uint32_t none[8];
			if (in->emissive_light && in->markings >= 0)
				f->looks[i] = AeronScene_MeshForLook(mesh, none, markings);
			continue;
		}
		char name[2 * AERON_FLIGHT_TAG_MAX];
		snprintf(name, sizeof name, "hidden_by_profile.%s", in->profile);
		const AeronFlightComponentSet* set = NULL;
		for (uint32_t s = 0; s < model->component_set_count && !set; ++s)
			if (!strcmp(model->component_sets[s].name, name))
				set = &model->component_sets[s];
		AeronSceneMeshTable* table = f->tables[i] = calloc(1, sizeof *table);
		if (!set || !table) {
			Aeron_LogError("scene_capture", "'%s' has no profile '%s'", path, in->profile);
			return 0;
		}
		table->component_count = mesh->row_count;
		for (uint32_t row = 0; row < mesh->row_count; ++row) {
			const bool hidden = row < mesh->component_count && (set->members[row / 32] >> row % 32 & 1u);
			table->rows[row][0][0] = table->rows[row][1][1] = table->rows[row][2][2] = 1.0f;
			table->visibility_packed[row / 4][row % 4] = hidden ? 0.0f : 1.0f;
			table->emissive_packed[row / 4][row % 4] = 1.0f;
		}
		f->looks[i] = in->emissive_light ? AeronScene_MeshForLook(mesh, set->members, markings) : mesh;
	}
	return 1;
}

static int load_models(Fixture* f, AeronCommandBuffer* cmd) {
	/* An environment folder is the resource root. */
	const char* folder = f->config.game.environment_folder;
	AeronVfs* vfs = f->vfs = AeronVfs_Create(
		&(AeronVfsConfig) { .asset_root = f->config.asset_root, .resource_root = folder[0] ? folder : NULL });
	if (!vfs)
		return 0;
	if (f->config.effect_dir[0]) {
		f->effect_atlas = AeronEffectAtlas_Create(vfs, AERON_VFS_ROOT_ASSET, f->config.effect_dir);
		if (!f->effect_atlas)
			return 0;
		f->effect_data = AeronEffectData_Load(f->effect_atlas, cmd);
	}
	int ok = 1;
	for (int i = 0; ok && i < f->config.model_count; ++i) {
		const char* path = f->config.models[i];
		uint8_t* bytes = NULL;
		size_t size = 0;
		/* A cooked .glb loads as a game loads it, without a size limit (skinned
		 * models exceed 100 MiB); anything else is an OPT. */
		const size_t length = strlen(path);
		const bool glb = length > 4 && SDL_strcasecmp(path + length - 4, ".glb") == 0;
		if (!AeronVfs_ReadAll(vfs, AERON_VFS_ROOT_ASSET, path, glb ? 0 : 64u * 1024u * 1024u, &bytes,
							  &size)) {
			Aeron_LogError("scene_capture", "Cannot read model '%s' under '%s'", path, f->config.asset_root);
			ok = 0;
			break;
		}
		AeronFlightModel model = { 0 };
		AeronOptModelError error = { 0 };
		ok = glb ? Aeron_FlightModelBuildMemory(bytes, size, path, &model)
				 : Aeron_OptModelBuildMemory(
					   bytes, size, path,
					   &(AeronOptModelBuildOptions) { .smooth_angle_degrees = 90,
													  .emissive = true,
													  .emissive_strength = f->config.emissive_scale },
					   &model, &error);
		free(bytes);
		if (!ok) {
			Aeron_LogError("scene_capture", "Cannot build model '%s': %s", path,
						   glb ? "invalid cooked GLB" : error.message);
		} else if (!isfinite(model.max_extent) || model.max_extent <= 1e-6f) {
			Aeron_LogError("scene_capture", "OPT '%s' has invalid bounds", path);
			ok = 0;
		} else {
			CaptureMesh* mesh = &f->meshes[i];
			mesh->extent = model.max_extent;
			mesh->center[0] = (model.bounds.min.x + model.bounds.max.x) * .5f;
			mesh->center[1] = (model.bounds.min.y + model.bounds.max.y) * .5f;
			mesh->center[2] = (model.bounds.min.z + model.bounds.max.z) * .5f;
			mesh->mesh = create_mesh(cmd, f, i, &model, path);
			ok = mesh->mesh != NULL && apply_profiles(f, i, &model, path);
		}
		Aeron_FlightModelFree(&model);
	}
	return ok;
}

/* Loads an instance's probes from a bake folder (bake.json and its two
 * images) with `cmd`, with the reflection plane of the instance's model.
 * Logs an error and returns NULL on failure. */
static AeronProbeSet* load_probes(Fixture* f, AeronCommandBuffer* cmd, AeronVfsRoot root, const char* folder,
								  const AeronSceneMesh* mesh) {
	static const char* const names[3] = { "bake.json", "probes.ktx2", "grid.ktx2" };
	uint8_t* bytes[3] = { NULL, NULL, NULL };
	size_t sizes[3] = { 0, 0, 0 };
	char error[256] = "cannot read the bake files";
	bool ok = true;
	for (int i = 0; ok && i < 3; ++i) {
		char path[1100];
		snprintf(path, sizeof path, "%s/%s", folder, names[i]);
		ok = AeronVfs_ReadAll(f->vfs, root, path, 0, &bytes[i], &sizes[i]);
	}
	AeronFlightProbes probes;
	memset(&probes, 0, sizeof probes);
	ok = ok && Aeron_FlightProbesBuild((const char*)bytes[0], sizes[0], bytes[1], sizes[1], bytes[2],
									   sizes[2], &probes, error, sizeof error);
	AeronProbeSet* set =
		ok ? AeronProbeSet_Create(cmd, &probes, mesh->has_reflection_plane ? &mesh->reflection_plane : NULL,
								  folder)
		   : NULL;
	if (!ok)
		Aeron_LogError("scene_capture", "probes %s: %s", folder, error);
	Aeron_FlightProbesFree(&probes);
	for (int i = 0; i < 3; ++i)
		free(bytes[i]);
	return set;
}

/* game_scene.environment: loads the instances' probes bake folders, then
 * parses the manifest's environments and prepares the scene's environment
 * with `cmd`. */
static int prepare_environment(Fixture* f, AeronCommandBuffer* cmd) {
	const CaptureGameScene* game = &f->config.game;
	const AeronVfsRoot root = game->environment_folder[0] ? AERON_VFS_ROOT_RESOURCE : AERON_VFS_ROOT_ASSET;
	f->environment_reference = -1;
	for (int i = 0; i < game->instance_count; ++i)
		if (game->instances[i].probes[0] &&
			!(f->probes[i] = load_probes(f, cmd, root, game->instances[i].probes,
										 f->meshes[game->instances[i].model].mesh)))
			return 0;
	if (!game->environment_manifest[0])
		return 1;
	AeronConfigError error;
	memset(&error, 0, sizeof error);
	if (!AeronConfigFile_LoadYamlEx(f->vfs, root, game->environment_manifest, &f->environment_file, &error) ||
		!AeronEnvironment_ParseDefinitions(
			AeronConfigNode_MapGet(AeronConfigFile_Root(f->environment_file), "environments"),
			&f->environment_definitions, &error)) {
		Aeron_LogError("scene_capture", "game_scene.environment: %s:%d: %s", game->environment_manifest,
					   error.line, error.message);
		return 0;
	}
	/* Scene world (+X right, +Y down, +Z forward) to the cube frame (+X
	 * right, +Y up, -Z forward). */
	f->environment_library = AeronEnvironmentLibrary_Create(&(AeronEnvironmentLibraryDesc) {
		.definitions = f->environment_definitions,
		.vfs = f->vfs,
		.root = root,
		.base_world_to_cube = { 1, 0, 0, 0, -1, 0, 0, 0, -1 },
	});
	if (!f->environment_library)
		return 0;
	AeronEnvironmentReference references[1];
	uint32_t count = 0;
	memset(references, 0, sizeof references);
	if (game->environment_name[0]) {
		f->environment_reference = (int)count;
		snprintf(references[count++].environment, AERON_ENV_NAME_MAX, "%s", game->environment_name);
	}
	if (!AeronEnvironmentLibrary_Prepare(f->environment_library, cmd, references, count))
		return 0;
	for (uint32_t r = 0; r < count; ++r) {
		if (!AeronEnvironmentLibrary_Find(f->environment_library, r)) {
			Aeron_LogError("scene_capture", "game_scene.environment: environment '%s': %s",
						   references[r].environment,
						   AeronEnvironmentLibrary_FailureReason(f->environment_library, r));
			return 0;
		}
	}
	return 1;
}

int Fixture_Create(Fixture* f, const CaptureConfig* config) {
	memset(f, 0, sizeof *f);
	f->config = *config;
	if (config->bloom_chart)
		return BloomChart_Create(f);
	AeronScene3DDesc desc = { .rt_width = config->width,
							  .rt_height = config->height,
							  .color_format = AERON_TEXTURE_FORMAT_RGBA16_FLOAT,
							  .with_normal_rt = 1,
							  .sample_count = (AeronSampleCount)config->msaa_samples,
							  .view_space_to_meters = config->game.enabled ? AERON_OPT_METERS_PER_UNIT : 1 };
	f->scene = AeronScene_Create(&desc);
	f->reference_scene = config->benchmark_mode ? NULL : AeronScene_Create(&desc);
	AeronCommandBuffer* cmd = Aeron_AcquireCommandBuffer();
	if (!f->scene || (!config->benchmark_mode && !f->reference_scene) || !cmd) {
		if (cmd)
			Aeron_CancelCommandBuffer(cmd);
		Fixture_Destroy(f);
		return 0;
	}
	int loaded;
	if (config->model_count) {
		loaded = load_models(f, cmd);
	} else {
		f->meshes[0].mesh = create_cube(cmd);
		loaded = f->meshes[0].mesh != NULL;
	}
	if (loaded && config->screen_test)
		loaded = create_screen_textures(f, cmd);
	if (loaded && config->game.enabled)
		loaded = prepare_environment(f, cmd);
	if (!loaded) {
		Aeron_CancelCommandBuffer(cmd);
		Fixture_Destroy(f);
		return 0;
	}
	if (!Aeron_SubmitCommandBuffer(cmd)) {
		Fixture_Destroy(f);
		return 0;
	}
	AeronEffectAtlas_Commit(f->effect_atlas);
	if (config->blast_image[0] && !f->effect_data) {
		Aeron_LogError("scene_capture", "blast_mark: no surface_effects.yaml under '%s'", config->effect_dir);
		Fixture_Destroy(f);
		return 0;
	}
	AeronScene_SetEffectAtlas(f->scene, f->effect_atlas);
	AeronScene_SetEffectAtlas(f->reference_scene, f->effect_atlas);
	for (int i = 0; i < config->sun_count; ++i) {
		if (!config->suns[i].flare)
			continue;
		AeronScene_SetLensFlareElements(f->scene, config->lens_flare.elements,
										config->lens_flare.element_count);
		AeronScene_SetLensFlareElements(f->reference_scene, config->lens_flare.elements,
										config->lens_flare.element_count);
		if (!AeronScene_PrepareLensFlares(f->scene) ||
			(f->reference_scene && !AeronScene_PrepareLensFlares(f->reference_scene))) {
			Fixture_Destroy(f);
			return 0;
		}
	}
	if (!load_volume_effects(f))
		return 0;
	float background = config->volume_effects.alone ? config->volume_effects.background
					   : config->model_count        ? 0
													: .005f;
	const float clear[4] = { background, background, background, 1 };
	AeronScene_SetClearColor(f->scene, clear);
	AeronScene_SetClearColor(f->reference_scene, clear);
	if (config->game.enabled && config->game.light_count) {
		/* resources/remaster/config.yaml's point_lights defaults. */
		const AeronSceneClusteredLightDesc lights = { .depth_slices = 24,
													  .debug_view = config->game.cluster_debug };
		if (!AeronScene_SetClusteredLights(f->scene, &lights) ||
			(f->reference_scene && !AeronScene_SetClusteredLights(f->reference_scene, &lights))) {
			Fixture_Destroy(f);
			return 0;
		}
	}
	return 1;
}

/* Screen test inputs: a colour gradient with a checker as graphics, and a
 * white "F" with a 32-pixel grid as text, to read orientation and mirroring
 * on every screen rectangle. */
static int create_screen_textures(Fixture* f, AeronCommandBuffer* cmd) {
	enum { SIZE = 256 };

	uint8_t* graphics = (uint8_t*)malloc(SIZE * SIZE * 4);
	uint8_t* text = (uint8_t*)calloc(SIZE * SIZE * 4, 1);
	if (!graphics || !text) {
		free(graphics);
		free(text);
		return 0;
	}
	for (int y = 0; y < SIZE; ++y) {
		for (int x = 0; x < SIZE; ++x) {
			uint8_t* g = &graphics[(y * SIZE + x) * 4];
			const int dark = ((x / 32) + (y / 32)) & 1;
			g[0] = (uint8_t)(x * (dark ? 128 : 255) / SIZE);
			g[1] = (uint8_t)(y * (dark ? 128 : 255) / SIZE);
			g[2] = dark ? 60 : 150;
			g[3] = 255;
			const int grid = x % 32 == 0 || y % 32 == 0;
			const int glyph = (x >= 40 && x < 60 && y >= 40 && y < 200) ||
							  (y >= 40 && y < 60 && x >= 40 && x < 160) ||
							  (y >= 110 && y < 130 && x >= 40 && x < 130);
			if (grid || glyph)
				memset(&text[(y * SIZE + x) * 4], 255, 4);
		}
	}
	f->screen_graphics = Aeron_ImageUploadRgba8(
		cmd, graphics, SIZE, SIZE, SIZE * 4, AERON_TEXTURE_FORMAT_RGBA8_SRGB, AERON_COLOR_SPACE_SRGB,
		AERON_IMAGE_ALPHA_PREMULTIPLIED, false, "screen_test.graphics");
	f->screen_text = Aeron_ImageUploadRgba8(cmd, text, SIZE, SIZE, SIZE * 4, AERON_TEXTURE_FORMAT_RGBA8_SRGB,
											AERON_COLOR_SPACE_SRGB, AERON_IMAGE_ALPHA_PREMULTIPLIED, false,
											"screen_test.text");
	free(graphics);
	free(text);
	return f->screen_graphics && f->screen_text;
}

static void set_screen_sources(AeronScene3D* scene, const Fixture* f, double time) {
	AeronSceneScreenFrame frame = { .valid = { 0xFFFFFFFFu, 0xFFFFFFFFu },
									.flags = AERON_SCENE_SCREEN_BAR_VISIBLE,
									.display_strength = f->config.screen_display_strength,
									.bar_level = .6f,
									.holo_time = (float)time,
									.holo_fade = 1.0f,
									.holo_color = { .01f, .35f, .01f, 1.5f } };
	for (unsigned source = 0; source < AERON_GLTF_SCREEN_MAX_SOURCES; ++source) {
		frame.source[source][2] = 1.0f;
		frame.source[source][3] = 1.0f;
	}
	AeronScene_SetScreenSources(scene, f->screen_graphics, f->screen_text, &frame);
}

/* The model unscaled with `screen_eye` at the camera: model right/forward/
 * up (+X, -Y, +Z) on camera +X, +Z, -Y, then pitch and yaw. */
static void place_screen_test_model(float transform[16], const CaptureConfig* c) {
	const float rad = 3.14159265f / 180.0f;
	const float cy = cosf(c->screen_yaw * rad), sy = sinf(c->screen_yaw * rad);
	const float cp = cosf(c->screen_pitch * rad), sp = sinf(c->screen_pitch * rad);
	const float base[3][3] = { { 1, 0, 0 }, { 0, 0, -1 }, { 0, -1, 0 } };
	const float yaw[3][3] = { { cy, 0, -sy }, { 0, 1, 0 }, { sy, 0, cy } };
	const float pitch[3][3] = { { 1, 0, 0 }, { 0, cp, -sp }, { 0, sp, cp } };
	float tmp[3][3], rot[3][3];
	for (int r = 0; r < 3; ++r)
		for (int k = 0; k < 3; ++k) {
			tmp[r][k] = 0;
			for (int j = 0; j < 3; ++j)
				tmp[r][k] += yaw[r][j] * base[j][k];
		}
	for (int r = 0; r < 3; ++r)
		for (int k = 0; k < 3; ++k) {
			rot[r][k] = 0;
			for (int j = 0; j < 3; ++j)
				rot[r][k] += pitch[r][j] * tmp[j][k];
		}
	memset(transform, 0, 16 * sizeof *transform);
	transform[15] = 1;
	for (int r = 0; r < 3; ++r) {
		transform[r * 4 + 3] = 0;
		for (int k = 0; k < 3; ++k) {
			transform[r * 4 + k] = rot[r][k];
			transform[r * 4 + 3] -= rot[r][k] * c->screen_eye[k];
		}
	}
}

void Fixture_Destroy(Fixture* f) {
	Aeron_DestroyTexture(f->screen_graphics);
	Aeron_DestroyTexture(f->screen_text);
	AeronDrawList_Destroy(f->chart_draws);
	Aeron_DestroyRenderTarget(f->chart_rt);
	AeronScene_Destroy(f->scene);
	AeronScene_Destroy(f->reference_scene);
	AeronEnvironmentLibrary_Destroy(f->environment_library);
	AeronEnvironmentDefinitionSet_Destroy(f->environment_definitions);
	for (int i = 0; i < CAPTURE_MAX_INSTANCES; ++i)
		AeronProbeSet_Destroy(f->probes[i]);
	for (int i = 0; i < CAPTURE_MAX_INSTANCES; ++i)
		free(f->tables[i]);
	AeronConfigFile_Destroy(f->environment_file);
	for (int i = 0; i < CAPTURE_MAX_MODELS; ++i)
		AeronScene_MeshDestroy(f->meshes[i].mesh);
	AeronEffectData_Destroy(f->effect_data);
	AeronEffectAtlas_Destroy(f->effect_atlas);
	AeronParticleRing_Destroy(f->particle_ring);
	AeronFlipbookPool_Destroy(f->pool);
	/* explosions with the same pack share it: release each once */
	for (int i = 0; i < CAPTURE_MAX_EXPLOSIONS; ++i) {
		int first = 1;
		for (int k = 0; k < i && first; ++k)
			first = f->explosions[k] != f->explosions[i];
		if (first)
			AeronVolumeEffect_Release(f->explosions[i]);
	}
	/* the six-way flipbooks were released with their pool */
	if (f->volume_ambient_cube)
		Aeron_DestroyTexture(f->volume_ambient_cube);
	if (f->volume_sprite_texture)
		Aeron_DestroyTexture(f->volume_sprite_texture);
	if (f->volume_ambient_sampler)
		Aeron_DestroySampler(f->volume_ambient_sampler);
	AeronVfs_Destroy(f->vfs);
	memset(f, 0, sizeof *f);
}

static AeronSceneCamera camera_at(const CaptureConfig* c, double time) {
	const double rad = 3.14159265358979323846 / 180;
	double half_angle = c->pan_speed * time * rad * .5;
	double direction = c->pan_direction * rad;
	AeronSceneCamera camera = { .ori = { (float)cos(half_angle), (float)(-sin(direction) * sin(half_angle)),
										 (float)(cos(direction) * sin(half_angle)), 0 },
								.v_half_rad = (float)(c->vertical_fov_degrees * 0.5 * rad),
								/* The game's near plane is one OPT unit. */
								.near_z = c->game.enabled ? 1.0f : .1f,
								.viewport = { 0, 0, c->width, c->height } };
	camera.h_half_rad = atanf(tanf(camera.v_half_rad) * (float)c->width / (float)c->height);
	return camera;
}

static void place_model(float transform[16], const CaptureMesh* mesh, const float object[8], size_t index) {
	/* Fit the longest model dimension to the target without stretching it.
	 * Fixed pitch variations expose both hull textures and thin silhouettes. */
	float scale = 2 * fmaxf(object[0], fmaxf(object[1], object[2])) / mesh->extent;
	/* Keep the eight scattered ships large enough to resolve hull detail. */
	if (index >= 4)
		scale *= 3.0f;
	float cs = cosf(object[6]), sn = sinf(object[6]);
	float pitch = -.65f + .5f * (float)(index % 3);
	float cp = cosf(pitch), sp = sinf(pitch);
	const float rotation[3][3] = { { cs, -sn * cp, sn * sp }, { sn, cs * cp, -cs * sp }, { 0, sp, cp } };
	for (int row = 0; row < 3; ++row) {
		transform[row * 4 + 3] = object[row + 3];
		for (int col = 0; col < 3; ++col) {
			transform[row * 4 + col] = rotation[row][col] * scale;
			transform[row * 4 + 3] -= transform[row * 4 + col] * mesh->center[col];
		}
	}
}

/* The blast_mark image's frame at `time`, as glow_marks.c draws an animated
 * blast mark: the classic square (`size` wide) shows the image's crop, and
 * the image spreads around it, edge texels clamped, over the faces the
 * classic pass draws, here a square three times as wide. */
static void add_blast_mark(AeronScene3D* scene, const Fixture* f, const float transform[16], double time) {
	const int index = AeronEffectData_FindImage(f->effect_data, f->config.blast_image);
	AeronEffectImage image;
	const float page = (float)AeronEffectAtlas_PageSize(f->effect_atlas);
	if (index < 0 ||
		!AeronEffectData_ImageFrame(f->effect_data, index, f->config.animation_time + time, &image)) {
		Aeron_LogWarn("scene_capture", "blast_mark: no frame of '%s'", f->config.blast_image);
		return;
	}
	const float* c = f->config.blast_center;
	const float h = f->config.blast_size * 1.5f;
	/* Two triangles, counter-clockwise seen from +Z; uv -1.5..1.5, the
	 * classic square being -0.5..0.5. */
	static const float corners[6][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, -1 }, { 1, 1 }, { -1, 1 } };
	AeronSceneMeshOverlayVertex vertices[6];
	for (int v = 0; v < 6; ++v)
		vertices[v] = (AeronSceneMeshOverlayVertex) {
			.pos = { c[0] + corners[v][0] * h, c[1] + corners[v][1] * h, c[2] },
			.uv = { corners[v][0] * 1.5f, corners[v][1] * 1.5f },
		};
	const uint32_t* r = image.rect[AERON_EFFECT_LAYER];
	const float rect[4] = { ((float)r[0] + .5f) / page, ((float)r[1] + .5f) / page,
							((float)(r[0] + r[2]) - .5f) / page, ((float)(r[1] + r[3]) - .5f) / page };
	const float width = rect[2] - rect[0], height = rect[3] - rect[1];
	AeronSceneMeshOverlayDesc overlay = {
		.vertices = vertices,
		.vertex_count = 6,
		.texture_array = AeronEffectAtlas_Texture(f->effect_atlas, AERON_EFFECT_LAYER),
		.texture_layer = image.layer[AERON_EFFECT_LAYER],
		.texture_max_lod = image.lod[AERON_EFFECT_LAYER],
		.texture_clamp = 1,
		.uv_xform = { rect[0] + (image.crop[0] + image.crop[2]) * .5f * width,
					  rect[1] + (image.crop[1] + image.crop[3]) * .5f * height,
					  (image.crop[2] - image.crop[0]) * width, (image.crop[3] - image.crop[1]) * height },
		.uv_rect = { rect[0], rect[1], rect[2], rect[3] },
		.color = { 1, 1, 1, 1 },
		.depth_bias_view = .05f,
		.blend = AERON_SCENE_MESH_OVERLAY_BLEND_PMA,
		.cull_mode = AERON_CULL_NONE,
	};
	memcpy(overlay.transform, transform, sizeof overlay.transform);
	AeronScene_AddMeshOverlay(scene, &overlay);
}

/* The `anim` state of instance `index`, borrowed for the frame; NULL
 * without one. */
static const AeronSceneMaterialAnim* instance_anim(const Fixture* f, int index) {
	static AeronSceneMaterialAnim anims[CAPTURE_MAX_INSTANCES + 16];
	if (!f->config.anim_enabled || index < 0 || index >= (int)(sizeof anims / sizeof anims[0]))
		return NULL;
	anims[index] = f->config.anim;
	anims[index].seed += (uint32_t)index;
	return &anims[index];
}

static void add_objects(AeronScene3D* scene, const Fixture* f, double time) {
	/* Half-extents, center, in-plane rotation, and emissive multiplier. */
	static const float objects[][8] = {
		{ 2.4f, 1.6f, .35f, -3.0f, -.6f, 12, 0, 1 },
		{ .6f, 1.25f, .6f, .25f, 1.1f, 9, .3f, .7f },
		{ .14f, 1.8f, .2f, 2.5f, -.4f, 10, -.45f, 1.2f },
		{ .4f, .4f, .4f, 3.8f, 1.8f, 13, .6f, .9f },
		/* Fixed small targets exercise streaks narrower than the sample spacing. */
		{ .035f, .035f, .035f, -5.4f, -3.6f, 12, .2f, 1.2f },
		{ .065f, .065f, .065f, -1.5f, -4.0f, 14, .5f, .9f },
		{ .10f, .06f, .08f, 3.7f, -3.8f, 13, -.3f, .8f },
		{ .035f, .08f, .035f, 7.5f, -2.3f, 16, .8f, 1.1f },
		{ .07f, .07f, .07f, -8.0f, .5f, 14, .45f, 1.0f },
		{ .12f, .07f, .09f, -6.4f, 3.9f, 16, -.6f, .75f },
		{ .035f, .035f, .035f, -2.6f, 4.0f, 11, .2f, 1.2f },
		{ .09f, .06f, .07f, 1.7f, 5.0f, 15, -.7f, 1.0f }
	};
	/* Each shape's emission strength goes in the emissive lane of its mesh
	 * table. The tables are static because the scene keeps pointers to them
	 * until it renders. */
	static AeronSceneMeshTable tables[sizeof objects / sizeof objects[0]];
	for (size_t i = 0; i < sizeof objects / sizeof objects[0]; ++i) {
		const CaptureMesh* mesh = &f->meshes[f->config.model_count ? i % f->config.model_count : 0];
		const float* o = objects[i];
		float cs = cosf(o[6]), sn = sinf(o[6]);
		AeronSceneMeshTable* table = NULL;
		if (!f->config.model_count) {
			table = &tables[i];
			memset(table, 0, sizeof *table);
			table->component_count = 1;
			table->rows[0][0][0] = table->rows[0][1][1] = table->rows[0][2][2] = 1;
			table->visibility_packed[0][0] = 1;
			table->emissive_packed[0][0] = o[7] * f->config.emissive_scale;
		}
		AeronSceneMeshInstance instance = {
			.mesh = mesh->mesh,
			.mesh_table = table,
			.cull_mode = (AeronCullMode)f->config.cull_mode,
			.shadow_flags = AERON_SCENE_INSTANCE_NO_CAST_SHADOW | AERON_SCENE_INSTANCE_NO_RECEIVE_SHADOW,
			.transform = { cs * o[0], -sn * o[1], 0, o[3], sn * o[0], cs * o[1], 0, o[4], 0, 0, o[2], o[5], 0,
						   0, 0, 1 }
		};
		if (f->config.screen_test && i > 0)
			break;
		if (f->config.screen_test)
			place_screen_test_model(instance.transform, &f->config);
		else if (f->config.model_count)
			place_model(instance.transform, mesh, o, i);
		memcpy(instance.prev_transform, instance.transform, sizeof instance.transform);
		instance.anim = instance_anim(f, (int)i);
		AeronScene_AddMeshInstance(scene, &instance);
		if (i == 0 && f->config.blast_image[0])
			add_blast_mark(scene, f, instance.transform, time);
	}
}

static void set_lighting(AeronScene3D* scene, const CaptureConfig* config) {
	/* Float4 rows of PbrLightFS in scene_pbr_lighting.hlsli, FS b1.
	 * Camera stays at the origin; the light remains fixed in world space.
	 * Its illuminance of 0.9 pi lights a white Lambert surface to 0.9. */
	float light[23][4] = {
		[1] = { 0, 0, 1, (float)config->width },
		[2] = { (float)config->height, 0, 1, 0 },
		[4] = { .32444284f, .48666426f, .81110711f, 0 },
		[5] = { 2.8274334f, 2.8274334f, 2.8274334f, 0 },
	};
	for (int row = 6; row < 12; ++row)
		for (int channel = 0; channel < 3; ++channel)
			light[row][channel] = .08f;
	AeronScene_SetFrameUniformData(scene, AERON_SHADER_STAGE_FRAGMENT, 1, light, sizeof light);
}

/* ===== game_scene ===================================================== */

/* Metres to game world units (OPT units). */
#define GAME_UNITS_PER_METER (1.0f / AERON_OPT_METERS_PER_UNIT)

static void scale_transform(float transform[16], float scale) {
	for (int i = 0; i < 12; ++i)
		transform[i] *= scale;
}

/* Model axes (right +X, forward -Y, up +Z) onto camera axes (+X right, +Y
 * down, +Z forward), then roll about forward, pitch about right and yaw
 * about down, placed at `position` metres. */
static void place_ship(float transform[16], const CaptureInstance* in) {
	const float rad = 3.14159265f / 180.0f;
	const float cy = cosf(in->rotation[0] * rad), sy = sinf(in->rotation[0] * rad);
	const float cp = cosf(in->rotation[1] * rad), sp = sinf(in->rotation[1] * rad);
	const float cr = cosf(in->rotation[2] * rad), sr = sinf(in->rotation[2] * rad);
	const float base[3][3] = { { 1, 0, 0 }, { 0, 0, -1 }, { 0, -1, 0 } };
	const float roll[3][3] = { { cr, -sr, 0 }, { sr, cr, 0 }, { 0, 0, 1 } };
	const float pitch[3][3] = { { 1, 0, 0 }, { 0, cp, -sp }, { 0, sp, cp } };
	const float yaw[3][3] = { { cy, 0, sy }, { 0, 1, 0 }, { -sy, 0, cy } };
	const float (*chain[3])[3] = { roll, pitch, yaw };
	float rot[3][3];
	memcpy(rot, base, sizeof rot);
	for (int c = 0; c < 3; ++c) {
		float next[3][3];
		for (int r = 0; r < 3; ++r)
			for (int k = 0; k < 3; ++k) {
				next[r][k] = 0;
				for (int j = 0; j < 3; ++j)
					next[r][k] += chain[c][r][j] * rot[j][k];
			}
		memcpy(rot, next, sizeof rot);
	}
	memset(transform, 0, 16 * sizeof *transform);
	transform[15] = 1;
	for (int r = 0; r < 3; ++r) {
		for (int k = 0; k < 3; ++k)
			transform[r * 4 + k] = rot[r][k];
		transform[r * 4 + 3] = in->position[r];
	}
}

/* Rotates a camera-space placement into the world by the camera's
 * orientation (unit quaternion w, x, y, z; the camera sits at the origin),
 * as the game carries its cockpit with the view. */
static void attach_to_camera(float transform[16], const AeronSceneCamera* camera) {
	/* The conjugate: `ori` maps world directions into the camera. */
	const float w = camera->ori[0], x = -camera->ori[1], y = -camera->ori[2], z = -camera->ori[3];
	const float rotation[3][3] = {
		{ 1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y) },
		{ 2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x) },
		{ 2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y) },
	};
	float local[16];
	memcpy(local, transform, sizeof local);
	for (int r = 0; r < 3; ++r)
		for (int c = 0; c < 4; ++c)
			transform[r * 4 + c] = rotation[r][0] * local[0 * 4 + c] + rotation[r][1] * local[1 * 4 + c] +
								   rotation[r][2] * local[2 * 4 + c];
}

/* The model's authored lights, of every drawn instance. */
static void add_model_lights(AeronScene3D* scene, const Fixture* f, const AeronSceneMeshInstance* instance) {
	const float exposure = AeronScenePresent_ExposureFromEv100(f->config.exposure_ev100);
	for (uint32_t li = 0; li < instance->mesh->light_count && f->config.game.model_light_intensity > 0;
		 ++li) {
		AeronSceneLight light;
		if (AeronScene_MeshLight(instance->mesh, li, instance->transform, GAME_UNITS_PER_METER,
								 instance->mesh_table, instance->variant, instance->hidden_tag_groups,
								 f->config.game.model_light_intensity, exposure, &light))
			AeronScene_AddLight(scene, &light);
	}
}

/* A number in [0, 1) from a xorshift state. */
static float bolt_random(uint32_t* state) {
	*state ^= *state << 13;
	*state ^= *state >> 17;
	*state ^= *state << 5;
	return (float)(*state >> 8) / 16777216.0f;
}

/* As flight.c submits laser bolts: two-sided, without shadows, unlit, with
 * their motion stamped into the velocity buffer. They stay still. */
static void add_game_bolts(AeronScene3D* scene, const Fixture* f) {
	const CaptureBolts* bolts = &f->config.game.bolts;
	uint32_t state = bolts->seed;
	for (int i = 0; i < bolts->count; ++i) {
		CaptureInstance at = { 0 };
		for (int axis = 0; axis < 3; ++axis)
			at.position[axis] =
				bolts->center[axis] + (2.0f * bolt_random(&state) - 1.0f) * bolts->extent[axis];
		at.rotation[0] = 360.0f * bolt_random(&state) - 180.0f;
		at.rotation[1] = 180.0f * bolt_random(&state) - 90.0f;
		at.rotation[2] = 360.0f * bolt_random(&state);
		AeronSceneMeshInstance instance = {
			.mesh = f->meshes[bolts->models[i % bolts->model_count]].mesh,
			.cull_mode = AERON_CULL_NONE,
			.shadow_flags = AERON_SCENE_INSTANCE_NO_CAST_SHADOW | AERON_SCENE_INSTANCE_NO_RECEIVE_SHADOW,
			.velocity_stamp = 1,
			.emission_only = 1,
		};
		place_ship(instance.transform, &at);
		scale_transform(instance.transform, GAME_UNITS_PER_METER);
		memcpy(instance.prev_transform, instance.transform, sizeof instance.transform);
		add_model_lights(scene, f, &instance);
		AeronScene_AddMeshInstance(scene, &instance);
	}
}

static void add_game_instances(AeronScene3D* scene, const Fixture* f, double time,
							   const AeronSceneCamera* camera, const AeronSceneCamera* previous_camera) {
	for (int i = 0; i < f->config.game.instance_count; ++i) {
		const CaptureInstance* in = &f->config.game.instances[i];
		AeronSceneMeshInstance instance = {
			.mesh = f->looks[i] ? f->looks[i] : f->meshes[in->model].mesh,
			.mesh_table = f->tables[i],
			.cull_mode = (AeronCullMode)f->config.cull_mode,
			.variant = in->markings > 0 ? (uint32_t)in->markings : 0u,
			.emissive_light = (uint8_t)in->emissive_light,
			.emissive_light_dark = (uint8_t)in->emissive_light_dark,
		};
		const int placed = in->role == CAPTURE_ROLE_SHIP || in->role == CAPTURE_ROLE_HANGAR;
		if (placed) {
			/* A moving ship is where its velocity takes it by this time and
			 * by the previous frame's. */
			CaptureInstance at = *in;
			for (int axis = 0; axis < 3; ++axis)
				at.position[axis] = in->position[axis] + in->velocity[axis] * (float)time;
			place_ship(instance.transform, &at);
			for (int axis = 0; axis < 3; ++axis)
				at.position[axis] =
					in->position[axis] + in->velocity[axis] * (float)(time - 1.0 / f->config.fps);
			place_ship(instance.prev_transform, &at);
		} else {
			place_screen_test_model(instance.transform, &f->config);
			memcpy(instance.prev_transform, instance.transform, sizeof instance.transform);
		}
		scale_transform(instance.transform, GAME_UNITS_PER_METER);
		scale_transform(instance.prev_transform, GAME_UNITS_PER_METER);
		/* When the craft turns, the cockpit and the hidden exterior turn
		 * with the view; when the pilot looks around, they stay put. */
		if (!placed && f->config.game.cockpit_follows_camera) {
			attach_to_camera(instance.transform, camera);
			attach_to_camera(instance.prev_transform, previous_camera);
		}
		/* As flight.c submits the hangar: it receives the ships' shadows but
		 * does not cast into its ceiling light. */
		if (in->role == CAPTURE_ROLE_HANGAR)
			instance.shadow_flags = AERON_SCENE_INSTANCE_NO_CAST_SHADOW;
		/* As flight.c submits the cockpit view's cockpit and hidden exterior. */
		if (in->role == CAPTURE_ROLE_EXTERIOR) {
			instance.shadow_flags = AERON_SCENE_INSTANCE_EXCLUDE_FROM_RECEIVER_LOCAL_SHADOW;
			AeronScene_AddShadowCaster(scene, &instance);
			continue;
		}
		if (in->role == CAPTURE_ROLE_COCKPIT) {
			instance.shadow_flags = AERON_SCENE_INSTANCE_USE_RECEIVER_LOCAL_SHADOW |
									AERON_SCENE_INSTANCE_CAST_RECEIVER_LOCAL_ONLY |
									AERON_SCENE_INSTANCE_SHADOW_DOUBLE_SIDED;
			instance.velocity_stamp_screens = 1;
		}
		add_model_lights(scene, f, &instance);
		instance.anim = instance_anim(f, (int)i);
		/* Use the probes from the bake folder, or else the model's own. */
		const AeronProbeSet* probes = f->probes[i] ? f->probes[i] : instance.mesh->probes;
		if (probes) {
			const int set = AeronScene_AddProbeSet(scene, probes, instance.transform);
			instance.probe_set_owner = set >= 0 ? (uint8_t)(set + 1) : 0u;
		}
		AeronScene_AddMeshInstance(scene, &instance);
	}
	/* As XwaRemasterShip_ScenePointLight: 0.25 m spheres ending under
	 * AERON_SCENE_LIGHT_CUTOFF after the exposure. */
	const float exposure = AeronScenePresent_ExposureFromEv100(f->config.exposure_ev100);
	for (int i = 0; i < f->config.game.light_count; ++i) {
		const CaptureLight* l = &f->config.game.lights[i];
		AeronSceneLight light = {
			.source_radius = 0.25f * GAME_UNITS_PER_METER,
			.spot_inner_angle = l->cone_degrees[0] * (float)(3.14159265358979 / 180.0),
			.spot_outer_angle = l->cone_degrees[1] * (float)(3.14159265358979 / 180.0),
		};
		float peak = 0;
		for (int k = 0; k < 3; ++k) {
			light.pos[k] = l->position[k] * GAME_UNITS_PER_METER;
			light.half_axis[k] = l->half_axis[k] * GAME_UNITS_PER_METER;
			light.direction[k] = l->direction[k];
			light.color[k] = l->intensity[k] * GAME_UNITS_PER_METER * GAME_UNITS_PER_METER;
			peak = fmaxf(peak, l->intensity[k]);
		}
		light.radius = sqrtf(peak * exposure / AERON_SCENE_LIGHT_CUTOFF) * GAME_UNITS_PER_METER;
		AeronScene_AddLight(scene, &light);
	}
}

/* The PbrLightFS block as XwaRemasterShip_SetPbrEnv fills it; sun_color is
 * the illuminance in W/m^2. */
/* The environment's fog, as flight.c sets it, with the scene's sun. */
static void set_fog(AeronScene3D* scene, const CaptureConfig* config,
					const AeronPreparedEnvironment* environment, double time) {
	if (!environment || !environment->settings.fog.enabled)
		return;
	const AeronEnvironmentFog* fog = &environment->settings.fog;
	AeronSceneFogDesc desc = {
		.visibility = fog->visibility_m * AERON_OPT_UNITS_PER_METER,
		.color_from_sky = fog->color_from_sky,
		.sky_radiance_scale = environment->settings.intensity,
		.sun_glow = fog->sun_glow,
		.extent = AERON_ENV_FOG_EXTENT_M * AERON_OPT_UNITS_PER_METER,
	};
	memcpy(desc.color, fog->color_linear, sizeof desc.color);
	desc.start = fog->start_m * AERON_OPT_UNITS_PER_METER;
	desc.lights = fog->lights;
	desc.lights_start = AERON_ENV_FOG_LIGHTS_START_M * AERON_OPT_UNITS_PER_METER;
	if (fog->clouds.enabled) {
		desc.clouds_size = fog->clouds.size_m * AERON_OPT_UNITS_PER_METER;
		desc.clouds_opacity = fog->clouds.opacity;
		desc.clouds_coverage = fog->clouds.coverage;
		desc.clouds_range = fog->clouds.range_m * AERON_OPT_UNITS_PER_METER;
		desc.clouds_detail = fog->clouds.detail;
		for (int axis = 0; axis < 3; ++axis)
			desc.drift[axis] = fog->clouds.drift_mps[axis] * AERON_OPT_UNITS_PER_METER;
	}
	desc.time = time;
	memcpy(desc.sun_direction, config->game.sun_direction, sizeof desc.sun_direction);
	memcpy(desc.sun_color, config->game.sun_color, sizeof desc.sun_color);
	AeronScene_SetFog(scene, &desc);
}

static void set_game_lighting(AeronScene3D* scene, const CaptureConfig* config) {
	const CaptureGameScene* game = &config->game;
	float light[23][4] = {
		[0] = { game->key_probe_shadow >= 0 ? 1.0f : 0.0f, fmaxf(game->key_probe_shadow, 0.0f),
				(float)game->isolate, game->key_shadow_all_sides ? 0.0f : 1.0f },
		[1] = { 0, game->ssao.ssao_intensity, game->ssao.ssao_power, 0 }, /* reserved, AO, reserved */
		[2] = { 0, game->ssao.ssao_direct, 1, 0 },                        /* reserved, AO, spec_geom_adapt */
	};
	for (int k = 0; k < 3; ++k) {
		light[4][k] = game->sun_direction[k];
		light[5][k] = game->sun_color[k];
		for (int row = 6; row < 12; ++row)
			light[row][k] = game->ambient;
	}
	AeronScene_SetFrameUniformData(scene, AERON_SHADER_STAGE_FRAGMENT, 1, light, sizeof light);
	AeronScene_SetProbeKeyShadow(scene, game->key_probe_shadow >= 0.0f && game->key_shadow_all_sides);
	AeronScene_SetProbeOcclusion(scene, game->probe_occlusion);
	AeronScene_SetPlanarReflection(scene, game->planar_reflection);
	AeronScene_SetEmissiveLightSettings(scene,
										&(AeronSceneEmissiveLightSettings) {
											.strength = game->emissive_light_strength,
											.static_strength = game->emissive_light_static_strength,
											.static_levels = game->emissive_light_static_levels,
										});
	/* As the game's debug view of one PBR term. */
	if (game->isolate)
		AeronScene_SetPbrDebugViews(scene, 1);
}

static void set_game_effects(AeronScene3D* scene, const CaptureConfig* config, int blur) {
	const AeronSceneSsaoSettings* ssao = &config->game.ssao;
	AeronScene_SetPost(scene, &(AeronScenePostDesc) {
								  .ssao_quality = ssao->ssao_quality,
								  .ssao_method = ssao->ssao_method,
								  /* The previous camera comes on every frame, and the motion
								   * vectors include its motion. */
								  .ssao_history = 1,
								  .ssao_intensity = ssao->ssao_intensity,
								  .ssao_power = ssao->ssao_power,
								  .ssao_radius_view = ssao->ssao_radius_view,
								  .ssao_bias_view = ssao->ssao_bias_view,
								  .ssao_direct = ssao->ssao_direct,
								  .ssao_min_screen_frac = ssao->ssao_min_screen_frac,
								  .ssao_max_screen_frac = ssao->ssao_max_screen_frac,
								  .ssao_sample_jitter = ssao->ssao_sample_jitter,
								  .ssao_debug_viz = ssao->ssao_debug_viz,
								  .mb_quality = blur ? config->quality : 0,
								  .mb_shutter = (float)(config->shutter * .032 * config->fps),
								  .mb_camera_blur = 1,
							  });
	const AeronSceneShadowSettings* shadows = &config->game.shadows;
	if (!shadows->enabled)
		return;
	AeronSceneDirectionalShadowDesc desc = {
		.enabled = 1,
		.atlas_size = shadows->atlas_size,
		.cascade_count = shadows->cascade_count,
		.fit_mode = shadows->fit_mode,
		.max_distance = shadows->max_distance,
		.split_lambda = shadows->split_lambda,
		.explicit_splits = shadows->explicit_splits,
		.light_angular_radius_degrees = shadows->light_angular_radius_degrees,
		.max_filter_radius = shadows->max_filter_radius,
		.pcss_min_filter_radius = shadows->pcss_min_filter_radius,
		.normal_bias_texels = shadows->normal_bias_texels,
		.depth_bias_texels = shadows->depth_bias_texels,
		.transition_fraction = shadows->transition_fraction,
		.distance_fade_fraction = shadows->distance_fade_fraction,
		.receiver_local_near_distance = shadows->receiver_local_near_distance_m * GAME_UNITS_PER_METER,
	};
	memcpy(desc.split_positions, shadows->split_positions, sizeof desc.split_positions);
	memcpy(desc.light_dir, config->game.sun_direction, sizeof desc.light_dir);
	AeronScene_SetDirectionalShadow(scene, &desc);
}

/* The game's corona speed, in units per second, and the offset of each
 * sun's corona time (FL_STAR_TIME_PER_SECOND and FL_STAR_TIME_OFFSET in the
 * game). */
#define STAR_TIME_PER_SECOND 0.6
#define STAR_TIME_OFFSET 37.0

/* The six-way explosions' flipbooks, each once, loaded from their folders (`sources`, each with its own VFS)
 * into one pool, which the six-way sprites and the small explosions' particles draw from. Each explosion gets
 * its flipbook. Destroys the VFSs. */
static int load_sixway_pool(Fixture* fixture, AeronFlipbookPoolSource* sources, int count) {
	if (count == 0)
		return 1;
	fixture->pool = AeronFlipbookPool_Load(sources, count);
	for (int k = 0; k < count; ++k)
		AeronVfs_Destroy(sources[k].vfs);
	const CaptureVolumeEffects* effects = &fixture->config.volume_effects;
	int ok = fixture->pool != NULL;
	for (int i = 0; ok && i < effects->count; ++i) {
		if (fixture->flipbooks[i] < 0)
			continue;
		fixture->sixways[i] = AeronFlipbookPool_Flipbook(fixture->pool, fixture->flipbooks[i]);
		ok = effects->explosions[i].flat ? AeronFlipbookPool_IsFlat(fixture->pool, fixture->flipbooks[i])
										 : fixture->sixways[i] != NULL;
	}
	if (!ok)
		Aeron_LogError("scene_capture", "volume_effects: the flipbooks can't all be loaded");
	return ok;
}

/* The width in pixels of each flat explosion's first picture, for its particle's size. */
static float s_flat_widths[CAPTURE_MAX_EXPLOSIONS];

/* The small explosions: one ring with a particle for each. Each explosion's look, loop and smoke lighting is
 * a look of the ring, shared by the explosions that have the same. A particle is where its explosion is, as
 * wide as its pictures, and lives as long as the run. It shows the explosion's time, and with `play` plays on
 * from it as the capture's time goes on; it doesn't wrap at the flipbook's end, but it can loop. It was born
 * a second before the run starts, so that the shutter's samples before frame 0 see it. */
static int load_small_explosions(Fixture* fixture) {
	const CaptureVolumeEffects* effects = &fixture->config.volume_effects;
	static AeronParticleLook looks[AERON_PARTICLE_LOOKS_MAX];
	static AeronParticleBirth births[CAPTURE_MAX_EXPLOSIONS];
	uint32_t look_count = 0, birth_count = 0;
	for (int i = 0; i < effects->count; ++i) {
		const CaptureExplosion* explosion = &effects->explosions[i];
		if (!explosion->small && !explosion->flat)
			continue;
		AeronParticleLook look;
		memset(&look, 0, sizeof look);
		look.flipbook = fixture->flipbooks[i];
		look.loop = explosion->flat ? (AeronSixwayFlipbookLoop) { 0 } : explosion->loop;
		look.flow = !explosion->flat;
		look.smoke_lighting = explosion->smoke_lighting;
		look.look = explosion->look;
		look.repeat = explosion->flat;
		uint32_t look_index = 0;
		while (look_index < look_count && memcmp(&looks[look_index], &look, sizeof look) != 0)
			++look_index;
		if (look_index == look_count) {
			if (look_count == AERON_PARTICLE_LOOKS_MAX) {
				Aeron_LogError("scene_capture",
							   "volume_effects: the small explosions have more than %d looks",
							   AERON_PARTICLE_LOOKS_MAX);
				return 0;
			}
			looks[look_count++] = look;
		}
		/* a flat flipbook plays 15.625 pictures a second, as the game's image groups do */
		const float speed = explosion->play ? (explosion->flat ? 15.625f : 1.0f) : 0.0f;
		const float width = explosion->flat
								? s_flat_widths[i] * explosion->scale
								: AeronSixwayFlipbook_PictureSize(fixture->sixways[i]) * explosion->scale;
		births[birth_count++] = (AeronParticleBirth) {
			.time = -1.0,
			.look = (int)look_index,
			.position = { explosion->position[0], explosion->position[1], explosion->position[2] },
			.lifetime = 1e6f,
			.size_start = width,
			.size_end = width,
			.size_power = 1.0f,
			.opacity_start = 1.0f,
			.opacity_end = 1.0f,
			.fire_start = 1.0f,
			.fire_end = 1.0f,
			.roll = explosion->roll * 3.14159265f / 180.0f,
			.flipbook_time = explosion->time - speed,
			.flipbook_speed = speed,
			.color_start = { explosion->look.smoke_tint[0], explosion->look.smoke_tint[1],
							 explosion->look.smoke_tint[2] },
			.color_end = { explosion->look.smoke_tint[0], explosion->look.smoke_tint[1],
						   explosion->look.smoke_tint[2] },
			.mirror = 0,
		};
	}
	if (birth_count == 0)
		return 1;
	fixture->particle_ring = AeronParticleRing_Create(fixture->pool, birth_count);
	if (!fixture->particle_ring || !AeronParticleRing_SetLooks(fixture->particle_ring, looks, look_count) ||
		!AeronParticleRing_Add(fixture->particle_ring, births, birth_count)) {
		Aeron_LogError("scene_capture", "volume_effects: the small explosions' particles can't be made");
		return 0;
	}
	return 1;
}

/* A flat explosion's atlas as a flat flipbook: its pages, `name`.ktx2 then `name`_p1.ktx2 and so on, and its
 * frames, with the paths they need. */
typedef struct FlatAtlas {
	AeronFlatFlipbook flat;
	AeronFlatPage* pages;
	AeronFlatFrame* frames;
	char (*paths)[300];
} FlatAtlas;

static void free_flat_atlas(FlatAtlas* atlas) {
	free(atlas->pages);
	free(atlas->frames);
	free(atlas->paths);
	memset(atlas, 0, sizeof *atlas);
}

static int load_flat_atlas(AeronVfs* vfs, const char* name, FlatAtlas* out) {
	char yaml[300];
	AeronSpriteAtlas atlas;
	snprintf(yaml, sizeof yaml, "%s.yaml", name);
	if (!Aeron_SpriteAtlasLoadVfs(&atlas, vfs, AERON_VFS_ROOT_ASSET, yaml))
		return 0;
	const int pages = atlas.page_count > 0 ? atlas.page_count : 1;
	out->pages = calloc((size_t)pages, sizeof *out->pages);
	out->paths = calloc((size_t)pages, sizeof *out->paths);
	out->frames = calloc((size_t)(atlas.frame_count > 0 ? atlas.frame_count : 1), sizeof *out->frames);
	int ok = out->pages && out->paths && out->frames && atlas.frame_count > 0;
	for (int p = 0; ok && p < pages; ++p) {
		if (p == 0)
			snprintf(out->paths[p], sizeof out->paths[p], "%s.ktx2", name);
		else
			snprintf(out->paths[p], sizeof out->paths[p], "%s_p%d.ktx2", name, p);
		out->pages[p] =
			(AeronFlatPage) { .vfs = vfs, .root = AERON_VFS_ROOT_ASSET, .ktx2_path = out->paths[p] };
	}
	for (int k = 0; ok && k < atlas.frame_count; ++k) {
		const AeronSpriteRect* rect = &atlas.frames[k];
		out->frames[k] = (AeronFlatFrame) { .page = atlas.pages ? atlas.pages[k] : 0,
											.x = (int)rect->x,
											.y = (int)rect->y,
											.width = (int)rect->w,
											.height = (int)rect->h };
	}
	out->flat = (AeronFlatFlipbook) { .name = name,
									  .pages = out->pages,
									  .page_count = pages,
									  .frames = out->frames,
									  .frame_count = atlas.frame_count };
	Aeron_SpriteAtlasFree(&atlas);
	if (!ok)
		free_flat_atlas(out);
	return ok;
}

/* volume_effects: the packs, each from its own folder. Explosions with the
 * same pack share it, as the game's do: each asset holds all its frames on
 * the GPU, about 300 MB for the example. */
static int load_volume_effects(Fixture* f) {
	const CaptureVolumeEffects* v = &f->config.volume_effects;
	static AeronFlipbookPoolSource sources[CAPTURE_MAX_EXPLOSIONS];
	static FlatAtlas flats[CAPTURE_MAX_EXPLOSIONS];
	memset(flats, 0, sizeof flats);
	static char sixway_paths[CAPTURE_MAX_EXPLOSIONS][300];
	int flipbooks = 0, ok = 1;
	for (int i = 0; ok && i < v->count; ++i) {
		const CaptureExplosion* e = &v->explosions[i];
		f->flipbooks[i] = -1;
		int same = -1;
		for (int k = 0; k < i && same < 0; ++k)
			if (!strcmp(v->explosions[k].dir, e->dir) && !strcmp(v->explosions[k].name, e->name) &&
				v->explosions[k].sixway == e->sixway && v->explosions[k].flat == e->flat)
				same = k;
		if (same >= 0) {
			f->explosions[i] = f->explosions[same], f->flipbooks[i] = f->flipbooks[same];
			s_flat_widths[i] = s_flat_widths[same];
			continue;
		}
		AeronVfs* vfs = AeronVfs_Create(&(AeronVfsConfig) {
			.asset_root = e->dir, .resource_root = e->dir, .user_root = ".", .temp_root = "." });
		if (e->flat) {
			/* an atlas, as a flat flipbook of the pool, below */
			if (!vfs || !load_flat_atlas(vfs, e->name, &flats[flipbooks])) {
				Aeron_LogError("scene_capture", "volume_effects: the atlas %s/%s.yaml can't be read", e->dir,
							   e->name);
				AeronVfs_Destroy(vfs);
				ok = 0;
				continue;
			}
			s_flat_widths[i] = (float)flats[flipbooks].frames[0].width;
			sources[flipbooks] =
				(AeronFlipbookPoolSource) { vfs, AERON_VFS_ROOT_ASSET, NULL, &flats[flipbooks].flat };
			f->flipbooks[i] = flipbooks++;
			continue;
		}
		if (e->sixway) {
			/* loaded with the others into the pool, below */
			snprintf(sixway_paths[flipbooks], sizeof sixway_paths[0], "%s.yaml", e->name);
			sources[flipbooks] =
				(AeronFlipbookPoolSource) { vfs, AERON_VFS_ROOT_ASSET, sixway_paths[flipbooks], NULL };
			f->flipbooks[i] = flipbooks++;
			ok = vfs != NULL;
			continue;
		}
		char yaml[300], volume[300];
		snprintf(yaml, sizeof yaml, "%s.yaml", e->name);
		snprintf(volume, sizeof volume, "%s.volume", e->name);
		f->explosions[i] = vfs ? AeronVolumeEffect_Load(vfs, AERON_VFS_ROOT_ASSET, yaml, volume) : NULL;
		AeronVfs_Destroy(vfs);
		if (!f->explosions[i]) {
			Aeron_LogError("scene_capture", "volume_effects: %s/%s can't be loaded", e->dir, e->name);
			ok = 0;
		}
	}
	if (!ok) {
		for (int k = 0; k < flipbooks; ++k)
			AeronVfs_Destroy(sources[k].vfs);
		for (int k = 0; k < flipbooks; ++k)
			free_flat_atlas(&flats[k]);
		Fixture_Destroy(f);
		return 0;
	}
	const int pool_ok = load_sixway_pool(f, sources, flipbooks);
	for (int k = 0; k < flipbooks; ++k)
		free_flat_atlas(&flats[k]);
	if (!pool_ok || !load_small_explosions(f)) {
		Fixture_Destroy(f);
		return 0;
	}
	if (v->sprite_count > 0) {
		static const uint8_t white[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
		f->volume_sprite_texture = Aeron_CreateTexture(&(AeronTextureDesc) {
			.width = 1,
			.height = 1,
			.format = AERON_TEXTURE_FORMAT_RGBA8_UNORM,
			.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
			.debug_name = "volume_effects sprites",
		});
		if (!f->volume_sprite_texture ||
			!Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = f->volume_sprite_texture,
																 .width = 1,
																 .height = 1,
																 .raw_data = white,
																 .raw_size = sizeof white })) {
			Aeron_LogError("scene_capture", "volume_effects: the sprites' texture can't be made");
			Fixture_Destroy(f);
			return 0;
		}
	}
	if (v->ambient > 0) {
		/* a uniform environment: a white cube, its diffuse strength the ambient radiance */
		f->volume_ambient_cube = Aeron_CreateTexture(&(AeronTextureDesc) {
			.width = 1,
			.height = 1,
			.format = AERON_TEXTURE_FORMAT_RGBA8_UNORM,
			.usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
			.cube = 1,
			.debug_name = "volume_effects ambient",
		});
		f->volume_ambient_sampler =
			Aeron_CreateSampler(&(AeronSamplerDesc) { .min_filter = AERON_FILTER_LINEAR,
													  .mag_filter = AERON_FILTER_LINEAR,
													  .mip_filter = AERON_FILTER_NEAREST,
													  .address_u = AERON_ADDRESS_CLAMP_TO_EDGE,
													  .address_v = AERON_ADDRESS_CLAMP_TO_EDGE,
													  .address_w = AERON_ADDRESS_CLAMP_TO_EDGE });
		static const uint8_t white[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
		int ok = f->volume_ambient_cube && f->volume_ambient_sampler;
		for (int face = 0; face < 6 && ok; ++face)
			ok = Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = f->volume_ambient_cube,
																	 .width = 1,
																	 .height = 1,
																	 .raw_data = white,
																	 .raw_size = sizeof white,
																	 .layer = face });
		if (!ok) {
			Aeron_LogError("scene_capture", "volume_effects: the ambient light's cube can't be made");
			Fixture_Destroy(f);
			return 0;
		}
	}
	return 1;
}

static void add_volume_effects(Fixture* f, AeronScene3D* scene, double time) {
	const CaptureVolumeEffects* v = &f->config.volume_effects;
	if (!v->count)
		return;
	AeronScene_SetVolumeEffectSun(scene, v->sun_direction, v->sun_color);
	AeronScene_SetVolumeEffectResolution(scene, v->resolution);
	/* the capture's frames are its display frames, whatever time they take to draw */
	AeronVolumeEffect_SetStreaming(
		&(AeronVolumeEffectStreaming) { .pool_mb = v->pool_mb,
										.synchronous = !v->stream_async,
										.display_seconds = 1.0f / (float)f->config.fps });
	AeronScene_SetVolumeEffectLighting(scene, &v->lighting);
	for (int i = 0; i < v->light_count; ++i) {
		const CaptureVolumeLight* l = &v->lights[i];
		AeronSceneLight light = { .source_radius = l->radius };
		float peak = 0;
		for (int k = 0; k < 3; ++k) {
			light.pos[k] = l->position[k] + l->velocity[k] * (float)time;
			light.color[k] = l->intensity[k];
			light.half_axis[k] = l->half_axis[k];
			peak = fmaxf(peak, l->intensity[k]);
		}
		/* without a range, where its illuminance falls under the scene's cutoff */
		light.radius = l->range > 0 ? l->range : sqrtf(peak / AERON_SCENE_LIGHT_CUTOFF);
		AeronScene_AddLight(scene, &light);
	}
	/* the sprites: quads from `from` to `to`, turned to face the camera (at the origin) */
	for (int i = 0; i < v->sprite_count; ++i) {
		const CaptureVolumeSprite* sp = &v->sprites[i];
		float a[3], b[3], axis[3], mid[3], side[3];
		for (int k = 0; k < 3; ++k) {
			a[k] = sp->from[k] + sp->velocity[k] * (float)time;
			b[k] = sp->to[k] + sp->velocity[k] * (float)time;
			axis[k] = b[k] - a[k];
			mid[k] = 0.5f * (a[k] + b[k]);
		}
		side[0] = axis[1] * mid[2] - axis[2] * mid[1];
		side[1] = axis[2] * mid[0] - axis[0] * mid[2];
		side[2] = axis[0] * mid[1] - axis[1] * mid[0];
		const float len = sqrtf(side[0] * side[0] + side[1] * side[1] + side[2] * side[2]);
		const float scale = len > 0 ? 0.5f * sp->width / len : 0;
		AeronSceneBillboardDesc desc = { 0 };
		desc.texture = f->volume_sprite_texture;
		desc.blend = AERON_SCENE_BILLBOARD_BLEND_ADDITIVE;
		desc.stage = AERON_SCENE_BILLBOARD_STAGE_OVERLAY;
		for (int k = 0; k < 3; ++k) {
			desc.corners[0][k] = a[k] - side[k] * scale;
			desc.corners[1][k] = b[k] - side[k] * scale;
			desc.corners[2][k] = b[k] + side[k] * scale;
			desc.corners[3][k] = a[k] + side[k] * scale;
		}
		for (int c = 0; c < 4; ++c) {
			desc.uv[c][0] = 0.5f, desc.uv[c][1] = 0.5f;
			desc.colors[c][0] = sp->color[0], desc.colors[c][1] = sp->color[1],
			desc.colors[c][2] = sp->color[2];
			desc.colors[c][3] = 1.0f;
		}
		AeronScene_AddBillboard(scene, &desc);
	}
	if (v->fog_visibility > 0) {
		AeronSceneFogDesc fog = { .visibility = v->fog_visibility };
		memcpy(fog.color, v->fog_color, sizeof fog.color);
		AeronScene_SetFogQuality(v->fog_quality);
		AeronScene_SetFog(scene, &fog);
	}
	if (f->volume_ambient_cube)
		AeronScene_SetPbrEnvironment(
			scene, &(AeronScenePbrEnvironment) { .diffuse = f->volume_ambient_cube,
												 .sampler = f->volume_ambient_sampler,
												 .diffuse_strength = v->ambient,
												 .world_to_local = { 1, 0, 0, 0, 1, 0, 0, 0, 1 } });
	/* the small explosions' particles */
	if (f->particle_ring)
		AeronScene_AddParticles(
			scene, &(AeronSceneParticlesDesc) {
					   .ring = f->particle_ring, .time = time, .prev_time = time - 1.0 / f->config.fps });
	/* the six-way sprites, from the farthest (along the view) to the nearest, as the scene draws them in that
	 * order */
	int order[CAPTURE_MAX_EXPLOSIONS], six = 0;
	for (int i = 0; i < v->count; ++i)
		if (v->explosions[i].sixway && !v->explosions[i].small && f->sixways[i]) {
			int k = six++;
			for (; k > 0 && v->explosions[order[k - 1]].position[2] < v->explosions[i].position[2]; --k)
				order[k] = order[k - 1];
			order[k] = i;
		}
	for (int n = 0; n < six; ++n) {
		const CaptureExplosion* e = &v->explosions[order[n]];
		const AeronSixwayFlipbook* a = f->sixways[order[n]];
		float t = e->time;
		if (e->play && e->loop.to > e->loop.from) {
			t = e->time + (float)time;
		} else if (e->play) {
			const float duration = AeronSixwayFlipbook_Duration(a);
			t = duration > 0.0f ? fmodf(e->time + (float)time, duration) : e->time;
		}
		/* the picture faces the camera (camera axes: +Y down), turned by `roll`; its width is the picture's
		 */
		const float half = 0.5f * AeronSixwayFlipbook_PictureSize(a) * e->scale;
		const float r = e->roll * 3.14159265f / 180.0f, cr = cosf(r), sr = sinf(r);
		const float right[3] = { cr * half, sr * half, 0.0f }, up[3] = { sr * half, -cr * half, 0.0f };
		AeronSceneSixwaySpriteDesc d = {
			.asset = a, .time = t, .loop = e->loop, .smoke_lighting = e->smoke_lighting, .look = &e->look
		};
		for (int k = 0; k < 3; ++k) {
			d.corners[0][k] = e->position[k] - right[k] + up[k];
			d.corners[1][k] = e->position[k] + right[k] + up[k];
			d.corners[2][k] = e->position[k] + right[k] - up[k];
			d.corners[3][k] = e->position[k] - right[k] - up[k];
		}
		AeronScene_AddSixwaySprite(scene, &d);
	}
	for (int i = 0; i < v->count; ++i) {
		const CaptureExplosion* e = &v->explosions[i];
		if (e->sixway)
			continue;
		float time_frames = e->time;
		if (e->play && f->explosions[i]) {
			/* playing at the pack's rate, looping over its frames */
			const int frames = AeronVolumeEffect_FrameCount(f->explosions[i]);
			const float fs = AeronVolumeEffect_FrameSeconds(f->explosions[i]);
			time_frames = fmodf(e->time + (float)(time / (fs > 0.0f ? fs : 1.0f / 24.0f)), (float)frames);
		}
		AeronSceneVolumeEffectDesc d = { .asset = f->explosions[i],
										 .time = time_frames,
										 .scale = e->scale,
										 .smoke_lighting = e->smoke_lighting,
										 .id = (uint32_t)i + 1 };
		memcpy(d.position, e->position, sizeof d.position);
		memcpy(d.rotation, e->rotation, sizeof d.rotation);
		AeronScene_AddVolumeEffect(scene, &d);
	}
}

/* The suns, as procedural stars on the sky, and the flare of the sun that
 * has one. The world's axes are the camera's at time 0, and the camera sits
 * at the origin. */
static void add_suns(AeronScene3D* scene, const CaptureConfig* c, double time) {
	static const float uvs[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
	static const float signs[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
	/* The sky stage draws at the far plane at any distance. The flare's
	 * anchor is on the sun, so every model must be nearer. */
	const float distance = 1000000.0f;
	for (int i = 0; i < c->sun_count; ++i) {
		const CaptureSun* sun = &c->suns[i];
		float dir[3] = { sun->direction[0], sun->direction[1], sun->direction[2] };
		const float length = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
		for (int k = 0; k < 3; ++k)
			dir[k] /= length;
		/* Two axes across the direction, from the camera's down axis or, for
		 * a sun straight up or down, its right axis. */
		const float ref[3] = { fabsf(dir[1]) > 0.99f ? 1.0f : 0.0f, fabsf(dir[1]) > 0.99f ? 0.0f : 1.0f, 0 };
		float t0[3] = { dir[1] * ref[2] - dir[2] * ref[1], dir[2] * ref[0] - dir[0] * ref[2],
						dir[0] * ref[1] - dir[1] * ref[0] };
		const float t0len = sqrtf(t0[0] * t0[0] + t0[1] * t0[1] + t0[2] * t0[2]);
		for (int k = 0; k < 3; ++k)
			t0[k] /= t0len;
		const float t1[3] = { dir[1] * t0[2] - dir[2] * t0[1], dir[2] * t0[0] - dir[0] * t0[2],
							  dir[0] * t0[1] - dir[1] * t0[0] };
		const float half = tanf(0.5f * sun->size_degrees * (float)(3.14159265358979 / 180.0)) * distance;
		AeronSceneBillboardDesc desc = { 0 };
		desc.blend = AERON_SCENE_BILLBOARD_BLEND_PMA;
		desc.stage = AERON_SCENE_BILLBOARD_STAGE_SKY;
		desc.shader = AERON_SCENE_BILLBOARD_SHADER_STAR;
		memcpy(desc.star.tint, sun->color, sizeof desc.star.tint);
		desc.star.time = (float)(time * STAR_TIME_PER_SECOND + i * STAR_TIME_OFFSET);
		desc.star.core_radiance = sun->radiance * sun->core_brightness;
		for (int v = 0; v < 4; ++v) {
			for (int k = 0; k < 3; ++k)
				desc.corners[v][k] = dir[k] * distance + (t0[k] * signs[v][0] + t1[k] * signs[v][1]) * half;
			memcpy(desc.uv[v], uvs[v], sizeof desc.uv[v]);
			desc.colors[v][0] = desc.colors[v][1] = desc.colors[v][2] = sun->radiance;
			desc.colors[v][3] = 1.0f;
		}
		AeronScene_AddBillboard(scene, &desc);
		if (sun->flare) {
			/* The star's disc is full up to a tenth of its quad's width. */
			AeronSceneLensFlareDesc flare = { .radius_world = 0.2f * half,
											  .intensity = c->lens_flare.intensity };
			for (int k = 0; k < 3; ++k)
				flare.anchor_world[k] = dir[k] * distance;
			memcpy(flare.tint, sun->color, sizeof flare.tint);
			AeronScene_SetLensFlare(scene, &flare);
		}
	}
}

/* Converts a scene camera's quaternion (w, x, y, z) to rotation rows. */
static void camera_rows(const float q[4], float m[9]) {
	const float w = q[0], x = q[1], y = q[2], z = q[3];
	m[0] = 1.0f - 2.0f * (y * y + z * z);
	m[1] = 2.0f * (x * y - w * z);
	m[2] = 2.0f * (x * z + w * y);
	m[3] = 2.0f * (x * y + w * z);
	m[4] = 1.0f - 2.0f * (x * x + z * z);
	m[5] = 2.0f * (y * z - w * x);
	m[6] = 2.0f * (x * z - w * y);
	m[7] = 2.0f * (y * z + w * x);
	m[8] = 1.0f - 2.0f * (x * x + y * y);
}

/* Converts rotation rows back to a quaternion (w, x, y, z). */
static void camera_orientation(const float m[9], float q[4]) {
	const float trace = m[0] + m[4] + m[8];
	if (trace > 0.0f) {
		const float sq = sqrtf(trace + 1.0f) * 2.0f;
		q[0] = 0.25f * sq;
		q[1] = (m[7] - m[5]) / sq;
		q[2] = (m[2] - m[6]) / sq;
		q[3] = (m[3] - m[1]) / sq;
	} else if (m[0] > m[4] && m[0] > m[8]) {
		const float sq = sqrtf(1.0f + m[0] - m[4] - m[8]) * 2.0f;
		q[0] = (m[7] - m[5]) / sq;
		q[1] = 0.25f * sq;
		q[2] = (m[1] + m[3]) / sq;
		q[3] = (m[2] + m[6]) / sq;
	} else if (m[4] > m[8]) {
		const float sq = sqrtf(1.0f + m[4] - m[0] - m[8]) * 2.0f;
		q[0] = (m[2] - m[6]) / sq;
		q[1] = (m[1] + m[3]) / sq;
		q[2] = 0.25f * sq;
		q[3] = (m[5] + m[7]) / sq;
	} else {
		const float sq = sqrtf(1.0f + m[8] - m[0] - m[4]) * 2.0f;
		q[0] = (m[3] - m[1]) / sq;
		q[1] = (m[2] + m[6]) / sq;
		q[2] = (m[5] + m[7]) / sq;
		q[3] = 0.25f * sq;
	}
}

/* Builds the rig for the config's `views`: a stereo pair for 2, a surround
 * setup for 3. The capture camera is the rig's seat camera. */
static int fixture_rig(const CaptureConfig* c, AeronViewRig* rig) {
	const AeronSceneCamera seat = camera_at(c, 0.0);
	if (c->views == 2) {
		const AeronViewFov fov = { -seat.h_half_rad, seat.h_half_rad, seat.v_half_rad, -seat.v_half_rad };
		const AeronViewPose head = { .orientation = { 0.0f, 0.0f, 0.0f, 1.0f } };
		return AeronViewRig_DebugStereo(0.064f, &fov, &head, c->width, c->height, rig);
	}
	const AeronSurroundDesc surround = { .screen_width_m = 0.6f,
										 .screen_height_m = 0.6f * (float)c->height / (float)c->width,
										 .bezel_m = 0.008f,
										 .distance_m = 0.7f,
										 .side_angle_rad = 0.785398163f };
	const AeronRectI rect = { 0, 0, c->width, c->height };
	const AeronRectI rects[3] = { rect, rect, rect };
	return AeronViewRig_FromSurround(&surround, rects, rig);
}

/* Returns the scene camera of a rig view, given the seat camera. */
static AeronSceneCamera rig_view_camera(const CaptureConfig* c, const AeronRigView* view,
										const AeronSceneCamera* seat) {
	AeronSceneCamera camera = *seat;
	float seat_rows[9], rows[9];
	camera_rows(seat->ori, seat_rows);
	/* The shapes fixture has no unit of length; take one unit as a metre. */
	AeronViewPose_ComposeCamera(&view->pose, seat_rows, seat->pos,
								c->game.enabled ? GAME_UNITS_PER_METER : 1.0f, rows, camera.pos);
	camera_orientation(rows, camera.ori);
	AeronViewFov_ToCamera(&view->fov, &camera.h_half_rad, &camera.v_half_rad, &camera.proj_x_offset,
						  &camera.proj_y_offset);
	return camera;
}

/* Begins the frame at `time` on `scene` and submits the fixture to it, with
 * the effects of the blurred render when `blur` is set. With `rig` and
 * `alone` < 0, the frame gets the rig's views. With `alone` >= 0, the frame
 * has one view: that view of the rig, on its own. Returns the scene, ready
 * to render, or NULL. */
static AeronScene3D* fixture_submit(Fixture* f, AeronScene3D* scene, double time, int blur,
									const AeronViewRig* rig, int alone) {
	/* The seat cameras: models that follow the camera follow these. */
	const AeronSceneCamera seat = camera_at(&f->config, time);
	const AeronSceneCamera previous_seat = camera_at(&f->config, time - 1.0 / f->config.fps);
	AeronSceneCamera current = seat;
	AeronSceneCamera previous = previous_seat;
	/* A view rendered alone follows another camera on its scene, so the scene
	 * can't know the orientation this view had in the previous frame. */
	const float* previous_ori = NULL;
	if (rig && alone >= 0) {
		current = rig_view_camera(&f->config, &rig->views[alone], &seat);
		previous = rig_view_camera(&f->config, &rig->views[alone], &previous_seat);
		previous_ori = previous.ori;
		rig = NULL;
	}
	float previous_matrix[16];
	AeronScene_ComputeViewProj(&previous, previous_matrix);
	if (f->config.game.enabled && blur) {
		/* The pose sequence restarts with a camera jump: start a new history. */
		const int frame = (int)floor(time * f->config.fps + 0.5);
		AeronScene_SetTemporal(scene, &(AeronSceneTemporalDesc) {
										  .mode = f->config.game.temporal_mode,
										  .frame_time_delta_ms = (float)(1000.0 / f->config.fps),
										  .sharpness = f->config.game.temporal_sharpness,
										  .reset_history = frame % f->config.frames == 0,
									  });
	}
	if (!AeronScene_Begin(scene, &current))
		return NULL;
	if (rig) {
		AeronSceneViewDesc views[AERON_MAX_VIEWS];
		float previous_matrices[AERON_MAX_VIEWS][16];
		float previous_oris[AERON_MAX_VIEWS][4];
		for (int view = 0; view < rig->count; ++view) {
			const AeronSceneCamera before = rig_view_camera(&f->config, &rig->views[view], &previous);
			AeronScene_ComputeViewProj(&before, previous_matrices[view]);
			memcpy(previous_oris[view], before.ori, sizeof previous_oris[view]);
			views[view] = (AeronSceneViewDesc) {
				.camera = rig_view_camera(&f->config, &rig->views[view], &current),
				.prev_view_proj = previous_matrices[view],
				.prev_ori = previous_oris[view],
			};
		}
		if (!AeronScene_SetViews(scene, views, rig->count, rig->primary))
			return NULL;
	}
	AeronScene_SetAnimationTime(scene, f->config.animation_time + time);
	add_suns(scene, &f->config, time);
	add_volume_effects(f, scene, time);
	if (f->config.game.enabled) {
		set_game_effects(scene, &f->config, blur);
		AeronScene_SetMotionContext(scene, previous_matrix, previous_ori, 1);
		AeronScene_SetBackfaceFill(scene, f->config.backface_fill);
		set_game_lighting(scene, &f->config);
		if (f->environment_reference >= 0) {
			const AeronPreparedEnvironment* environment =
				AeronEnvironmentLibrary_Find(f->environment_library, (uint32_t)f->environment_reference);
			AeronScene_SetPbrPreparedEnvironment(scene, environment);
			if (f->config.game.environment_sky)
				AeronScene_SetSkyEnvironment(scene, environment);
			AeronScene_SetFogQuality(f->config.game.fog_quality);
			set_fog(scene, &f->config, environment, f->config.animation_time + time);
		}
		if (f->config.screen_test)
			set_screen_sources(scene, f, time);
		add_game_instances(scene, f, time, &seat, &previous_seat);
		add_game_bolts(scene, f);
		AeronScene_SetEmissionMinWidth(scene, f->config.game.bolts.min_width_px);
		AeronScene_SetEmissionFade(scene, f->config.game.bolts.fade_width_px,
								   f->config.game.bolts.fade_power);
		/* Scaled to the render height, as flight.c does. */
		const float px_per_1080 = (float)f->config.height / 1080.0f;
		AeronScene_SetSmallInstanceCull(scene, f->config.game.small_prepass_min_size * px_per_1080,
										f->config.game.small_draw_min_size * px_per_1080);
		AeronScene_SetShadowCasterMinSize(scene, f->config.game.small_shadow_min_size * px_per_1080);
		AeronScene_SetLodMaxError(scene, f->config.game.lod_max_error * px_per_1080);
		AeronScene_SetLodForce(scene, f->config.game.lod_force);
		AeronScene_SetLodTint(scene, f->config.game.lod_tint);
		return scene;
	}
	AeronScene_SetPost(
		scene, &(AeronScenePostDesc) { .mb_quality = blur ? f->config.quality : 0,
									   .mb_shutter = (float)(f->config.shutter * .032 * f->config.fps),
									   .mb_camera_blur = 1 });
	AeronScene_SetMotionContext(scene, previous_matrix, previous_ori, 1);
	AeronScene_SetBackfaceFill(scene, f->config.backface_fill);
	/* Emissive shapes also read the PBR lighting/mode uniforms. */
	set_lighting(scene, &f->config);
	if (f->config.screen_test)
		set_screen_sources(scene, f, time);
	if (!f->config.volume_effects.alone)
		add_objects(scene, f, time);
	return scene;
}

AeronRenderTarget* Fixture_Record(Fixture* f, double time, int blur, AeronCommandBuffer* cmd) {
	if (f->config.bloom_chart)
		return BloomChart_Record(f, cmd);
	AeronScene3D* scene = fixture_submit(f, blur ? f->scene : f->reference_scene, time, blur, NULL, -1);
	return scene && AeronScene_Render(scene, cmd) ? AeronScene_SceneRt(scene) : NULL;
}

AeronRenderTarget* Fixture_RenderViewAlone(Fixture* f, double time, int view) {
	Aeron_PumpEvents();
	AeronViewRig rig;
	if (Aeron_QuitRequested() || Aeron_FatalErrorRequested() || !fixture_rig(&f->config, &rig) || view < 0 ||
		view >= rig.count)
		return NULL;
	AeronCommandBuffer* cmd = Aeron_AcquireCommandBuffer();
	if (!cmd)
		return NULL;
	/* On the other scene, so that the views' frame leaves it no history. */
	AeronScene3D* scene = fixture_submit(f, f->reference_scene, time, 1, &rig, view);
	if (!scene || !AeronScene_Render(scene, cmd)) {
		Aeron_CancelCommandBuffer(cmd);
		return NULL;
	}
	return Aeron_SubmitCommandBuffer(cmd) ? AeronScene_SceneRt(scene) : NULL;
}

int Fixture_RenderViews(Fixture* f, double time, FixtureViewFn on_view, void* user) {
	Aeron_PumpEvents();
	AeronViewRig rig;
	if (Aeron_QuitRequested() || Aeron_FatalErrorRequested() || !fixture_rig(&f->config, &rig))
		return 0;
	AeronCommandBuffer* cmd = Aeron_AcquireCommandBuffer();
	if (!cmd)
		return 0;
	AeronScene3D* scene = fixture_submit(f, f->scene, time, 1, &rig, -1);
	int ok = scene && AeronScene_PrepareFrame(scene, cmd);
	for (int view = 0; ok && view < rig.count; ++view) {
		/* The views share the scene target, so each one is submitted and read
		 * before the next one is rendered. */
		ok = AeronScene_RenderView(scene, cmd, view) && Aeron_FlushCommandBuffer(cmd) &&
			 on_view(user, view, AeronScene_SceneRt(scene));
	}
	ok = ok && AeronScene_EndFrame(scene, cmd);
	if (!ok) {
		Aeron_CancelCommandBuffer(cmd);
		return 0;
	}
	return Aeron_SubmitCommandBuffer(cmd);
}

AeronRenderTarget* Fixture_Render(Fixture* f, double time, int blur) {
	Aeron_PumpEvents();
	if (Aeron_QuitRequested() || Aeron_FatalErrorRequested())
		return NULL;
	AeronCommandBuffer* cmd = Aeron_AcquireCommandBuffer();
	if (!cmd)
		return NULL;
	AeronRenderTarget* target = Fixture_Record(f, time, blur, cmd);
	if (!target) {
		Aeron_CancelCommandBuffer(cmd);
		return NULL;
	}
	return Aeron_SubmitCommandBuffer(cmd) ? target : NULL;
}
