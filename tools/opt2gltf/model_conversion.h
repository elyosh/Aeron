#ifndef AERON_OPT2GLTF_MODEL_CONVERSION_H
#define AERON_OPT2GLTF_MODEL_CONVERSION_H

/*
 * Converts one OPT in stock or XWAU mode. Each mode turns what it knows about
 * the model into build options for the conversion (opt_gltf.h) and the data
 * that these options point to.
 *
 * The glTF carries the AERON_flight_model extension. The cooked GLB keeps it
 * and adds cooked simulation and render data. The conversion keeps the
 * component order and, for every mesh, its type, explosion flags, descriptor,
 * target, rotation frame, hardpoints and engine glows. It also keeps the LOD 0
 * geometry and the textures. Each component matches one OPT mesh. A mesh that
 * has vertices but no LOD 0 faces keeps its vertices as one degenerate
 * triangle, which has no faces once cooked. Any other mesh without LOD 0
 * triangles is an error that names the file and the mesh. Expected
 * differences from the stock OPT:
 *   - quads become two triangles that share corner 0 and the face normal;
 *   - only LOD 0 is kept;
 *   - positions are converted to metres and back, so they differ at the ulp
 *     level;
 *   - the trailing MESHVERTS box follows the game's replacement policy;
 *   - engine-glow axes are converted to a quaternion and back, so they come
 *     back orthonormalized.
 *
 * Stock mode converts an OPT of the original game the way the game draws it.
 * It reads no other file:
 *   - normals are regenerated with a smoothing threshold of 90 degrees, or the
 *     given one (for example 45 for crisp flat panels). Connected smoothing
 *     fans are built across shared edges, then averaged with corner-angle
 *     weights so that dense triangulation does not bias them. Wrapped or
 *     non-manifold fans are split before a normal can point behind its
 *     rendered triangle;
 *   - self-illumination (lit windows, cockpit lights): textures with self-lit
 *     texels get a second image, *_emissive.png, as the material's
 *     emissiveTexture. For XWA OPTs (version 5), this reproduces how the
 *     engine derives its lightmaps (ModelTexture_FilterHardwarePalette @
 *     0x44A600 and CreateD3DfromTexture). A palette entry is self-lit when its
 *     color in row 0, the darkest row, is bright (squared 5-bit magnitude
 *     >= 32, with the green LSB dropped) and rows 1 to 6 stay within a squared
 *     distance of 16 from row 0. The glow color comes from palette row 10.
 *     Textures named "_*" are skipped, and so are palettes where no entry or
 *     all 256 entries are self-lit;
 *   - projectiles (model_tables.h) are fully self-lit instead, as the classic
 *     renderer draws them. The base color is black with the texture's alpha
 *     kept, the specular factor is 0, and the base texture becomes the
 *     emissiveTexture at strength OPT_GLTF_PROJECTILE_STRENGTH. With alpha,
 *     the emission is multiplied by the alpha;
 *   - the component tags and articulations that the game ties to fixed
 *     component numbers are added (model_tables.h). For the player's craft,
 *     the OPT's Cockpit hardpoints (type 31) are replaced by one hardpoint at
 *     the pilot eye from the game's craft table.
 *
 * XWAU mode converts X-Wing Alliance Upgrade models with everything XWAU adds
 * to them. The files are read from an XWAU installation (the game folder that
 * XWAU is installed into), with case-insensitive paths. The stored normal of
 * each corner is used. For each OPT:
 *   - Materials/<basename>.mat, applied on top of
 *     Materials/DefaultGlobalMaterial.mat, gives each texture its material and
 *     its normal map, which is read from the DAT image that the material
 *     names. The converter then reproduces the shading of XWAU's renderer with
 *     standard glTF inputs: authored colors, illumination, shadeless and glass
 *     texels, metallic-roughness, KHR_materials_specular, and normal maps with
 *     NMIntensity baked in and MikkTSpace tangents;
 *   - its image sequences become material animations (xwau_anim.h);
 *   - the files next to the OPT give the pilot eye, object profiles,
 *     articulations and Dynamic Cockpit screens (xwau_model.h). The skins
 *     become material variants (xwau_skins.h). The missions add their own
 *     selections (xwau_missions.h);
 *   - the crew and glass textures listed in model_tables.h are shaded as lit
 *     surfaces, even though their material makes them Shadeless;
 *   - projectiles are baked unlit, the way XWAU's renderer draws them, even
 *     when their materials say otherwise (XwauGltfProjectile). A model is a
 *     projectile when the game's tables use it for an object type of genus
 *     6 or 7 (the player's or the AI's projectiles). This is how XWAU's
 *     renderer finds them. Without the tables, the stock projectile models
 *     are used. A model that a craft uses for its shots
 *     (xwau_weapon_models.h) is a projectile too. A projectile is a warhead
 *     when its name contains Missile, Torpedo, SpaceBomb, Pulse, Rocket or
 *     Flare, but not Boat, in upper or lower case, as in XWAU's renderer.
 *     The others are lasers. Unlike in XWAU, a projectile gets only one
 *     light for each variant: a tube along its mesh.
 *
 * In both modes, the glTF model keeps only LOD 0, and the LODs after it are
 * counted with ReportUnsupported. The explosion type flags that the game
 * never reads are left out without a report. In XWAU mode, a mesh type above
 * 31 and NodeSwitch states past the 16 that a face group keeps make the
 * import fail (ReportFatal), because XWAU uses them. Stock mode only reports
 * them.
 */

#include <stdbool.h>

#include "opt_gltf.h"
#include "xwau_config.h"
#include "xwau_game_tables.h"
#include "xwau_mat.h"
#include "xwau_missions.h"
#include "xwau_names.h"
#include "xwau_weapon_models.h"

/* Raise this version number when a change, including to opt2gltf_lib, the
 * XWAU materials, skins and cockpit screens, or the conversion options that
 * the mod importer sets in models.c, changes the glTF made from the same
 * OPT and installation. The mod importer then converts the models again
 * instead of reusing the ones from the previous import. */
#define MODEL_CONVERSION_VERSION 2

/* The conversion mode. It is stock mode unless ModelConversion_InitXwau
 * initialized it. */
typedef struct ModelConversion {
	float smooth_angle; /* stock mode, in degrees (0..180); negative means 90 */
	bool xwau;
	/* XWAU mode (ModelConversion_InitXwau). */
	const char* game;     /* the XWAU installation */
	XwauMatParams global; /* Materials/DefaultGlobalMaterial.mat, or the built-in defaults */
	XwauMissions* missions;
	XwauGameTables* tables;  /* the game's object types and model lists, or NULL when they can't be read */
	XwauLines weapon_models; /* the keys of the models that craft use for their shots ([OptReplace]) */
	/* The game's names. Without them, the cockpit screens are left out. Set
	   them after ModelConversion_InitXwau. */
	const XwauNames* names;
	/* Restores the colors of the 8-bit textures (OptGltfRestore). It is
	   optional, in both modes. */
	OptGltfRestore restore;
} ModelConversion;

/* Sets XWAU mode for the installation `game`, and reads the global material,
 * the missions and the game's tables. Returns false when out of memory
 * (reported). */
bool ModelConversion_InitXwau(ModelConversion* mc, const char* game);
void ModelConversion_Free(ModelConversion* mc);

/* A converted model in memory: its document, and the data that the
 * document's images point to. */
typedef struct ModelConversionModel ModelConversionModel;

/* Converts the OPT at `opt_path`, named `basename`, into a document in
 * memory. Problems are reported with `opt_path` as the label. */
bool ModelConversion_Build(const ModelConversion* mc, const char* opt_path, const char* basename,
						   ModelConversionModel** model);
const OptGltfDocument* ModelConversion_Document(const ModelConversionModel* model);
void ModelConversion_FreeModel(ModelConversionModel* model);

/* Returns whether the game only shows the model named `basename` from
 * close: the cockpits, the exterior views of the player's craft and the
 * gunner seats. */
bool ModelConversion_SeenClose(const char* basename);

/* Returns whether the model named `basename` gets the light of its lit
 * surfaces: the cockpits and gunner seats. */
bool ModelConversion_GetsEmissiveLight(const char* basename);

/* Converts the OPT at `opt_path`, named `basename`, into <out_dir> with
 * OptGltf_WriteFiles. Problems are reported with `opt_path` as the label. */
bool ModelConversion_Convert(const ModelConversion* mc, const char* opt_path, const char* basename,
							 const char* out_dir);

#endif /* AERON_OPT2GLTF_MODEL_CONVERSION_H */
