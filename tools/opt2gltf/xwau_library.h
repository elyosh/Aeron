#ifndef AERON_OPT2GLTF_XWAU_LIBRARY_H
#define AERON_OPT2GLTF_XWAU_LIBRARY_H

/*
 * Writes the effect library images of converted XWAU models into a project.
 * A project is a folder that holds the models (models/<key>/<key>.gltf) and
 * their effect libraries (effects/<library>/, animated_materials.md).
 *
 * The images are the ones named by the materials of the models, in the
 * flipbooks, damage and details of their AERON_flight_model objects. A
 * library holds images of Effects/<library>.dat in the XWAU installation. A
 * library without this DAT does not come from XWAU and is left alone. An
 * image key identifies a DAT image and how it is baked (xwau_effect_bake.h),
 * so the same key always gives the same image. <library>/<library>.yaml
 * lists the images, with the size cap and crop of each one. The inputs of
 * each image are PNGs under <library>/frames/, with XWAU's rules already
 * applied: an illumination frame becomes an emissive image and a base colour
 * image with coverage, and the tint and alpha mode are baked in. The `lava`
 * library has no DAT: the importer generates it.
 *
 * Messages go to stderr.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "xwau_config.h"

/* Raise this version number when a change, including to
 * xwau_effect_bake.c, changes the libraries made from XWAU's images (the
 * library files and their input images) for the same installation. The
 * cockpit light depends on the libraries, so the mod importer then converts
 * the models again instead of reusing them with their light. */
#define XWAU_LIBRARY_VERSION 1

struct cJSON;

/* Writes every library that the models in `inputs` use into
 * <project>/effects, and replaces the files there. Each input is a model
 * .gltf or .glb, or a project, whose models are all read. Also writes
 * <project>/effects/surface_effects.yaml, which lists the energy effects
 * and the blast mark flipbooks. Blast marks are the DAT images of group
 * 3050, which the game draws directly. Their flipbooks come from the
 * material files named after the images (Materials/dat-3050-<I>.mat).
 * Image n is named blast_mark.<n>, counting from 1. */
bool XwauLibrary_Rebuild(const char* game, const char* project, const char* const* inputs, size_t count);

/* Adds to <project>/effects the images that the model `gltf` names and that the
 * libraries of its project do not have yet. Images already there are kept as
 * they are. */
bool XwauLibrary_AddModel(const char* game, const char* project, const char* gltf);

/* ---- Libraries made in memory ----------------------------------------------
 *
 * For a mod import that keeps no sources: each library is made as its library
 * file content and its input images in memory, for the library builder
 * (EffectLibrary_BuildFromInputs), instead of being written as files. */

/* The libraries that the models of an import name. */
typedef struct XwauLibrarySet XwauLibrarySet;

/* An input image of a library: `name` is its path in the library file. */
typedef struct XwauLibraryInput {
	char name[160];
	uint8_t* rgba; /* tightly packed RGBA8; NULL once taken */
	int width, height;
} XwauLibraryInput;

/* Reads the libraries that the models in `inputs` name, as
 * XwauLibrary_Rebuild does, and writes <dir>/surface_effects.yaml. Returns
 * NULL after reporting an error. */
XwauLibrarySet* XwauLibrary_Read(const char* game, const char* const* inputs, size_t count, const char* dir);
void XwauLibrary_FreeSet(XwauLibrarySet* set);

/* The number of libraries, the name of library `index`, and the memory that
 * making its inputs takes: its DAT file and the input images. */
size_t XwauLibrary_Count(const XwauLibrarySet* set);
const char* XwauLibrary_Name(const XwauLibrarySet* set, size_t index);
size_t XwauLibrary_InputBytes(const XwauLibrarySet* set, size_t index);

/* Makes library `index`: its library file content `*library` and its input
 * images `*inputs`, which the caller frees with cJSON_Delete and
 * XwauLibrary_FreeInputs. Different libraries can be made at the same time.
 * The lava library renders its frames on `threads` threads. Returns false
 * after reporting an error. */
bool XwauLibrary_Make(const XwauLibrarySet* set, size_t index, int threads, struct cJSON** library,
					  XwauLibraryInput** inputs, size_t* count);
void XwauLibrary_FreeInputs(XwauLibraryInput* inputs, size_t count);

#endif /* AERON_OPT2GLTF_XWAU_LIBRARY_H */
