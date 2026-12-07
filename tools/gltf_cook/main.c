/*
 * aeron_gltf_cook — CLI entry point.
 *
 * Usage: aeron_gltf_cook <in.gltf> --out <out.glb> [options]
 *        aeron_gltf_cook --build-project <project> --out <mod folder> [options]
 *        aeron_gltf_cook --library <library>.yaml --out <effects dir> [--verbose]
 *        aeron_gltf_cook --library-json <library>.yaml
 *        aeron_gltf_cook --library-from-json <in.json> <library>.yaml
 *        aeron_gltf_cook --emissive-light <model.glb> [options]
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
 */

#include "bc7_codec.h"
#include "cook_model.h"
#include "effect_files.h"
#include "effect_library.h"
#include "emissive_light.h"
#include "gltf_cook.h"
#include "ktx2_writer.h"
#include "material_checks.h"
#include "project_build.h"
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
					"                       [--threads N] [--verbose]\n"

					"\n"
					"Cooks an artist-authored .gltf (PNG textures, optional\n"
					"KHR_materials_variants) into one .glb file with compressed KTX2\n"
					"atlas arrays (base_color / normal / metallic_roughness / emissive).\n"
					"The textures reference the atlases through AERON_flight_model_cooked.\n"
					"Each material's texture bindings carry a KHR_texture_transform\n"
					"that maps its UVs into its sub-rect of the atlas. It first\n"
					"checks the materials' AERON_flight_model objects (animations,\n"
					"screens). Skin layers (`skins`, `skinVariants`) become material\n"
					"variants, composited while cooking.\n"
					"\n"
					"For an AERON_flight_model asset it also adds simulation data\n"
					"(per-component collision BVH) and render data (render BVH) in\n"
					"AERON_flight_model_cooked. It then loads the result as a game would\n"
					"and fails if it does not load.\n"
					"\n"
					"Options:\n"
					"  --out <path>          Output .glb path (required).\n"
					"  --atlas-page <N>      Atlas page size per axis, a power of 2 >= 128\n"
					"                        (default 2048). Raised to fit the largest\n"
					"                        source; sources over half a page get their\n"
					"                        own page.\n"
					"  --max-texture <N>     Downscale larger sources to N (default 4096).\n"
					"  --mip-min-subrect <N> Gutter texels around each sub-rect, a power\n"
					"                        of 2 in [4, 32]; also caps mip depth\n"
					"                        (default 16).\n"
					"  --separate-pages-budget <N>\n"
					"                        Give each image of a channel a page of its own,\n"
					"                        with every mip level, when that takes at most N\n"
					"                        more texels than packing them (default 1048576).\n"
					"                        A negative N turns it off, except for a channel\n"
					"                        with one image per atlas.\n"
					"  --separate-pages-max-layers <N>\n"
					"                        At most N pages for a channel with one page per\n"
					"                        image, 1 to 4096 (default 256).\n"
					"  --quality {fast|med|uber}\n"
					"                        BC7 encoder preset (default med).\n"
					"  --threads <N>         Encode textures on at most N threads (default:\n"
					"                        one per hardware thread). Set it when several\n"
					"                        cooks run at once.\n"
					"  --no-zstd             Skip zstd supercompression on KTX2 payloads.\n"
					"  --zstd-level <N>      zstd level, 1 to 22 (default 9; 19 is about\n"
					"                        14x slower for ~6%% smaller payloads).\n"
					"  --effects-dir <dir>   Check every frame and damage stage the\n"
					"                        materials name against the libraries in <dir>.\n"
					"  --project <dir>       With --effects-dir, first build each library\n"
					"                        the materials name that the project <dir>\n"
					"                        holds, as <dir>/effects/<library>/<library>.yaml,\n"
					"                        into the effects directory (as --library does).\n"
					"  --probes <dir>        Embed the probes bake in <dir> (bake.json,\n"
					"                        probes.ktx2, grid.ktx2) as the model's probeData.\n"
					"  --verbose             Print per-channel cook progress and the detail\n"
					"                        lines, such as the use of each atlas.\n"
					"  -h, --help            Show this help.\n"
					"\n"
					"--build-project builds a project folder of the Blender add-on into a\n"
					"mod folder. It builds each effects/<library>/<library>.yaml into\n"
					"flight/effects, as --library does, and copies\n"
					"effects/surface_effects.yaml there (effects/effects.yaml in an older\n"
					"project). Then it cooks each models/<key>/<key>.gltf into\n"
					"flight/models/<key>.glb, with its probes bake when the add-on has\n"
					"made one (models/<key>/bake/probes). --jobs cooks N models at once\n"
					"(default 1), and --only cooks only the model KEY. The libraries are\n"
					"always built, since the models are checked against them.\n"
					"\n"
					"--library builds an effect library file: its images, baked by kind,\n"
					"into page arrays and an index in <effects dir>. A library whose\n"
					"index there records the same inputs (the file, its images and the\n"
					"baking version) is left as it is.\n"
					"\n"
					"--library-json prints an effect library file as JSON (for tools\n"
					"without a YAML reader), with the checks --library applies before\n"
					"reading its images. --library-from-json is its inverse: it reads\n"
					"such JSON (<in.json>, or - for stdin), checks it the same way and\n"
					"writes the file in its canonical form, keeping the leading comment\n"
					"lines of the file it replaces.\n"
					"\n"
					"--emissive-light bakes the light that a cooked model's lit surfaces\n"
					"cast on the model, such as a cockpit's panels on the cockpit, and\n"
					"writes the model again with it. The model's root needs the\n"
					"`emissiveLight` key; --force bakes a model without it. --craft gives\n"
					"the craft model of a cockpit: its pilot_eye hardpoint and the parts\n"
					"that its profiles hide. --eye gives the eye as the craft type's\n"
					"cockpit_eye_m, in metres; a pilot_eye hardpoint replaces it, as in\n"
					"the game. --effects-dir is the folder of the effect libraries that\n"
					"the materials use; without it, the bake uses the materials' static\n"
					"emission for flipbook frames. --threads bakes on at most N threads\n"
					"(default: one per hardware thread). --verbose also prints the size\n"
					"of each packing that the bake tries. The bake runs on the GPU and\n"
					"denoises the light there. Without a GPU, it runs on the CPU, which\n"
					"is many times slower.\n");
	exit(2);
}

#define LIBRARY_TAG "[aeron_gltf_cook] library"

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

static int bake_emissive_light(int argc, char** argv) {
	const char* model = argc > 2 ? argv[2] : NULL;
	const char* effects_dir = NULL;
	const char* craft = NULL;
	bool force = false;
	int threads = Aeron_CpuThreadCount();
	AeronEmissiveLightHints hints;
	memset(&hints, 0, sizeof hints);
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
	uint8_t* out = NULL;
	size_t out_size = 0;
	AeronEmissiveLightReport report;
	AeronEmissiveLightGpu* gpu = aeron_emissive_light_gpu_open();
	if (!gpu) {
		free(bytes);
		return 1;
	}
	const AeronEmissiveLightResult result = aeron_gltf_cook_emissive_light(
		bytes, size, effects_dir, &hints, threads, gpu, force, &out, &out_size, &report);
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
		ToolLog_Write(
			TOOL_LOG_INFO,
			"[aeron_gltf_cook] %s: emitters %.2f s, sight test %.2f s, xatlas %.2f s, light %.2f s (%llu rays, "
			"bounce %.2f s with %llu rays, denoising %.2f s), %.2f s in all",
			model, report.emitter_seconds, report.sight_seconds, report.xatlas_seconds, report.light_seconds,
			(unsigned long long)report.light_rays, report.bounce_seconds, (unsigned long long)report.bounce_rays,
			report.denoise_seconds, report.seconds);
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
		return bake_emissive_light(argc, argv);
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
