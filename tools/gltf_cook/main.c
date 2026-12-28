/*
 * aeron_gltf_cook — CLI entry point.
 *
 * Usage: aeron_gltf_cook <in.gltf> --out <out.glb> [options]
 *        aeron_gltf_cook --build-project <project> --out <mod folder> [options]
 *        aeron_gltf_cook --library <library>.yaml --out <effects dir> [--verbose]
 *        aeron_gltf_cook --library-json <library>.yaml
 *        aeron_gltf_cook --library-from-json <in.json> <library>.yaml
 *        aeron_gltf_cook --emissive-light <model.glb> [options]
 *        aeron_gltf_cook --light-pack-extract <model.glb> --key <key> --out <pack.aelp>
 *        aeron_gltf_cook --light-pack-attach <model.glb> <pack.aelp>... [--key <key>]
 *        aeron_gltf_cook --interior-light <model.glb> [--find-only] [options]
 *        aeron_gltf_cook --ship-light <model.glb> [options]
 *        aeron_gltf_cook --light-inputs <bake> <model.glb> [options]
 *
 * Cooks an artist-authored .gltf into a runtime-ready .glb with per-channel
 * KTX2 atlases (tools/extensions/AERON_flight_model_cooked, "Textures and
 * images"), after checking its materials' animations and screens. An
 * AERON_flight_model asset also gets cooked simulation and render data, and
 * probe data with --probes. Before the result is written, it is loaded back
 * the way a game loads it.
 * --build-project builds a project folder of the Blender add-on into a mod.
 * --library builds an effect library (animated_materials.md).
 * --emissive-light bakes the light of a cooked model's lit surfaces in place
 * (emissive_light.h).
 * --light-pack-extract and --light-pack-attach move the light that
 * --emissive-light, --interior-light or --ship-light baked between a model
 * and a light pack (baked_light.h).
 * --interior-light finds a model's interior (interior.h), bakes the light
 * of its surfaces into its probes and a lightmap (interior_light.h), and
 * writes them into the model in place. With --find-only, it only finds the
 * interior.
 * --ship-light bakes the light that a ship's lit surfaces cast on the whole
 * ship into a lightmap, in place (ship_light.h).
 * --light-inputs prints the key of a bake and the hash of each part of the key
 * (light_inputs.h).
 */

#include "baked_light.h"
#include "bc7_codec.h"
#include "cnn.h"
#include "cook_model.h"
#include "effect_files.h"
#include "effect_library.h"
#include "emissive_light.h"
#include "gltf_cook.h"
#include "gltf_json.h"
#include "interior.h"
#include "interior_light.h"
#include "ktx2_writer.h"
#include "light_inputs.h"
#include "material_checks.h"
#include "opt.h"
#include "project_build.h"
#include "ship_light.h"
#include "tool_log.h"

#include "aeron/sync.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cJSON.h"

/* Host logs for the Aeron flight-model libraries. They are defined here so
 * that the cooker runs without SDL. */
static void cook_log(const char* fmt, va_list args) {
	fputs("[aeron_gltf_cook] ", stderr);
	vfprintf(stderr, fmt, args);
	fputc('\n', stderr);
}

void SDL_Log(const char* fmt, ...) {
	va_list args;
	va_start(args, fmt);
	cook_log(fmt, args);
	va_end(args);
}

void SDL_LogVerbose(int category, const char* fmt, ...) {
	va_list args;
	(void)category;
	va_start(args, fmt);
	cook_log(fmt, args);
	va_end(args);
}

static void usage(void) {
	fprintf(stderr, "Usage: aeron_gltf_cook <in.gltf> --out <out.glb> [options]\n"
					"       aeron_gltf_cook --build-project <project> --out <mod folder> [--jobs N]\n"
					"                       [--only KEY] [--zstd-level N] [--separate-pages-budget N]\n"
					"                       [--separate-pages-max-layers N] [--verbose]\n"
					"       aeron_gltf_cook --library <library>.yaml --out <effects dir> [--verbose]\n"
					"       aeron_gltf_cook --library-from-json <in.json> <library>.yaml\n"
					"       aeron_gltf_cook --library-json <library>.yaml\n"
					"       aeron_gltf_cook --emissive-light <model.glb> [--effects-dir <dir>]\n"
					"                       [--craft <craft.glb>] [--eye <right,forward,up>] [--force]\n"
					"                       [--light-samples N] [--hot-samples N] [--threads N] [--verbose]\n"
					"       aeron_gltf_cook --light-pack-extract <model.glb> --key <key> --out <pack.aelp>\n"
					"       aeron_gltf_cook --light-pack-attach <model.glb> <pack.aelp>... [--key <key>]\n"
					"       aeron_gltf_cook --interior-light <model.glb> [--find-only] [--cpu-search]\n"
					"                       [--settings FILE] [--opt FILE] [--effects-dir <dir>]\n"
					"                       [--debug-dir <dir>]\n"
					"                       [--force] [--light-samples N] [--hot-samples N] [--threads N]\n"
					"                       [--verbose]\n"
					"       aeron_gltf_cook --ship-light <model.glb> [--craft <craft.glb>]\n"
					"                       [--look <profile>[/<skin>]]...\n"
					"                       [--skip-tags a,b,c] [--effects-dir <dir>]\n"
					"                       [--debug-dir <dir>] [--remove] [--print-key]\n"
					"                       [--light-samples N] [--hot-samples N]\n"
					"                       [--threads N] [--verbose]\n"
					"       aeron_gltf_cook --light-inputs {emissive|interior|ship} <model.glb>\n"
					"                       [the options of that light bake]\n"
					"\n"
					"Cooks an artist-made .gltf into a .glb that the game loads. Its\n"
					"textures become compressed atlases, and its skin layers become\n"
					"material variants. A flight model also gets its collision and render\n"
					"data. The cook fails when a material's animations or screens are\n"
					"wrong, or when the result doesn't load.\n"
					"\n"
					"Options:\n"
					"  --out <path>          Output .glb path (required).\n"
					"  --atlas-page <N>      Atlas page size, a power of 2 of at least 128\n"
					"                        (default 2048).\n"
					"  --max-texture <N>     Scale larger textures down to N (default 4096).\n"
					"  --mip-min-subrect <N> Padding around each texture in an atlas, in\n"
					"                        texels: a power of 2 from 4 to 32 (default 16).\n"
					"                        It also limits the mip levels.\n"
					"  --separate-pages-budget <N>\n"
					"                        Give each image of a channel its own page when\n"
					"                        that costs at most N more texels than packing\n"
					"                        them (default 1048576). A negative N turns it off.\n"
					"  --separate-pages-max-layers <N>\n"
					"                        At most N pages for a channel with one page per\n"
					"                        image, 1 to 4096 (default 256).\n"
					"  --quality {fast|med|uber}\n"
					"                        Texture compression quality (default med).\n"
					"  --threads <N>         Use at most N threads (default: one per hardware\n"
					"                        thread).\n"
					"  --no-zstd             Don't pack the textures with zstd.\n"
					"  --zstd-level <N>      zstd level of the textures, 1 to 22 (default 9).\n"
					"  --effects-dir <dir>   Check the frames and damage stages that the\n"
					"                        materials use against the effect libraries in\n"
					"                        <dir>.\n"
					"  --project <dir>       With --effects-dir, first build the project's\n"
					"                        effect libraries that the materials use.\n"
					"  --probes <dir>        Add the probes bake in <dir> to the model.\n"
					"  --verbose             Print more detail.\n"
					"  -h, --help            Show this help.\n"
					"\n"
					"--build-project builds a project folder of the Blender add-on into a\n"
					"mod folder: its effect libraries and its models. --jobs cooks N models\n"
					"at once (default 1), and --only cooks only the model KEY.\n"
					"\n"
					"--library builds an effect library file into <effects dir>. A library\n"
					"that hasn't changed since its last build is skipped.\n"
					"\n"
					"--library-json prints an effect library file as JSON, after checking\n"
					"it. --library-from-json does the opposite: it reads that JSON (- for\n"
					"stdin), checks it and writes the library file, keeping the comment\n"
					"lines at the top of the file that it replaces.\n"
					"\n"
					"--emissive-light bakes the light that a cooked model's lit surfaces,\n"
					"such as a cockpit's panels, cast on the model, and writes it into the\n"
					"model. It needs a GPU, the denoiser's weights (rtlightmap_hdr.tza in\n"
					"networks/ beside the program), and the `emissiveLight` key on the\n"
					"model's root (--force bakes any model). --craft gives the cockpit's\n"
					"craft model, for the pilot's eye and the parts that profiles hide.\n"
					"--eye gives the eye position in metres; a pilot_eye hardpoint in the\n"
					"craft model overrides it. --effects-dir gives the effect libraries of the\n"
					"flipbook frames; without it, the bake uses the static emission.\n"
					"\n"
					"--light-pack-extract writes the light pack of a model that\n"
					"--emissive-light, --interior-light or --ship-light baked: a file with\n"
					"the model's baked light, which another machine can add to the same\n"
					"model without baking it. --key gives the bake's key, as 32 hex digits.\n"
					"--light-pack-attach writes a pack's light into a model in place. It\n"
					"refuses a damaged pack, a pack whose light doesn't fit the model and,\n"
					"with --key, a pack with another key. A ship with several looks has a\n"
					"pack for each one: give all of them, with the default look's first.\n"
					"\n"
					"--interior-light finds the interior of a cooked model: the enclosed\n"
					"space around its inside_hangar hardpoint, such as a hangar bay. The\n"
					"search traces its rays on the GPU, or on the CPU with --cpu-search,\n"
					"to compare: rounding can move a wall of the interior by a voxel.\n"
					"--settings reads resources/remaster/interior_light.yaml. An entry for\n"
					"the model there can set the box, which replaces the search, or turn off\n"
					"the bake. The file tells models with the same name apart by the\n"
					"geometry of their OPT files, so --opt gives the OPT file that the model\n"
					"was converted from. With it, the command uses the model's entry, and\n"
					"prints the interior that the search finds as an entry for the file.\n"
					"Without it, no entry applies.\n"
					"The file also lists the models that are tunnels, by name. A tunnel\n"
					"needs no inside_hangar hardpoint: its interior is its entry's box, or\n"
					"else the bounds of the model. Its lightmap has no sky visibility, and\n"
					"it gets no reflection plane.\n"
					"Then, unless --find-only is given, the command bakes the light of the\n"
					"model's lit surfaces into the interior's probes and into a lightmap of\n"
					"the surfaces around it, and writes them into the model in place. A\n"
					"model with probes from another bake, such as Blender's, keeps them\n"
					"unless --force is given. --debug-dir writes images of the light there.\n"
					"\n"
					"--ship-light bakes the light that a cooked ship model's lit surfaces,\n"
					"such as its windows, cast on the whole ship, with how much of the sky\n"
					"each point of the hull sees. It writes them into the model in place,\n"
					"as a lightmap of the model's full-detail level. The ship is baked as\n"
					"its Default profile shows it: the parts that this profile hides get\n"
					"no light, give none and cast no shadow. For the exterior model of a\n"
					"craft, --craft gives the craft model, whose Default profile the bake\n"
					"then uses. Each --look adds a lightmap for another profile of the\n"
					"ship, such as --look Medical. With --craft, it is a profile of the\n"
					"craft model. --look Default/<skin> bakes the profile with the\n"
					"materials of a variant of the model. Skins that give nearly the same\n"
					"light share a lightmap. --skip-tags gives material tags, with commas\n"
					"between them: the materials with one of these tags give no light. Use\n"
					"it for the lit surfaces that the game hides in flight, such as engine\n"
					"glows. A model without lit surfaces still gets the lightmap, for the\n"
					"sky. A model with the light of another bake keeps it and gets no ship\n"
					"light. A model that is too large for a lightmap gets none. --debug-dir\n"
					"writes pictures of the lightmap there. --remove removes the model's\n"
					"ship light instead of baking it. --print-key bakes nothing, and prints the\n"
					"key of the bake, for --light-pack-extract, then a line with the key\n"
					"and the look for each --look.\n"
					"\n"
					"--light-inputs bakes nothing. It prints the key of a bake, and a hash\n"
					"for each part of the key, such as the geometry or one material. When\n"
					"two computers or two mods have different keys for the same model,\n"
					"compare the output to find the part that differs.\n"
					"\n"
					"The bakes take --light-samples, the light step's samples per texel\n"
					"(1024 by default), and --hot-samples, its samples for the brightest lit\n"
					"surfaces (1024 by default). More samples leave less noise and take longer.\n");
	exit(2);
}

#define LIBRARY_TAG "[aeron_gltf_cook] library"
/* This limits the --look options of --ship-light, and the packs of
 * --light-pack-attach. */
#define SHIP_LIGHT_MAX_LOOKS 64

/* Prints effect library file `file` as JSON on stdout, once checked. */
static bool print_library(const char* file) {
	cJSON* library = EffectLibrary_ReadLibrary(LIBRARY_TAG, file);
	char* printed = library ? cJSON_PrintUnformatted(library) : NULL;
	const bool ok =
		printed && fputs(printed, stdout) >= 0 && fputc('\n', stdout) != EOF && fflush(stdout) == 0;
	free(printed);
	cJSON_Delete(library);
	return ok;
}

/* The JSON in file `path` (- for stdin), or NULL with a message. */
static cJSON* read_json(const char* path) {
	FILE* f = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
	char* text = NULL;
	size_t len = 0, cap = 0, n;
	char chunk[65536];
	while (f && (n = fread(chunk, 1, sizeof chunk, f)) > 0) {
		if (len + n + 1 > cap) {
			cap = (len + n + 1) * 2;
			char* grow = (char*)realloc(text, cap);
			if (!grow)
				break;
			text = grow;
		}
		memcpy(text + len, chunk, n);
		len += n;
		text[len] = '\0';
	}
	if (f && f != stdin)
		fclose(f);
	cJSON* json = text ? cJSON_Parse(text) : NULL;
	free(text);
	if (!json)
		fprintf(stderr, "[aeron_gltf_cook] %s: not JSON\n", path);
	return json;
}

/* Writes effect library file `out` from the JSON in `in`, once checked. */
static bool write_library(const char* in, const char* out) {
	cJSON* library = read_json(in);
	const bool ok = library && EffectLibrary_CheckLibrary(LIBRARY_TAG, in, library) &&
					EffectFiles_Write(LIBRARY_TAG, library, NULL, out);
	cJSON_Delete(library);
	return ok;
}

/* Reads option `argv[*i]` when it is one of the one-page-per-image options,
 * with its value, into `cook`. Returns 1 when it read one, 0 when it isn't
 * one, and -1 when its value is invalid. */
static int read_separate_pages_option(int argc, char** argv, int* i, AeronGltfCookOptions* cook) {
	const char* a = argv[*i];
	char* end;
	if (strcmp(a, "--separate-pages-budget") == 0 && *i + 1 < argc) {
		const char* value = argv[++*i];
		cook->separate_pages_budget = strtoll(value, &end, 10);
		if (!value[0] || *end) {
			fprintf(stderr, "[aeron_gltf_cook] --separate-pages-budget must be a number of texels\n");
			return -1;
		}
		return 1;
	}
	if (strcmp(a, "--separate-pages-max-layers") == 0 && *i + 1 < argc) {
		const char* value = argv[++*i];
		const long layers = strtol(value, &end, 10);
		cook->separate_pages_max_layers = (int)layers;
		if (!value[0] || *end || layers < 1 || layers > 4096) {
			fprintf(stderr, "[aeron_gltf_cook] --separate-pages-max-layers must be 1 to 4096\n");
			return -1;
		}
		return 1;
	}
	return 0;
}

/* Reads the options of --build-project and runs it. */
static int build_project(int argc, char** argv) {
	ProjectBuildOptions options = { .project = argc > 2 ? argv[2] : NULL, .jobs = 1 };
	aeron_gltf_cook_default_options(&options.cook);
	for (int i = 3; i < argc; i++) {
		const char* a = argv[i];
		const int read = read_separate_pages_option(argc, argv, &i, &options.cook);
		if (read < 0)
			return 2;
		if (read > 0) {
			continue;
		} else if (strcmp(a, "--out") == 0 && i + 1 < argc) {
			options.mod = argv[++i];
		} else if (strcmp(a, "--jobs") == 0 && i + 1 < argc) {
			options.jobs = atoi(argv[++i]);
			if (options.jobs < 1) {
				fprintf(stderr, "[aeron_gltf_cook] --jobs must be 1 or more\n");
				return 2;
			}
		} else if (strcmp(a, "--only") == 0 && i + 1 < argc) {
			options.only = argv[++i];
		} else if (strcmp(a, "--zstd-level") == 0 && i + 1 < argc) {
			options.cook.zstd_level = atoi(argv[++i]);
			if (options.cook.zstd_level < 1 || options.cook.zstd_level > 22) {
				fprintf(stderr, "[aeron_gltf_cook] --zstd-level must be 1 to 22\n");
				return 2;
			}
		} else if (strcmp(a, "--verbose") == 0) {
			options.cook.verbose = true;
			ToolLog_SetDetails(1);
		} else {
			fprintf(stderr, "[aeron_gltf_cook] unknown arg '%s'\n", a);
			usage();
		}
	}
	if (!options.project || !options.mod)
		usage();
	/* Set once, before the cooks run at once. */
	if (!ktx2_set_zstd_level(options.cook.zstd_level)) {
		fprintf(stderr, "[aeron_gltf_cook] invalid zstd level %d\n", options.cook.zstd_level);
		return 2;
	}
	return ProjectBuild_Run(&options) ? 0 : 1;
}

/* Reads the whole file. The caller frees *bytes. */
static bool read_whole_file(const char* path, uint8_t** bytes, size_t* size) {
	FILE* file = fopen(path, "rb");
	long length = -1;
	*bytes = NULL;
	if (file && fseek(file, 0, SEEK_END) == 0)
		length = ftell(file);
	if (file && length > 0 && fseek(file, 0, SEEK_SET) == 0 && (*bytes = malloc((size_t)length)) != NULL &&
		fread(*bytes, 1, (size_t)length, file) != (size_t)length) {
		free(*bytes);
		*bytes = NULL;
	}
	if (file)
		fclose(file);
	*size = *bytes ? (size_t)length : 0;
	return *bytes != NULL;
}

/* Reads the value of --light-samples or --hot-samples, at argv[*i], into
 * `samples`. Returns false, with a message, when it isn't a whole number of
 * 1 or more. */
static bool read_samples_option(int argc, char** argv, int* i, AeronEmissiveLightSamples* samples) {
	const char* name = argv[*i];
	char* end = NULL;
	const long value = *i + 1 < argc ? strtol(argv[*i + 1], &end, 10) : 0;
	if (*i + 1 >= argc || end == argv[*i + 1] || *end || value < 1 || value > 1L << 24) {
		fprintf(stderr, "[aeron_gltf_cook] %s takes a whole number from 1 to %ld\n", name, 1L << 24);
		return false;
	}
	++*i;
	if (strcmp(name, "--light-samples") == 0)
		samples->samples = (uint32_t)value;
	else
		samples->hot_samples = (uint32_t)value;
	return true;
}

static bool read_eye(const char* text, float eye[3]) {
	char* end = NULL;
	for (int i = 0; i < 3; ++i) {
		eye[i] = strtof(text, &end);
		if (end == text || !isfinite(eye[i]) || *end != (i < 2 ? ',' : '\0'))
			return false;
		text = end + 1;
	}
	return true;
}

/* Reads the denoiser's weights. The caller frees *weights. Returns false and
 * logs an error on failure. */
static bool read_denoiser(uint8_t** weights, size_t* size) {
	char path[4096];
	if (cnn_network_path(AERON_EMISSIVE_LIGHT_DENOISER, path, sizeof path) &&
		read_whole_file(path, weights, size))
		return true;
	ToolLog_Write(TOOL_LOG_ERROR,
				  "[aeron_gltf_cook] can't read the denoiser's weights, %s, in networks/ "
				  "beside the program",
				  AERON_EMISSIVE_LIGHT_DENOISER);
	return false;
}

/* Returns false and logs an error on failure. */
static bool hash_denoiser(uint64_t hash[2]) {
	uint8_t* weights = NULL;
	size_t size = 0;
	if (!read_denoiser(&weights, &size))
		return false;
	aeron_emissive_light_denoiser_hash(weights, size, hash);
	free(weights);
	return true;
}

/* Returns NULL and logs an error on failure. */
static AeronEmissiveLightGpu* open_light_gpu(void) {
	uint8_t* denoiser = NULL;
	size_t size = 0;
	if (!read_denoiser(&denoiser, &size))
		return NULL;
	AeronEmissiveLightGpu* gpu = aeron_emissive_light_gpu_open(denoiser, size);
	free(denoiser);
	return gpu;
}

static void print_hash(const uint64_t hash[2], const char* name) {
	printf("%016llx%016llx  %s\n", (unsigned long long)hash[1], (unsigned long long)hash[0], name);
}

static void print_light_part(void* user, const char* name, const uint64_t hash[2]) {
	(void)user;
	print_hash(hash, name);
}

/* Opens a model so that the key functions print each part of its keys. Also
 * hashes the denoiser's weights, which the key functions need. Returns NULL and
 * logs an error on failure. */
static LightInputs* open_light_inputs(const uint8_t* glb, size_t size, const char* effects_dir,
									  uint64_t denoiser[2]) {
	return hash_denoiser(denoiser) ? light_inputs_open(glb, size, effects_dir, print_light_part, NULL) : NULL;
}

static int print_emissive_inputs(const uint8_t* glb, size_t size, const char* effects_dir,
								 const AeronEmissiveLightHints* hints,
								 const AeronEmissiveLightSamples* samples, bool force) {
	uint64_t denoiser[2], key[2];
	LightInputs* inputs = open_light_inputs(glb, size, effects_dir, denoiser);
	const bool ok = inputs && light_inputs_emissive_key(inputs, denoiser, hints, samples, force, key);
	if (ok)
		print_hash(key, "key");
	light_inputs_close(inputs);
	return ok ? 0 : 1;
}

static int print_interior_inputs(const uint8_t* glb, size_t size, const char* effects_dir,
								 const InteriorEntry* entry, const AeronEmissiveLightSamples* samples) {
	uint64_t denoiser[2], key[2];
	LightInputs* inputs = open_light_inputs(glb, size, effects_dir, denoiser);
	const bool ok = inputs && light_inputs_interior_key(inputs, denoiser, entry, samples, key);
	if (ok)
		print_hash(key, "key");
	light_inputs_close(inputs);
	return ok ? 0 : 1;
}

/* Bakes the emissive light of the model at argv[2] in place
 * (emissive_light.h). When `inputs` is true, prints the parts of the key
 * instead. */
static int bake_emissive_light(int argc, char** argv, bool inputs) {
	const char* model = argc > 2 ? argv[2] : NULL;
	const char* effects_dir = NULL;
	const char* craft = NULL;
	bool force = false;
	int threads = Aeron_CpuThreadCount();
	AeronEmissiveLightHints hints;
	memset(&hints, 0, sizeof hints);
	AeronEmissiveLightSamples samples = { 0 };
	if (!model || model[0] == '-')
		usage();
	for (int i = 3; i < argc; i++) {
		const char* a = argv[i];
		if (strcmp(a, "--effects-dir") == 0 && i + 1 < argc) {
			effects_dir = argv[++i];
		} else if (strcmp(a, "--craft") == 0 && i + 1 < argc) {
			craft = argv[++i];
		} else if (strcmp(a, "--eye") == 0 && i + 1 < argc) {
			float eye[3];
			if (!read_eye(argv[++i], eye)) {
				fprintf(stderr, "[aeron_gltf_cook] --eye takes three numbers: right,forward,up\n");
				return 2;
			}
			aeron_emissive_light_eye_from_craft_type(eye, &hints);
		} else if (strcmp(a, "--light-samples") == 0 || strcmp(a, "--hot-samples") == 0) {
			if (!read_samples_option(argc, argv, &i, &samples))
				return 2;
		} else if (strcmp(a, "--force") == 0) {
			force = true;
		} else if (strcmp(a, "--threads") == 0 && i + 1 < argc) {
			threads = atoi(argv[++i]);
			if (threads < 1) {
				fprintf(stderr, "[aeron_gltf_cook] --threads must be 1 or more\n");
				return 2;
			}
		} else if (strcmp(a, "--verbose") == 0) {
			ToolLog_SetDetails(1);
		} else {
			fprintf(stderr, "[aeron_gltf_cook] unknown arg '%s'\n", a);
			usage();
		}
	}
	struct stat st;
	if (effects_dir && (stat(effects_dir, &st) != 0 || !S_ISDIR(st.st_mode))) {
		fprintf(stderr, "[aeron_gltf_cook] effects folder not found: %s\n", effects_dir);
		return 2;
	}
	uint8_t* bytes = NULL;
	size_t size = 0;
	if (craft) {
		const bool read = read_whole_file(craft, &bytes, &size);
		if (!read || !aeron_emissive_light_craft_hints(bytes, size, &hints)) {
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] %s %s",
						  read ? "can't load the craft model" : "can't read", craft);
			free(bytes);
			return 1;
		}
		free(bytes);
	}
	if (!read_whole_file(model, &bytes, &size)) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't read %s", model);
		return 1;
	}
	if (inputs) {
		const int status = print_emissive_inputs(bytes, size, effects_dir, &hints, &samples, force);
		free(bytes);
		return status;
	}
	uint8_t* out = NULL;
	size_t out_size = 0;
	AeronEmissiveLightReport report;
	AeronEmissiveLightGpu* gpu = open_light_gpu();
	if (!gpu) {
		free(bytes);
		return 1;
	}
	const AeronEmissiveLightResult result = aeron_gltf_cook_emissive_light(
		bytes, size, effects_dir, &hints, &samples, threads, gpu, force, &out, &out_size, &report);
	aeron_emissive_light_gpu_close(gpu);
	free(bytes);
	bool ok = result != AERON_EMISSIVE_LIGHT_FAILED;
	if (result == AERON_EMISSIVE_LIGHT_NOT_WANTED)
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] %s: the model's root has no `emissiveLight` key, so it isn't baked. "
					  "--force bakes it.",
					  model);
	if (result == AERON_EMISSIVE_LIGHT_EMPTY)
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] %s: no surface gets light, so the model has no emissive light",
					  model);
	if (result == AERON_EMISSIVE_LIGHT_BAKED) {
		char seen[96] = "no eye";
		if (report.surface_share >= 0.0)
			snprintf(seen, sizeof seen, "the model fills %.0f%% of the eye's view, %u head positions",
					 100.0 * report.surface_share, report.head_positions);
		ToolLog_Write(
			TOOL_LOG_INFO,
			"[aeron_gltf_cook] %s: %u emitters (%u static, %u lamp groups in %u animated materials, %u "
			"screens); %s; %u triangles in %u charts; lightmap %u x %u, texels of %.2f cm, %u texels "
			"(%.0f%% full), %u tiles, %u entries, %.1f MiB of light; block %.1f MiB",
			model, report.emitters, report.static_emitters, report.lamp_groups, report.animated_materials,
			report.screens, seen, report.triangles, report.charts, report.width, report.height,
			100.0 * report.texel, report.texels,
			100.0 * report.texels / ((double)report.width * report.height), report.tiles, report.entries,
			report.data_bytes / 1048576.0, report.block_size / 1048576.0);
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] %s: emitters %.2f s, sight test %.2f s, xatlas %.2f s, light %.2f s "
					  "(%llu rays, bounce %.2f s with %llu rays, sky visibility %.2f s with %llu rays, "
					  "denoising %.2f s), %.2f s in all",
					  model, report.emitter_seconds, report.sight_seconds, report.xatlas_seconds,
					  report.light_seconds, (unsigned long long)report.light_rays, report.bounce_seconds,
					  (unsigned long long)report.bounce_rays, report.sky_seconds,
					  (unsigned long long)report.sky_rays, report.denoise_seconds, report.seconds);
		if (report.missing_frames)
			ToolLog_Write(
				TOOL_LOG_WARNING,
				"[aeron_gltf_cook] %s: %u flipbook frames aren't in their effect library, so the bake "
				"used their material's static emission for them. Check --effects-dir.",
				model, report.missing_frames);
	}
	if (out)
		ok = aeron_gltf_cook_replace_file(model, out, out_size);
	free(out);
	return ok ? 0 : 1;
}

/* Reads a bake's key from its 32 hex digits, the high half first. */
static bool read_key(const char* text, uint64_t key[2]) {
	if (strlen(text) != 32 || strspn(text, "0123456789abcdefABCDEF") != 32)
		return false;
	char high[17] = { 0 };
	memcpy(high, text, 16);
	key[1] = strtoull(high, NULL, 16);
	key[0] = strtoull(text + 16, NULL, 16);
	return true;
}

/* Writes the ship lights of several packs into a model in place. `first` is
 * the pack of the default look. */
static int attach_ship_packs(const char* model, const char* first, const char* const* more, int more_count) {
	ShipLightPack packs[SHIP_LIGHT_MAX_LOOKS + 1] = { 0 };
	const uint32_t count = (uint32_t)more_count + 1;
	uint8_t *bytes = NULL, *out = NULL;
	size_t size = 0, out_size = 0;
	char error[256];
	bool ok = read_whole_file(model, &bytes, &size);
	if (!ok)
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't read %s", model);
	for (uint32_t i = 0; i < count && ok; ++i) {
		const char* path = i ? more[i - 1] : first;
		uint8_t* pack = NULL;
		ok = read_whole_file(path, &pack, &packs[i].size);
		packs[i].bytes = pack;
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't read %s", path);
	}
	if (ok) {
		ok = ship_light_write(bytes, size, packs, count, &out, &out_size, error, sizeof error);
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] %s: the light packs are refused: %s", model,
						  error);
	}
	if (ok) {
		ok = aeron_gltf_cook_replace_file(model, out, out_size);
		if (ok)
			ToolLog_Write(TOOL_LOG_INFO, "[aeron_gltf_cook] %s: light added from %u packs", model, count);
	}
	for (uint32_t i = 0; i < count; ++i)
		free((void*)packs[i].bytes);
	free(out);
	free(bytes);
	return ok ? 0 : 1;
}

/* Runs --light-pack-extract, which writes the light pack of a baked model,
 * and --light-pack-attach, which writes a pack's light into a model in
 * place. */
static int light_pack(int argc, char** argv) {
	const bool extract = strcmp(argv[1], "--light-pack-extract") == 0;
	const char* model = argc > 2 ? argv[2] : NULL;
	const char* pack = NULL;
	const char* more[SHIP_LIGHT_MAX_LOOKS]; /* without the first pack */
	int more_count = 0;
	uint64_t key[2] = { 0, 0 };
	bool has_key = false;
	int i = 3;
	if (!model || model[0] == '-')
		usage();
	if (!extract) {
		if (argc < 4 || argv[3][0] == '-')
			usage();
		pack = argv[i++];
		while (i < argc && argv[i][0] != '-' && more_count < SHIP_LIGHT_MAX_LOOKS)
			more[more_count++] = argv[i++];
	}
	for (; i < argc; i++) {
		const char* a = argv[i];
		if (strcmp(a, "--key") == 0 && i + 1 < argc) {
			if (!read_key(argv[++i], key)) {
				fprintf(stderr, "[aeron_gltf_cook] --key takes the 32 hex digits of a bake's key\n");
				return 2;
			}
			has_key = true;
		} else if (extract && strcmp(a, "--out") == 0 && i + 1 < argc) {
			pack = argv[++i];
		} else {
			fprintf(stderr, "[aeron_gltf_cook] unknown arg '%s'\n", a);
			usage();
		}
	}
	if (extract ? !has_key || !pack : has_key && more_count)
		usage();
	if (more_count)
		return attach_ship_packs(model, pack, more, more_count);
	uint8_t *bytes = NULL, *pack_bytes = NULL, *out = NULL;
	size_t size = 0, pack_size = 0, out_size = 0;
	char error[256];
	bool ok = false;
	if (!read_whole_file(model, &bytes, &size)) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't read %s", model);
	} else if (extract) {
		if (!aeron_gltf_cook_baked_light_extract(bytes, size, key, &out, &out_size, error, sizeof error))
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] %s: %s", model, error);
		else if ((ok = aeron_gltf_cook_replace_file(pack, out, out_size)))
			ToolLog_Write(TOOL_LOG_INFO, "[aeron_gltf_cook] %s: light pack of %.1f MiB written to %s", model,
						  out_size / 1048576.0, pack);
	} else if (!read_whole_file(pack, &pack_bytes, &pack_size)) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't read %s", pack);
	} else {
		bool has_light = false;
		if (!aeron_gltf_cook_baked_light_attach(bytes, size, pack_bytes, pack_size, has_key ? key : NULL,
												&out, &out_size, &has_light, error, sizeof error)) {
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] %s: the light pack %s is refused: %s", model,
						  pack, error);
		} else if (!has_light) {
			ok = true;
			ToolLog_Write(TOOL_LOG_INFO,
						  "[aeron_gltf_cook] %s: %s says that the bake found no light, so the model isn't "
						  "changed",
						  model, pack);
		} else if ((ok = aeron_gltf_cook_replace_file(model, out, out_size))) {
			ToolLog_Write(TOOL_LOG_INFO, "[aeron_gltf_cook] %s: light added from %s", model, pack);
		}
	}
	free(out);
	free(pack_bytes);
	free(bytes);
	return ok ? 0 : 1;
}

/* The file name of `path` without its folder and extension. */
static void model_name(const char* path, char* out, size_t size) {
	const char* slash = strrchr(path, '/');
	const char* backslash = strrchr(path, '\\');
	const char* name = slash && (!backslash || slash > backslash) ? slash + 1
					   : backslash                                ? backslash + 1
																  : path;
	snprintf(out, size, "%s", name);
	char* dot = strrchr(out, '.');
	if (dot && dot != out)
		*dot = '\0';
}

static const char* floor_reflection_text(InteriorFloorReflection reflection) {
	switch (reflection) {
		case INTERIOR_FLOOR_REFLECTION_ON:
			return "on";
		case INTERIOR_FLOOR_REFLECTION_OFF:
			return "off";
		case INTERIOR_FLOOR_REFLECTION_AUTO:
			break;
	}
	return "automatic";
}

/* Bakes the interior light of the model at `path`: its probes and its
 * lightmap (interior_light.h). `gpu` is NULL when it didn't open. */
static int bake_interior(const char* path, const char* name, const Interior* interior,
						 const InteriorEntry* entry, const AeronEmissiveLightSamples* samples,
						 const char* effects_dir, int threads, const char* debug_dir, bool force,
						 AeronEmissiveLightGpu* gpu) {
	uint8_t* bytes = NULL;
	size_t size = 0;
	if (!read_whole_file(path, &bytes, &size)) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't read %s", path);
		return 1;
	}
	uint8_t* out = NULL;
	size_t out_size = 0;
	InteriorLightReport report;
	InteriorLightResult result = INTERIOR_LIGHT_FAILED;
	if (gpu)
		result = interior_light_bake_glb(bytes, size, name, interior, entry, samples, effects_dir, threads,
										 gpu, debug_dir, force, &out, &out_size, &report);
	if (result == INTERIOR_LIGHT_KEPT)
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] interior light: %s: the model already has probes from another bake, "
					  "so it keeps them. Use --force to replace them.",
					  name);
	else if (result == INTERIOR_LIGHT_DARK)
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] interior light: %s: no emissive surface lights the interior", name);
	else if (result == INTERIOR_LIGHT_BAKED)
		ToolLog_Write(TOOL_LOG_INFO, "[aeron_gltf_cook] interior light: %s: baked in %.1f s: %s", name,
					  report.seconds, report.summary);
	bool ok = result != INTERIOR_LIGHT_FAILED;
	if (result == INTERIOR_LIGHT_BAKED) {
		ok = aeron_gltf_cook_replace_file(path, out, out_size);
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't write %s", path);
	}
	free(out);
	free(bytes);
	return ok ? 0 : 1;
}

/* Splits the value of --skip-tags, a list of tags with commas between them,
 * into `names`. It writes over the commas in `list`. Returns false, with a
 * message, on an empty or malformed tag or on too many tags. */
static bool read_skip_tags(char* list, const char** names, uint32_t capacity, uint32_t* count) {
	*count = 0;
	for (char* tag = list; tag;) {
		char* comma = strchr(tag, ',');
		if (comma)
			*comma = '\0';
		if (!Aeron_FlightTagValid(tag)) {
			fprintf(stderr, "[aeron_gltf_cook] --skip-tags: '%s' isn't a tag\n", tag);
			return false;
		}
		if (*count == capacity) {
			fprintf(stderr, "[aeron_gltf_cook] --skip-tags takes %u tags at most\n", capacity);
			return false;
		}
		names[(*count)++] = tag;
		tag = comma ? comma + 1 : NULL;
	}
	return true;
}

typedef struct ShipLightOptions {
	const char* path;
	const char* craft;
	const char* effects_dir;
	const char* debug_dir;
	const char* tag_names[AERON_FLIGHT_TAG_GROUP_MAX];
	ShipLightSkippedTags skipped;
	const char* profiles[SHIP_LIGHT_MAX_LOOKS];
	int profile_count;
	bool remove, print_key;
	int threads;
	AeronEmissiveLightSamples samples;
} ShipLightOptions;

typedef struct ShipLook {
	const char* option; /* from --look, or NULL for the default look */
	char name[320];     /* for messages, such as "corvette2@freedom" */
	AeronFlightLook look;
	uint64_t key[2];
	uint8_t* pack;
	size_t pack_size;
} ShipLook;

/* Reads the options of --ship-light. Returns 0, or the program's exit code
 * after a message. */
static int read_ship_light_options(int argc, char** argv, ShipLightOptions* o) {
	memset(o, 0, sizeof *o);
	o->path = argc > 2 ? argv[2] : NULL;
	o->threads = Aeron_CpuThreadCount();
	o->skipped.names = o->tag_names;
	if (!o->path || o->path[0] == '-')
		usage();
	for (int i = 3; i < argc; i++) {
		const char* a = argv[i];
		if (strcmp(a, "--craft") == 0 && i + 1 < argc) {
			o->craft = argv[++i];
		} else if (strcmp(a, "--look") == 0 && i + 1 < argc) {
			if (o->profile_count == SHIP_LIGHT_MAX_LOOKS) {
				fprintf(stderr, "[aeron_gltf_cook] --look can be given %d times at most\n",
						SHIP_LIGHT_MAX_LOOKS);
				return 2;
			}
			o->profiles[o->profile_count++] = argv[++i];
		} else if (strcmp(a, "--skip-tags") == 0 && i + 1 < argc) {
			if (!read_skip_tags(argv[++i], o->tag_names, AERON_FLIGHT_TAG_GROUP_MAX, &o->skipped.count))
				return 2;
		} else if (strcmp(a, "--effects-dir") == 0 && i + 1 < argc) {
			o->effects_dir = argv[++i];
		} else if (strcmp(a, "--debug-dir") == 0 && i + 1 < argc) {
			o->debug_dir = argv[++i];
		} else if (strcmp(a, "--light-samples") == 0 || strcmp(a, "--hot-samples") == 0) {
			if (!read_samples_option(argc, argv, &i, &o->samples))
				return 2;
		} else if (strcmp(a, "--remove") == 0) {
			o->remove = true;
		} else if (strcmp(a, "--print-key") == 0) {
			o->print_key = true;
		} else if (strcmp(a, "--threads") == 0 && i + 1 < argc) {
			o->threads = atoi(argv[++i]);
			if (o->threads < 1) {
				fprintf(stderr, "[aeron_gltf_cook] --threads must be 1 or more\n");
				return 2;
			}
		} else if (strcmp(a, "--verbose") == 0) {
			ToolLog_SetDetails(1);
		} else {
			fprintf(stderr, "[aeron_gltf_cook] unknown arg '%s'\n", a);
			usage();
		}
	}
	struct stat st;
	if (o->effects_dir && (stat(o->effects_dir, &st) != 0 || !S_ISDIR(st.st_mode))) {
		fprintf(stderr, "[aeron_gltf_cook] effects folder not found: %s\n", o->effects_dir);
		return 2;
	}
	return 0;
}

/* Reads a look from the text of a --look option, "<profile>" or
 * "<profile>/<skin>". `json` is the JSON of the model with the profiles.
 * Returns false after a message. */
static bool read_ship_look(const char* option, const char* source, const char* json, size_t json_size,
						   const ShipLightSkins* skins, AeronFlightLook* look) {
	char profile[256];
	const size_t length = strcspn(option, "/");
	uint32_t variant = 0;
	snprintf(profile, sizeof profile, "%.*s", (int)length, option);
	if (!json || !ship_light_profile_look(json, json_size, profile, look)) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] ship light: %s has no profile '%s'", source,
					  profile);
		return false;
	}
	if (!option[length])
		return true;
	if (!ship_light_find_skin(skins, option + length + 1, &variant)) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] ship light: the model has no skin '%s'",
					  option + length + 1);
		return false;
	}
	ship_light_group_variants(skins, ship_light_skin_group(skins, variant), look->variants);
	return true;
}

/* Finds the looks to bake: the default one, then those of --look. A look
 * that is the same as an earlier one is left out. Returns their number, or 0
 * after an error. */
static int find_ship_looks(const ShipLightOptions* o, const char* model, const uint8_t* glb, size_t size,
						   ShipLook* looks) {
	const char* source = o->craft ? o->craft : o->path;
	size_t json_size = 0;
	uint64_t denoiser[2];
	if (!hash_denoiser(denoiser))
		return 0;
	ShipLightSkins skins;
	if (!ship_light_read_skins(glb, size, model, &o->skipped, o->effects_dir, &skins))
		return 0;
	LightInputs* inputs = light_inputs_open(glb, size, o->effects_dir, NULL, NULL);
	char* json = GltfJson_Read(source, &json_size);
	int count = 0;
	for (int i = -1; inputs && i < o->profile_count; ++i) {
		const char* option = i < 0 ? "Default" : o->profiles[i];
		ShipLook* look = &looks[count];
		memset(look, 0, sizeof *look);
		look->option = i < 0 ? NULL : option;
		snprintf(look->name, sizeof look->name, i < 0 ? "%s" : "%s@%s", model, option);
		if (!read_ship_look(option, source, json, json_size, &skins, &look->look)) {
			count = 0;
			break;
		}
		if (!light_inputs_ship_key(inputs, denoiser, &look->look, &o->skipped, &o->samples, look->key)) {
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] ship light: %s: can't compute the key", model);
			count = 0;
			break;
		}
		const ShipLook* same = NULL;
		for (int k = 0; k < count && !same; ++k)
			if (memcmp(looks[k].key, look->key, sizeof look->key) == 0)
				same = &looks[k];
		if (same)
			ToolLog_Write(TOOL_LOG_INFO,
						  "[aeron_gltf_cook] ship light: %s looks nearly the same as %s, so they share one "
						  "lightmap",
						  look->name, same->name);
		else
			++count;
	}
	free(json);
	light_inputs_close(inputs);
	ship_light_free_skins(&skins);
	return count;
}

/* Bakes the looks and writes their lights into the model. A model without a
 * light for its default look gets none at all. Returns false after an
 * error. *out stays NULL when the model's file doesn't change. */
static bool bake_ship_looks(const ShipLightOptions* o, const char* name, const uint8_t* glb, size_t size,
							ShipLook* looks, int count, uint8_t** out, size_t* out_size) {
	char error[256];
	ShipLightPack packs[SHIP_LIGHT_MAX_LOOKS + 1];
	uint32_t pack_count = 0;
	ShipLightResult result = SHIP_LIGHT_FAILED;
	AeronEmissiveLightGpu* gpu = open_light_gpu();
	ShipLightModel* model =
		gpu ? ship_light_open(glb, size, name, &o->skipped, o->effects_dir, &result) : NULL;
	for (int i = 0; model && i < count; ++i) {
		ShipLightReport report;
		ShipLook* look = &looks[i];
		result = ship_light_bake(model, look->name, &look->look, look->key, &o->samples, o->threads, gpu,
								 o->debug_dir, &look->pack, &look->pack_size, &report);
		if (result == SHIP_LIGHT_BAKED) {
			packs[pack_count++] = (ShipLightPack) { look->pack, look->pack_size };
			ToolLog_Write(TOOL_LOG_INFO, "[aeron_gltf_cook] ship light: %s: baked in %.1f s: %s", look->name,
						  report.seconds, report.summary);
		} else if (result == SHIP_LIGHT_NO_SURFACE) {
			ToolLog_Write(TOOL_LOG_INFO,
						  "[aeron_gltf_cook] ship light: %s: no surface can get texels, so it has no ship "
						  "light",
						  look->name);
		} else if (result == SHIP_LIGHT_TOO_LARGE) {
			ToolLog_Write(TOOL_LOG_INFO,
						  "[aeron_gltf_cook] ship light: %s: the model is too large for a lightmap, so it "
						  "has no ship light",
						  look->name);
		}
		if (result == SHIP_LIGHT_FAILED || !pack_count)
			break;
	}
	if (!model && result == SHIP_LIGHT_KEPT)
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] ship light: %s: the model has the light block of another bake, "
					  "so it keeps it and gets no ship light",
					  name);
	else if (!model && result == SHIP_LIGHT_NO_SURFACE)
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] ship light: %s: the model has no triangle, so it has no ship light",
					  name);
	ship_light_close(model);
	aeron_emissive_light_gpu_close(gpu);
	if (result == SHIP_LIGHT_FAILED)
		return false;
	if (!pack_count && result == SHIP_LIGHT_KEPT)
		return true;
	bool removed = false;
	const bool ok =
		pack_count
			? ship_light_write(glb, size, packs, pack_count, out, out_size, error, sizeof error)
			: aeron_gltf_cook_remove_ship_light(glb, size, out, out_size, &removed, error, sizeof error);
	if (!ok)
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] ship light: %s: %s", name, error);
	if (ok && !pack_count && !removed) {
		free(*out);
		*out = NULL;
	}
	return ok;
}

static bool print_ship_inputs(const ShipLightOptions* o, const uint8_t* glb, size_t size,
							  const ShipLook* looks, int count) {
	uint64_t denoiser[2];
	LightInputs* inputs = open_light_inputs(glb, size, o->effects_dir, denoiser);
	bool ok = inputs != NULL;
	for (int i = 0; ok && i < count; ++i) {
		uint64_t key[2];
		if (count > 1)
			printf("%s%s\n", i ? "\n" : "", looks[i].name);
		ok = light_inputs_ship_key(inputs, denoiser, &looks[i].look, &o->skipped, &o->samples, key);
		if (ok)
			print_hash(key, "key");
	}
	light_inputs_close(inputs);
	return ok;
}

/* Bakes the ship light of the model at argv[2] in place (ship_light.h),
 * removes it with --remove, or prints the keys of the bakes with
 * --print-key. When `inputs` is true, prints the parts of the keys instead. */
static int bake_ship_light(int argc, char** argv, bool inputs) {
	ShipLightOptions o;
	const int bad = read_ship_light_options(argc, argv, &o);
	if (bad)
		return bad;
	uint8_t* bytes = NULL;
	size_t size = 0;
	if (!read_whole_file(o.path, &bytes, &size)) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't read %s", o.path);
		return 1;
	}
	char name[256];
	model_name(o.path, name, sizeof name);
	uint8_t* out = NULL;
	size_t out_size = 0;
	bool ok = false;
	if (o.remove && !o.print_key && !inputs) {
		char error[256];
		bool removed = false;
		ok = aeron_gltf_cook_remove_ship_light(bytes, size, &out, &out_size, &removed, error, sizeof error);
		if (!ok) {
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] ship light: %s: %s", name, error);
		} else if (!removed) {
			ToolLog_Write(TOOL_LOG_INFO, "[aeron_gltf_cook] ship light: %s: the model has no ship light",
						  name);
			/* The file stays as it is. */
			free(out);
			out = NULL;
		} else {
			ToolLog_Write(TOOL_LOG_INFO, "[aeron_gltf_cook] ship light: %s: removed", name);
		}
	} else {
		ShipLook* looks = calloc(SHIP_LIGHT_MAX_LOOKS + 1, sizeof *looks);
		const int count = looks ? find_ship_looks(&o, name, bytes, size, looks) : 0;
		ok = count > 0;
		if (ok && inputs)
			ok = print_ship_inputs(&o, bytes, size, looks, count);
		else if (ok && o.print_key)
			for (int i = 0; i < count; ++i)
				printf("%016llx%016llx%s%s\n", (unsigned long long)looks[i].key[1],
					   (unsigned long long)looks[i].key[0], looks[i].option ? " " : "",
					   looks[i].option ? looks[i].option : "");
		else if (ok)
			ok = bake_ship_looks(&o, name, bytes, size, looks, count, &out, &out_size);
		for (int i = 0; i < count; ++i)
			free(looks[i].pack);
		free(looks);
	}
	if (ok && out) {
		ok = aeron_gltf_cook_replace_file(o.path, out, out_size);
		if (!ok)
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't write %s", o.path);
	}
	free(out);
	free(bytes);
	return ok ? 0 : 1;
}

static int report_interior(const char* path, const char* name, uint64_t geometry, InteriorResult result,
						   Interior* interior, const InteriorEntry* entry,
						   const AeronEmissiveLightSamples* samples, const char* effects_dir, int threads,
						   const char* debug_dir, bool find_only, bool force, AeronEmissiveLightGpu* gpu);

/* Finds the interior of the model at argv[2], and bakes its light in place
 * (interior_light.h) unless --find-only is given. When `inputs` is true, prints
 * the parts of the key instead. */
static int find_interior(int argc, char** argv, bool inputs) {
	const char* path = argc > 2 ? argv[2] : NULL;
	const char* settings_path = NULL;
	const char* opt_path = NULL;
	const char* effects_dir = NULL;
	const char* debug_dir = NULL;
	bool find_only = false, force = false, cpu_search = false;
	int threads = Aeron_CpuThreadCount();
	AeronEmissiveLightSamples samples = { 0 };
	if (!path || path[0] == '-')
		usage();
	for (int i = 3; i < argc; i++) {
		const char* a = argv[i];
		if (strcmp(a, "--find-only") == 0) {
			find_only = true;
		} else if (strcmp(a, "--cpu-search") == 0) {
			cpu_search = true;
		} else if (strcmp(a, "--settings") == 0 && i + 1 < argc) {
			settings_path = argv[++i];
		} else if (strcmp(a, "--opt") == 0 && i + 1 < argc) {
			opt_path = argv[++i];
		} else if (strcmp(a, "--effects-dir") == 0 && i + 1 < argc) {
			effects_dir = argv[++i];
		} else if (strcmp(a, "--debug-dir") == 0 && i + 1 < argc) {
			debug_dir = argv[++i];
		} else if (strcmp(a, "--light-samples") == 0 || strcmp(a, "--hot-samples") == 0) {
			if (!read_samples_option(argc, argv, &i, &samples))
				return 2;
		} else if (strcmp(a, "--force") == 0) {
			force = true;
		} else if (strcmp(a, "--threads") == 0 && i + 1 < argc) {
			threads = atoi(argv[++i]);
			if (threads < 1) {
				fprintf(stderr, "[aeron_gltf_cook] --threads must be 1 or more\n");
				return 2;
			}
		} else if (strcmp(a, "--verbose") == 0) {
			ToolLog_SetDetails(1);
		} else {
			fprintf(stderr, "[aeron_gltf_cook] unknown arg '%s'\n", a);
			usage();
		}
	}
	/* The settings file names a model by the geometry of its OPT file
	 * (interior_settings.h). Without --opt, no entry applies. */
	uint64_t geometry = 0;
	if (opt_path) {
		opt_error_t opt_error;
		opt_file_t* opt = opt_load_file(opt_path, &opt_error);
		if (!opt) {
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] %s", opt_error.msg);
			return 1;
		}
		geometry = opt_geometry_hash(opt);
		opt_free(opt);
	}
	InteriorSettings* settings = NULL;
	if (settings_path) {
		char error[512];
		settings = interior_settings_load(settings_path, error, sizeof error);
		if (!settings) {
			ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] %s", error);
			return 1;
		}
	}
	uint8_t* bytes = NULL;
	size_t size = 0;
	if (!read_whole_file(path, &bytes, &size)) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] can't read %s", path);
		interior_settings_free(settings);
		return 1;
	}
	char name[256];
	model_name(path, name, sizeof name);
	if (inputs) {
		InteriorEntry found;
		const bool loaded = interior_entry_glb(bytes, size, settings, name, geometry, &found);
		const int printed = loaded ? print_interior_inputs(bytes, size, effects_dir, &found, &samples) : 1;
		free(bytes);
		interior_settings_free(settings);
		return printed;
	}
	/* The search and the bake share the GPU. The bake needs it, and the
	 * search runs on the CPU without it. */
	AeronEmissiveLightGpu* gpu = find_only && cpu_search ? NULL : open_light_gpu();
	Interior interior;
	InteriorEntry entry;
	const InteriorResult result = interior_find_glb(bytes, size, settings, name, geometry, threads,
													cpu_search ? NULL : gpu, &interior, &entry);
	free(bytes);
	interior_settings_free(settings);
	const int status = report_interior(path, name, geometry, result, &interior, &entry, &samples, effects_dir,
									   threads, debug_dir, find_only, force, gpu);
	aeron_emissive_light_gpu_close(gpu);
	return status;
}

/* Reports the interior that find_interior found, and bakes it unless
 * `find_only` is true. */
static int report_interior(const char* path, const char* name, uint64_t geometry, InteriorResult result,
						   Interior* interior, const InteriorEntry* entry,
						   const AeronEmissiveLightSamples* samples, const char* effects_dir, int threads,
						   const char* debug_dir, bool find_only, bool force, AeronEmissiveLightGpu* gpu) {
	char geometry_text[40] = "";
	if (geometry)
		snprintf(geometry_text, sizeof geometry_text, ". Geometry: %016llx", (unsigned long long)geometry);
	if (entry->tunnel)
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] %s: the settings file lists it as a tunnel, with light strength %g",
					  name, entry->light_strength);
	const char* without_entry = entry->tunnel ? "the tunnels' settings and the model's bounds"
											  : "the default settings and the search";
	if (entry->matched && entry->bake && entry->tunnel) {
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] %s: using its settings entry (geometry %016llx): box from the %s, "
					  "light strength %g",
					  name, (unsigned long long)geometry, entry->has_box ? "file" : "model's bounds",
					  entry->light_strength);
	} else if (entry->matched && entry->bake) {
		ToolLog_Write(
			TOOL_LOG_INFO,
			"[aeron_gltf_cook] %s: using its settings entry (geometry %016llx): box from the %s, light "
			"strength %g, floor reflection %s",
			name, (unsigned long long)geometry, entry->has_box ? "file" : "search", entry->light_strength,
			floor_reflection_text(entry->floor_reflection));
	} else if (!geometry && entry->name_entries > 0) {
		ToolLog_Write(TOOL_LOG_WARNING,
					  "[aeron_gltf_cook] %s: the settings file has %u %s for this name. To use one, give "
					  "the model's OPT file with --opt. Using %s",
					  name, entry->name_entries, entry->name_entries == 1 ? "entry" : "entries",
					  without_entry);
	} else if (!entry->matched && entry->name_entries > 0) {
		ToolLog_Write(TOOL_LOG_WARNING,
					  "[aeron_gltf_cook] %s: the settings file has %u %s for this name, but none for "
					  "geometry %016llx. Using %s",
					  name, entry->name_entries, entry->name_entries == 1 ? "entry" : "entries",
					  (unsigned long long)geometry, without_entry);
	}
	switch (result) {
		case INTERIOR_FAILED:
			return 1;
		case INTERIOR_NOT_BAKED:
			ToolLog_Write(TOOL_LOG_INFO,
						  "[aeron_gltf_cook] %s: skipped, because its settings entry (geometry %016llx) "
						  "turns off the bake",
						  name, (unsigned long long)geometry);
			return 0;
		case INTERIOR_NO_START:
			ToolLog_Write(TOOL_LOG_WARNING, "[aeron_gltf_cook] %s: the model has no inside_hangar hardpoint",
						  name);
			return 1;
		case INTERIOR_OUTSIDE:
			ToolLog_Write(TOOL_LOG_WARNING,
						  "[aeron_gltf_cook] %s: no interior above the floor point. Of the rays from there, "
						  "%.0f%% leave the model and %.0f%% hit the back of a face, and the ray straight up "
						  "%s%s",
						  name, 100.0 * interior->start_escape, 100.0 * interior->start_back,
						  interior->start_covered ? "hits the model" : "leaves the model", geometry_text);
			return 1;
		case INTERIOR_FOUND:
			break;
	}
	float size_m[3], center_m[3];
	/* Round first, so that a box bottom a few centimetres above the floor
	 * point doesn't print as -0.0. */
	const float below = roundf(10.0f * (interior->floor[2] - interior->min[2])) / 10.0f + 0.0f;
	for (int k = 0; k < 3; ++k) {
		size_m[k] = interior->max[k] - interior->min[k];
		center_m[k] = 0.5f * (interior->max[k] + interior->min[k]);
	}
	if (interior->from_settings || interior->from_bounds) {
		char floor_text[64] = "";
		if (interior->has_floor)
			snprintf(floor_text, sizeof floor_text, ", bottom %.1f m below the floor point", below);
		ToolLog_Write(TOOL_LOG_INFO, "[aeron_gltf_cook] %s: interior %.0f x %.0f x %.0f m from the %s%s",
					  name, size_m[0], size_m[1], size_m[2],
					  interior->from_settings ? "settings file" : "model's bounds", floor_text);
		return find_only ? 0
						 : bake_interior(path, name, interior, entry, samples, effects_dir, threads,
										 debug_dir, force, gpu);
	}
	ToolLog_Write(TOOL_LOG_INFO,
				  "[aeron_gltf_cook] %s: interior %.0f x %.0f x %.0f m, bottom %.1f m below the floor point, "
				  "%u voxels (%.0f%% of the box), %.1fM rays, %.2f s",
				  name, size_m[0], size_m[1], size_m[2], below, interior->voxels, 100.0 * interior->filled,
				  interior->rays / 1e6, interior->seconds);
	const uint32_t problems = interior_problems(interior);
	if (problems & INTERIOR_FILL_LIMIT)
		ToolLog_Write(
			TOOL_LOG_WARNING,
			"[aeron_gltf_cook] %s: the fill stopped at its limit of %u voxels. It may have leaked out of "
			"the model",
			name, INTERIOR_MAX_VOXELS);
	if (problems & INTERIOR_SPARSE)
		ToolLog_Write(TOOL_LOG_WARNING,
					  "[aeron_gltf_cook] %s: the voxels fill only %.0f%% of the box. The fill may have "
					  "leaked out of the interior",
					  name, 100.0 * interior->filled);
	if (problems)
		ToolLog_Write(TOOL_LOG_WARNING,
					  "[aeron_gltf_cook] %s: check the interior. If it's wrong, add its box to "
					  "resources/remaster/interior_light.yaml",
					  name);
	/* The entry to copy into a settings file. It needs the hash of the OPT
	 * file's geometry. */
	if (geometry) {
		printf("%s:\n  - geometry: \"%016llx\"\n    box: { center: [%.1f, %.1f, %.1f], size: [%.1f, %.1f, "
			   "%.1f] }\n",
			   name, (unsigned long long)geometry, center_m[0], center_m[1], center_m[2], size_m[0],
			   size_m[1], size_m[2]);
		fflush(stdout);
	} else {
		ToolLog_Write(TOOL_LOG_INFO,
					  "[aeron_gltf_cook] %s: to print this box as an entry for a settings file, give the "
					  "model's OPT file with --opt",
					  name);
	}
	const int status = find_only ? 0
								 : bake_interior(path, name, interior, entry, samples, effects_dir, threads,
												 debug_dir, force, gpu);
	interior_free(interior);
	return status;
}

/* argv[1] is the bake, argv[2] is the model, and the options of the bake
 * follow. */
static int print_light_inputs(int argc, char** argv) {
	if (argc > 1 && strcmp(argv[1], "emissive") == 0)
		return bake_emissive_light(argc, argv, true);
	if (argc > 1 && strcmp(argv[1], "interior") == 0)
		return find_interior(argc, argv, true);
	if (argc > 1 && strcmp(argv[1], "ship") == 0)
		return bake_ship_light(argc, argv, true);
	usage();
	return 2;
}

int main(int argc, char** argv) {
	if (argc < 2)
		usage();
	if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)
		usage();
	if (strcmp(argv[1], "--library") == 0) {
		if ((argc != 5 && argc != 6) || strcmp(argv[3], "--out") != 0 ||
			(argc == 6 && strcmp(argv[5], "--verbose") != 0))
			usage();
		ToolLog_SetDetails(argc == 6);
		return EffectLibrary_BuildLibrary(LIBRARY_TAG, argv[2], NULL, argv[4]) != EFFECT_LIBRARY_FAILED ? 0
																										: 1;
	}
	if (strcmp(argv[1], "--build-project") == 0)
		return build_project(argc, argv);
	if (strcmp(argv[1], "--emissive-light") == 0)
		return bake_emissive_light(argc, argv, false);
	if (strcmp(argv[1], "--light-pack-extract") == 0 || strcmp(argv[1], "--light-pack-attach") == 0)
		return light_pack(argc, argv);
	if (strcmp(argv[1], "--interior-light") == 0)
		return find_interior(argc, argv, false);
	if (strcmp(argv[1], "--ship-light") == 0)
		return bake_ship_light(argc, argv, false);
	if (strcmp(argv[1], "--light-inputs") == 0)
		return print_light_inputs(argc - 1, argv + 1);
	if (strcmp(argv[1], "--library-json") == 0) {
		if (argc != 3)
			usage();
		return print_library(argv[2]) ? 0 : 1;
	}
	if (strcmp(argv[1], "--library-from-json") == 0) {
		if (argc != 4)
			usage();
		return write_library(argv[2], argv[3]) ? 0 : 1;
	}

	const char* in_path = argv[1];
	const char* out_path = NULL;
	const char* effects_dir = NULL;
	const char* project = NULL;
	const char* probes_dir = NULL;

	AeronGltfCookOptions opts;
	aeron_gltf_cook_default_options(&opts);

	for (int i = 2; i < argc; i++) {
		const char* a = argv[i];
		const int read = read_separate_pages_option(argc, argv, &i, &opts);
		if (read < 0)
			return 2;
		if (read > 0) {
			continue;
		} else if (strcmp(a, "--out") == 0 && i + 1 < argc) {
			out_path = argv[++i];
		} else if (strcmp(a, "--atlas-page") == 0 && i + 1 < argc) {
			opts.atlas_page_size = atoi(argv[++i]);
		} else if (strcmp(a, "--max-texture") == 0 && i + 1 < argc) {
			opts.max_texture_size = atoi(argv[++i]);
		} else if (strcmp(a, "--mip-min-subrect") == 0 && i + 1 < argc) {
			opts.mip_min_subrect = atoi(argv[++i]);
		} else if (strcmp(a, "--quality") == 0 && i + 1 < argc) {
			const char* q = argv[++i];
			if (strcmp(q, "fast") == 0)
				opts.bc7_quality = 0;
			else if (strcmp(q, "med") == 0)
				opts.bc7_quality = 1;
			else if (strcmp(q, "uber") == 0)
				opts.bc7_quality = 2;
			else {
				fprintf(stderr, "[aeron_gltf_cook] unknown quality '%s'\n", q);
				return 2;
			}
		} else if (strcmp(a, "--threads") == 0 && i + 1 < argc) {
			const int threads = atoi(argv[++i]);
			if (threads < 1) {
				fprintf(stderr, "[aeron_gltf_cook] --threads must be 1 or more\n");
				return 2;
			}
			bc7_codec_set_max_threads((unsigned)threads);
		} else if (strcmp(a, "--no-zstd") == 0) {
			opts.zstd_supercompress = false;
		} else if (strcmp(a, "--zstd-level") == 0 && i + 1 < argc) {
			opts.zstd_level = atoi(argv[++i]);
		} else if (strcmp(a, "--effects-dir") == 0 && i + 1 < argc) {
			effects_dir = argv[++i];
		} else if (strcmp(a, "--project") == 0 && i + 1 < argc) {
			project = argv[++i];
		} else if (strcmp(a, "--probes") == 0 && i + 1 < argc) {
			probes_dir = argv[++i];
		} else if (strcmp(a, "--verbose") == 0) {
			opts.verbose = true;
			ToolLog_SetDetails(1);
		} else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			usage();
		} else {
			fprintf(stderr, "[aeron_gltf_cook] unknown arg '%s'\n", a);
			usage();
		}
	}

	if (!out_path) {
		fprintf(stderr, "[aeron_gltf_cook] --out is required\n");
		usage();
	}
	if (opts.atlas_page_size < 128 || (opts.atlas_page_size & (opts.atlas_page_size - 1))) {
		fprintf(stderr, "[aeron_gltf_cook] --atlas-page must be a power of 2 ≥ 128 (got %d)\n",
				opts.atlas_page_size);
		return 2;
	}
	if (opts.max_texture_size < 1) {
		fprintf(stderr, "[aeron_gltf_cook] --max-texture must be ≥ 1\n");
		return 2;
	}
	if (opts.mip_min_subrect < 4 || opts.mip_min_subrect > 32 ||
		(opts.mip_min_subrect & (opts.mip_min_subrect - 1))) {
		fprintf(stderr, "[aeron_gltf_cook] --mip-min-subrect must be a power of 2 in [4, 32]\n");
		return 2;
	}
	if (opts.atlas_page_size < 8 * opts.mip_min_subrect) {
		fprintf(stderr, "[aeron_gltf_cook] --atlas-page must be at least 8 × --mip-min-subrect\n");
		return 2;
	}

	if (project && !effects_dir) {
		fprintf(stderr, "[aeron_gltf_cook] --project needs --effects-dir\n");
		return 2;
	}
	struct stat st;
	if (effects_dir && (stat(effects_dir, &st) != 0 || !S_ISDIR(st.st_mode))) {
		fprintf(stderr, "[aeron_gltf_cook] effects folder not found: %s\n", effects_dir);
		return 2;
	}
	if (project && (stat(project, &st) != 0 || !S_ISDIR(st.st_mode))) {
		fprintf(stderr, "[aeron_gltf_cook] project folder not found: %s\n", project);
		return 2;
	}

	return aeron_gltf_cook_check_materials(in_path, effects_dir, project) &&
				   aeron_gltf_cook_model(in_path, out_path, &opts, probes_dir)
			   ? 0
			   : 1;
}
