#ifndef AERON_OPT2GLTF_OPT_GLTF_H
#define AERON_OPT2GLTF_OPT_GLTF_H

/*
 * Converts OPT models to glTF 2.0 documents in memory. opt_gltf_write.h
 * writes a document as a .gltf file, its .bin file and one PNG per image.
 *
 * The output keeps every OPT value that the engine reads:
 *
 *   - Geometry: each OPT mesh becomes one glTF node, and all of them are
 *     children of a single root node in the scene. Each mesh node carries the
 *     full MeshDescriptor in the `AERON_flight_model` node extension.
 *     Coordinates use standard glTF axes and meters.
 *
 *   - Rotation pivots and axes are kept in the component role.
 *
 *   - Hardpoints: the hardpoints of each OPT mesh become empty child nodes
 *     (a translation and no mesh) named "hardpoint_<type>". Each one has an
 *     `AERON_flight_model` hardpoint role and the name of its OPT hardpoint
 *     type.
 *
 *   - Lights given by the caller (OptGltfLight) become empty child nodes
 *     named "light_<n>", with a KHR_lights_punctual point light and an
 *     `AERON_flight_model` light role.
 *
 *   - Controls given by the caller (OptGltfControl) become child nodes with
 *     the `AERON_flight_model` control role, which hold the faces that move.
 *
 *   - Each OPT mesh becomes exactly one component, so the component numbers
 *     match the OPT mesh numbers. A mesh with vertices but no LOD 0 faces
 *     becomes one untextured degenerate triangle over its vertices. The
 *     flight-model topology keeps its positions and drops the face. A mesh
 *     with no vertices and no LOD 0 triangles makes the conversion fail.
 *
 *   - When the state textures of a switched face group have different alpha
 *     classes (opaque, mask, blend), every state uses a copy of its material
 *     promoted to the most transparent of these classes. The renderer needs
 *     each primitive to keep one alpha class in all variants.
 *
 *   - Paint-scheme variants: the state_textures[] of each face group (OPT
 *     NodeSwitch) become a KHR_materials_variants extension at asset level.
 *     There is one variant for each state after state 0, up to the largest
 *     LOD 0 state_count of any face group (typically 4 in the IVFILES set).
 *     The given variants (OptGltfVariants) come after them. The primitive of
 *     a face group with several states maps variant indices to materials.
 *     Other face groups use a single default material, unless a given
 *     variant has a material for their texture.
 *
 *   - Textures: each OPT texture becomes one glTF image, written as
 *     <out_dir>/textures/<opt_basename>_TexNN.png. Materials use them as
 *     baseColorTexture. Only the base mip is written, at the base-color row
 *     of the palette (opt_palette_base_shade). The OPT format stores a mip
 *     chain for each shade, but tools can generate mips again on import.
 *     Only LOD 0 is converted. Materials that no LOD 0 face draws in any
 *     variant are left out, with the textures and images that only they use.
 *
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cgltf.h"
#include "opt.h"

/* Adds `tag` to the component built from OPT mesh `mesh_index`. Tags match
 * [a-z0-9._]{1,63}. A tag repeated on one component is written once. */
typedef struct OptGltfComponentTag {
	uint32_t mesh_index;
	const char* tag;
} OptGltfComponentTag;

/* An AERON_flight_model articulation on the model root, for component
 * `component`. The component is an OPT mesh index, 0..254. It may be past
 * the meshes of this OPT when the game draws another model with the same
 * per-component state, such as a cockpit. `group` and `behavior` match
 * [a-z0-9._]{1,63}, and `behavior` may be empty. `angle` is -128..255,
 * `speed` and `speed_back` are 0..255. */
typedef struct OptGltfComponentArticulation {
	uint32_t component;
	char group[64];
	char behavior[64];
	int32_t angle;
	int32_t speed;
	int32_t speed_back;
} OptGltfComponentArticulation;

/* An AERON_flight_model component set on the model root. `name` matches
 * [a-z0-9._]{1,63} and is unique. Bit n % 32 of members[n / 32] stands for
 * component n (0..254), which may be past the meshes of this OPT. */
typedef struct OptGltfComponentSet {
	char name[64];
	uint32_t members[8];
} OptGltfComponentSet;

/* A light under the component built from OPT mesh `mesh_index`
 * (tools/extensions/AERON_flight_model, "Lights"): a tube along the longest
 * axis of the mesh's bounding box, as long as the box, at its centre. A box
 * with no length gives a point. With `placed`, the light is at `position`
 * (OPT axes and units, as the mesh's vertices) instead: a spot light along
 * `direction` (OPT axes) that ends `spot_angle` radians from it, with full
 * light only on the axis, or a point light when `spot_angle` is 0. With
 * `state` -1 the light shines with every variant, with 0 with the model's
 * own materials, and with s with variant `State s`, which must exist. `tag`,
 * when not NULL, is the light's AERON_flight_model tag. */
typedef struct OptGltfLight {
	uint32_t mesh_index;
	int32_t state;
	const char* tag;
	float color[3];  /* linear RGB */
	float intensity; /* candela */
	bool placed;
	opt_vec3_t position;
	opt_vec3_t direction;
	float spot_angle; /* above 0, below pi/2; 0 for a point light */
} OptGltfLight;

/* A hinge of a control: it turns about OPT axis `axis` (0 to 2 for X to Z)
 * by `degrees` at value 1, the value that the game gives `tag`. */
typedef struct OptGltfHinge {
	int axis;
	float degrees;
	const char* tag;
} OptGltfHinge;

/* A control (tools/extensions/AERON_flight_model, "Controls"): the LOD 0
 * face groups whose texture (state 0) is one of `textures` move about
 * `pivot` (OPT axes and units) by its hinges, the first outermost. In each
 * mesh that has such face groups, they leave the component's mesh for a
 * chain of control nodes under the component, one per hinge, named
 * "control_<mesh>_<n>". The innermost holds them. A mesh with no other
 * face group keeps them, with a warning. A texture belongs to one control
 * at most. */
typedef struct OptGltfControl {
	const int32_t* textures;
	size_t texture_count;
	opt_vec3_t pivot;
	OptGltfHinge hinges[2];
	uint32_t hinge_count; /* 1 or 2 */
} OptGltfControl;

/* An AERON_flight_model articulation setting on the model root. `name`
 * matches [a-z0-9._]{1,63} and is unique. */
typedef struct OptGltfArticulationSetting {
	char name[64];
	int32_t value;
} OptGltfArticulationSetting;

typedef struct OptGltfImageView {
	const uint8_t* rgba;
	uint32_t width;
	uint32_t height;
} OptGltfImageView;

/*
 * Materials that the caller gives in place of the stock materials of the
 * OPT textures (OptGltfMaterialOptions.given), as glTF PBR inputs.
 *
 * An image is RGBA pixels with rows in OPT order, a glTF name, and a file
 * name under textures/. The document points to the pixels, so they must
 * outlive it. An image given more than once (the same pixel pointer) is
 * written once.
 */
typedef struct OptGltfImage {
	OptGltfImageView view; /* rgba is NULL when there is no image */
	const char* name;
	const char* file;
} OptGltfImage;

/* A skin layer of a given material: its entry `skin` in the material's
 * AERON_flight_model `skins` (tools/extensions/AERON_flight_model, "Skins").
 * The base image is required, and its alpha is the coverage. The emissive
 * and metallic-roughness images are optional. Images given more than once
 * (the same pixel pointer) are written once. */
typedef struct OptGltfSkinLayer {
	const char* skin;
	struct OptGltfImage base;
	struct OptGltfImage emissive;
	struct OptGltfImage metallic_roughness;
	float emissive_strength; /* emissiveStrength when > 0 */
	/* This is written as `lightSource`, unless it is zero. */
	uint64_t light_source[2];
} OptGltfSkinLayer;

/* The most tags of a material (OptGltfMaterial.tags). */
#define OPT_GLTF_MATERIAL_TAGS 2

typedef struct OptGltfMaterial {
	const char* name; /* NULL for the stock name */
	/* The base color image, with the size of the texture. It uses the stock
	 * name and file name. When its rgba is NULL, the texture keeps its stock
	 * material and the other fields are ignored. */
	OptGltfImage base;
	/* When set, the alpha mode is classified from the alpha of the base
	 * image. Otherwise the material is opaque. Alpha overrides apply in both
	 * cases. */
	bool alpha_from_base;
	float base_color[3];
	OptGltfImage emissive;
	float emissive_factor[3];
	float emissive_strength; /* KHR_materials_emissive_strength when > 0 */
	OptGltfImage metallic_roughness;
	float metallic;
	float roughness;
	OptGltfImage transmission; /* KHR_materials_transmission with factor 1, when set */
	/* A tangent-space normal map. Meshes that draw the material get
	 * tangents. */
	OptGltfImage normal;
	bool specular; /* KHR_materials_specular with factor 1 and color factor specular_color */
	float specular_color;
	const char* json; /* the material's AERON_flight_model object (animations), or NULL */
	/* Meshes that draw the material get tangents even without a normal map,
	 * for a detail layer that bends the normal (in `json`). */
	bool tangents;
	/* Its AERON_flight_model tags. A NULL entry has no tag. */
	const char* tags[OPT_GLTF_MATERIAL_TAGS];
	const OptGltfSkinLayer* skins; /* its skin layers, written as `skins` */
	size_t skin_count;
	/* This is written as `lightSource`, unless it is zero. */
	uint64_t light_source[2];
} OptGltfMaterial;

/*
 * Material variants added after the switch-state variants
 * (KHR_materials_variants). The state variants are `State 1` ... `State N-1`,
 * and state 0 uses the primitives' own materials. On the face groups of a
 * texture, a given variant shows its own material for that texture if it
 * has one. Otherwise it shows the material of its `state`. For each markings
 * value, the markings list on the model root names the variant from
 * `default_markings`. If there is none, it names the state that the OPT
 * clamps the value to.
 */
typedef struct OptGltfVariant {
	const char* name;
	uint32_t state; /* the state shown where the variant has no material */
} OptGltfVariant;

/* The material that a variant shows on the face groups of texture
 * `texture`. It uses the alpha mode of that texture's material, and its name
 * is the name of that material followed by `suffix`. Its base image must be
 * set. */
typedef struct OptGltfVariantMaterial {
	int32_t texture;
	const char* suffix;
	OptGltfMaterial material;
} OptGltfVariantMaterial;

/* A variant made of skin layers, written to the model root's `skinVariants`
 * (tools/extensions/AERON_flight_model, "Skins"). It starts from state
 * `state`: the variant `State <state>`, or the own materials for state 0. */
typedef struct OptGltfSkinVariantLayer {
	const char* skin;
	uint32_t opacity; /* 0..100 */
} OptGltfSkinVariantLayer;

typedef struct OptGltfSkinVariant {
	const char* name;
	uint32_t state;
	const OptGltfSkinVariantLayer* layers;
	size_t layer_count;
} OptGltfSkinVariant;

typedef struct OptGltfVariants {
	const OptGltfVariant* variants;
	size_t count;
	const OptGltfVariantMaterial* materials;
	size_t material_count;
	/* Indexed by [variant * opt->texture_count + texture]. Each entry is the
	 * index into `materials` of the variant's material for the texture, or
	 * -1. */
	const int32_t* material_of;
	/* Skin variants, after the given variants. The markings may name them. */
	const OptGltfSkinVariant* skin_variants;
	size_t skin_variant_count;
	/* The variant name for each markings value, or NULL when the value shows
	 * a state. */
	const char* const* default_markings;
	size_t markings_count;
} OptGltfVariants;

/*
 * Screen surfaces are OPT textures that show a texture pair from the game
 * (a captured HUD) through rectangles, like the XWAU Dynamic Cockpit. The
 * caller resolves them (xwau_dynamic_cockpit.h). The converter rewrites the
 * material of the texture and writes the rectangles as `screen` in its
 * AERON_flight_model object:
 *
 *   - With a cover image, the base color is the cover premultiplied by its
 *     alpha, and the base alpha is the cover alpha. The screen shows where
 *     this alpha is below 1. The emissive texture holds the lit texels of
 *     the cover.
 *   - Without a cover, or for a hologram, there is no base color (black) and
 *     no emissive texture, so the surface shows only the screen.
 *   - Normal and metallic-roughness textures are dropped, because they
 *     follow the layout of the OPT texture and not the layout of the cover.
 *   - Transparent and hologram surfaces are BLEND, the others are OPAQUE.
 */
#define OPT_GLTF_SCREEN_MAX_RECTS 12
#define OPT_GLTF_SCREEN_MAX_HIDE 32

/* `layers` bits. */
#define OPT_GLTF_SCREEN_LAYER_GRAPHICS 1u
#define OPT_GLTF_SCREEN_LAYER_TEXT 2u
#define OPT_GLTF_SCREEN_LAYER_BAR 4u /* filled from the bottom, without a texture */

typedef struct OptGltfScreenRect {
	const char* source; /* the name of the game display that it shows */
	float dst[4];       /* u0, v0, u1, v1 in TEXCOORD_0. Swapped corners mirror the content. */
	float bg[3];        /* linear background colours */
	float highlight[3];
	float lock[3];
	float gain;      /* emissive multiplier of the rectangle's content */
	uint32_t layers; /* OPT_GLTF_SCREEN_LAYER_* */
	float bar[3];    /* linear fill colour for OPT_GLTF_SCREEN_LAYER_BAR */
} OptGltfScreenRect;

typedef struct OptGltfScreen {
	bool present;
	bool transparent;
	bool always_visible;
	bool hologram;
	bool noisy;
	/* The names of the 2D HUD areas that the game hides while the screen is
	   visible. */
	const char* hide[OPT_GLTF_SCREEN_MAX_HIDE];
	uint32_t hide_count;
	uint32_t rect_count;
	OptGltfScreenRect rects[OPT_GLTF_SCREEN_MAX_RECTS];
	/* Cover images, with rows in UV order. rgba is NULL when there is no
	 * cover. Both views of a cover use cover_name, which names the image
	 * files. Each distinct cover needs its own cover_name. */
	OptGltfImageView cover_base;
	OptGltfImageView cover_emissive;
	const char* cover_name;
	float cover_emissive_strength; /* KHR_materials_emissive_strength of the lit cover texels */
	/* This replaces the `lightSource` of the material, because the game draws
	 * the cover and not the texture. */
	uint64_t light_source[2];
} OptGltfScreen;

/* How vertex normals are made. */
typedef enum OptGltfNormals {
	/* The stored normals, as the classic renderer draws them (the default).
	 * The 1998 normals are full Gouraud: they average every adjacent face,
	 * with no angle threshold, which makes the low-poly hulls look round.
	 * The position remap that the renderer does for each FaceData is
	 * reproduced. For each position, the first normal in face order is
	 * reused by the later corners. This keeps the rounded look and drops the
	 * conflicting corner normals that the renderer ignored. Then a
	 * zero-length canonical normal is replaced by the face normal, and a
	 * canonical normal that points against the plane of its first face is
	 * negated. */
	OPT_GLTF_NORMALS_CLASSIC = 0,
	/* The stored normal of each corner, unchanged, as XWAU's renderer uses
	 * it. */
	OPT_GLTF_NORMALS_STORED,
	/* New normals that ignore the stored ones. Face normals are grouped into
	 * connected smoothing fans across shared edges whose angle is within
	 * smooth_angle_degrees. Each face normal is weighted by its corner
	 * angle, so that the density of the triangulation does not bias the
	 * result. A fan that wraps around a non-manifold vertex is split where
	 * its average would point behind a rendered triangle. Edges with a
	 * larger angle split the vertex. Use 45 for a crisp hard-surface look,
	 * or 90 for the rounded look of the low-poly original models. */
	OPT_GLTF_NORMALS_SMOOTHED,
} OptGltfNormals;

typedef struct OptGltfGeometryOptions {
	OptGltfNormals normals;
	float smooth_angle_degrees; /* OPT_GLTF_NORMALS_SMOOTHED: 0 to 180 */
} OptGltfGeometryOptions;

/* Where the materials come from. */
/* The emissive strength of a converted projectile. It matches
 * models.opt_projectile_emissive_strength, which the remaster uses when it
 * converts the game's projectile OPTs, so both are equally bright. */
#define OPT_GLTF_PROJECTILE_STRENGTH 20.0f

typedef enum OptGltfMaterialSource {
	/* The colors of the textures (the default). With `emissive`, a texture
	 * whose palette marks self-lit texels (lit windows and cockpit lights,
	 * drawn with the flat-ramp trick of TIE98 and XWA) gets a second image,
	 * <basename>_TexNN_emissive.png. It holds the glow colour on black and
	 * is the emissiveTexture of the material, with an emissiveFactor of 1.
	 * The base colour of those texels is black, because the classic renderer
	 * drew the glow instead of the surface there. */
	OPT_GLTF_MATERIALS_STOCK = 0,
	/* Every material is fully self-lit, the way the classic renderer draws
	 * projectiles. The base color is black (alpha is kept), the specular
	 * factor is 0, the base texture becomes the emissiveTexture, and
	 * fullbright_strength (> 0) becomes KHR_materials_emissive_strength. A
	 * texture with alpha gets its own emissive image instead, the colour
	 * multiplied by the alpha, so that its faint edges stay faint. */
	OPT_GLTF_MATERIALS_FULLBRIGHT,
	/* Materials from the caller. `given` holds one material per OPT texture
	 * (opt->texture_count). `untextured` is the material of untextured faces,
	 * and only its factors are used. `variants` is optional. */
	OPT_GLTF_MATERIALS_GIVEN,
} OptGltfMaterialSource;

/* Restores the colors of the 8-bit textures, for example with the network
 * in tools/texture_restore/texture_restore.h. `run` gets `rgba`, the base
 * level of `texture` that OptGltf_DecodeTexture decoded with the file's
 * base shade (opt_palette_base_shade). It replaces the colors in place and
 * keeps the alpha. If it returns false, the conversion fails. */
typedef struct OptGltfRestore {
	bool (*run)(void* context, const opt_texture_t* texture, uint8_t* rgba);
	void* context;
} OptGltfRestore;

typedef struct OptGltfMaterialOptions {
	OptGltfMaterialSource source;
	bool emissive;                /* OPT_GLTF_MATERIALS_STOCK */
	float fullbright_strength;    /* OPT_GLTF_MATERIALS_FULLBRIGHT */
	const OptGltfMaterial* given; /* OPT_GLTF_MATERIALS_GIVEN */
	const OptGltfMaterial* untextured;
	const OptGltfVariants* variants;
	/* Optional screen surfaces, with one entry per OPT texture
	 * (opt->texture_count). Entries with `present` false are ordinary. */
	const OptGltfScreen* screens;
	/* Optional buttons, with one entry per OPT texture: the JSON text of
	 * the `buttons` list of the texture's material, or NULL. */
	const char* const* buttons;
	const struct OptGltfAlphaOverride* alpha_overrides;
	size_t alpha_override_count;
	/* The radiance in W/m^2/sr of an emission strength of 1. Every emission
	 * strength the conversion writes is multiplied by it: the materials',
	 * the skin layers' and the emissive flipbooks'. 0 means 1, for a caller
	 * that converts the classic values itself. */
	float emission_radiance;
	/* Restores the 8-bit textures' colors. It is optional, and used only
	 * with OPT_GLTF_MATERIALS_STOCK and _FULLBRIGHT: given materials already
	 * have their colors. */
	OptGltfRestore restore;
} OptGltfMaterialOptions;

/* The model's AERON_flight_model data. */
typedef struct OptGltfModelOptions {
	const OptGltfComponentTag* tags;
	size_t tag_count;
	const OptGltfComponentArticulation* articulations;
	size_t articulation_count;
	const OptGltfArticulationSetting* settings;
	size_t setting_count;
	const OptGltfComponentSet* sets;
	size_t set_count;
	const OptGltfLight* lights;
	size_t light_count;
	const OptGltfControl* controls;
	size_t control_count;
	/* The vertical field of view of the view from the pilot eye, in
	 * radians. Each Cockpit hardpoint (type 31) gets a perspective camera
	 * with it. 0 writes no camera. */
	float eye_vertical_fov;
	/* The model is only seen from close, such as a cockpit: the root sets
	 * `lods.generate` to false, so the cooker makes no levels of detail. */
	bool seen_close;
	/* The root gets `emissiveLight: {}`, so the cooker bakes the light that
	 * the model's lit surfaces cast on it (aeron_gltf_cook --emissive-light).
	 * It needs seen_close, as the bake refuses models with levels of
	 * detail. */
	bool emissive_light;
} OptGltfModelOptions;

/* Conversion options. Zero-initialized options give the defaults. */
typedef struct OptGltfBuildOptions {
	OptGltfGeometryOptions geometry;
	OptGltfMaterialOptions material;
	OptGltfModelOptions model;
	/* Receives the notes of the conversion (such as the alpha class of a
	 * texture) and its warnings (such as an unused alpha override or
	 * repaired normals), with `log_context`. The messages do not name the
	 * model. When `log` is NULL, nothing is reported. Errors go to the
	 * `error` argument of OptGltf_BuildMemory. */
	void (*log)(void* context, bool warning, const char* message);
	void* log_context;
} OptGltfBuildOptions;

/* The OPT hardpoint type (31) whose Y and Z the game reads as the position
 * of the pilot's eye. */
#define OPT_GLTF_COCKPIT_HARDPOINT 31

typedef enum OptGltfAlphaMode {
	OPT_GLTF_ALPHA_OPAQUE = 0,
	OPT_GLTF_ALPHA_MASK = 1,
	OPT_GLTF_ALPHA_BLEND = 2,
} OptGltfAlphaMode;

typedef struct OptGltfAlphaOverride {
	const char* texture_name;
	OptGltfAlphaMode alpha_mode;
	float alpha_cutoff;
} OptGltfAlphaOverride;

/* Decodes the base mip of an OPT texture as RGBA8, with palette shade row
 * `shade`. opt_palette_base_shade gives the base-color row of the file.
 * Returns NULL when the texture has no pixels or when out of memory. */
uint8_t* OptGltf_DecodeTexture(const opt_texture_t* t, int shade);

/* If `t` is an 8-bit texture and `restore` has a function, runs it on
 * `rgba`, the base level of `t` that OptGltf_DecodeTexture decoded with the
 * base shade. Returns false when the restoration fails. */
bool OptGltf_RestoreTexture(const OptGltfRestore* restore, const opt_texture_t* t, uint8_t* rgba);

/* Classifies the alpha plane of the base level of an OPT texture. OPT
 * stores alpha samples but not how a material should use them, so the mode
 * is guessed conservatively from how many samples are fully transparent or
 * fully opaque. */
OptGltfAlphaMode OptGltf_ClassifyAlpha(const uint8_t* alpha, size_t sample_count);

typedef struct OptGltfDocument OptGltfDocument;

bool OptGltf_BuildMemory(const opt_file_t* opt, const char* basename, const OptGltfBuildOptions* options,
						 OptGltfDocument** out_document, opt_error_t* error);

cgltf_data* OptGltf_Data(OptGltfDocument* document);
bool OptGltf_ImageView(const OptGltfDocument* document, const cgltf_image* image, OptGltfImageView* out_view);
/* The pixels of the document's image with URI `uri`. */
bool OptGltf_ImageViewByUri(const OptGltfDocument* document, const char* uri, OptGltfImageView* out_view);
void OptGltf_Free(OptGltfDocument* document);

#endif /* AERON_OPT2GLTF_OPT_GLTF_H */
