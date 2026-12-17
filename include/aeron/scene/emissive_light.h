#ifndef AERON_SCENE_EMISSIVE_LIGHT_H
#define AERON_SCENE_EMISSIVE_LIGHT_H

/*
 * The GPU side of a model's emissive light: the light that its lit surfaces
 * (panels, blinking lights and screens) cast on the model, such as a
 * cockpit's panels on the cockpit. The cooker bakes it into a block of the
 * model (aeron/asset/flight_emissive_light.h). A scene mesh built from a
 * model with the block owns a set in AeronSceneMesh.emissive_light, and an
 * instance takes the light with AeronSceneMeshInstance.emissive_light. Use
 * only on the render thread.
 *
 * The PBR shaders sample the lightmap at each vertex's lightmap UV. The
 * block gives a UV for each triangle corner, so the mesh's GPU vertices are
 * the model's vertices, then copies of those whose corners need other UVs.
 * The model, its hashes and its CPU copy keep the original vertices.
 *
 * A ship can have a lightmap for each of its looks (AeronSceneMesh.looks).
 * Each has its own set, and they all share the mesh's vertices.
 *
 * Each frame, two compute passes update the lightmap of the instance that
 * gets the light (AeronSceneEmissiveLight_Update). The colour pass computes
 * the colour of each emitter, and finds the emitters whose colour changed
 * since the last update. The lightmap pass adds up the baked light at each
 * texel of the tiles that these emitters reach, multiplied by the colours.
 * The other tiles keep their light.
 *
 * A static lightmap (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC), such as a
 * hangar's or a ship's, never changes. Its set is only the lightmap, made
 * from the block's BC6H tiles, and the UVs. No pass runs for it, and every
 * instance that takes it reads it. There are two kinds:
 * - A lightmap baked with the model's probes (with_probes) holds the light
 *   of the probes' grid, and replaces it. Only the `lightmap` probe shaders
 *   read it, so an instance takes it only while it owns its probe set.
 * - Any other static lightmap is added to the scene's light. Every PBR
 *   shader reads it, with or without a probe set.
 */

#include <stdbool.h>
#include <stdint.h>

#include "aeron/asset/flight_model.h"
#include "aeron/render.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AeronEmissiveLightSet {
	/* A static lightmap: `lightmap` is BC6H and holds the light, and only
	 * `lightmap`, `static_sky`, `sky_lower_half`, `sampler`, the sizes,
	 * `uvs`, `copy_count` and `bytes` are set. */
	bool is_static;
	/* With is_static: the lightmap was baked with the model's probes
	 * (AERON_FLIGHT_EMISSIVE_LIGHT_WITH_PROBES). */
	bool with_probes;
	/* With is_static: the lightmap has the texels' sky visibility
	 * (AERON_FLIGHT_EMISSIVE_LIGHT_STATIC_SKY), in `static_sky`. */
	bool with_sky_visibility;
	/* With with_sky_visibility: the sky visibility in r, read with
	 * `sampler` at the same UV as the light. It is a BC4 texture of its own,
	 * width x height texels. In a block from an older bake, the sky
	 * visibility is grey BC6H, and `static_sky` is `lightmap`, with
	 * `sky_lower_half` set. That texture is then 2 x (height + 8) texels
	 * tall: the light is in the upper half and the sky visibility in the
	 * lower half, each with 8 empty rows under it. The V of `uvs` is scaled
	 * to the upper half, so a texel's sky visibility is at its UV plus
	 * (0, 0.5). NULL without sky visibility. */
	AeronTexture* static_sky;
	bool sky_lower_half;
	/* RGBA16F, width x height texels: the light in rgb, as irradiance / pi,
	 * and the sky visibility in alpha. The PBR shaders sample it with
	 * `sampler`, linear and clamped to the edge. Its light starts at 0,
	 * which is the light of emitters whose colour is 0. A static lightmap is
	 * BC6H, with the light in rgb. Its texels outside the block's tiles are
	 * 0. */
	AeronTexture* lightmap;
	AeronSampler* sampler;
	uint32_t width;
	uint32_t height;
	/* The base texel size, in metres. Texels far from the eye are larger. */
	float texel_size;
	/* One u32 per GPU vertex: its lightmap UV, u in the low 16 bits and v in
	 * the high 16 bits, as in the block's corner UVs, or
	 * AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV. The vertices that the mesh's later
	 * looks added aren't in it, because this set's indices don't use them. */
	AeronBuffer* uvs;
	/* The vertices added after the model's for their UVs. */
	uint32_t copy_count;
	/* These are the model's level 0 indices, changed to use a copy where a
	 * corner needs one. The mesh uploads them and then frees the array, as it
	 * does with level_indices. */
	uint32_t* indices;
	/* The first level_count levels of detail of the model are the light's
	 * own levels, which read the lightmap. level_indices holds their
	 * indices. They are the model's lod_indices for these levels, changed
	 * to use the vertices that have the lightmap UVs. The mesh uploads them
	 * and then frees the array. Both are 0 when the light has no levels. */
	uint32_t level_count;
	uint32_t* level_indices;
	/* Emitter records for the colour pass: two uint4 per emitter, then the
	 * screens' colour points. build_emitter_records gives the layout. */
	AeronBuffer* emitters;
	uint32_t emitter_count;
	/* The frame tables, then one word per animation record of the mesh:
	 * the table row of the record's frame. Created by
	 * AeronEmissiveLightSet_SetFrameRecords. The passes don't run without
	 * it. */
	AeronBuffer* tables;
	uint32_t table_word_count;
	/* Tiles and entries for the lightmap pass. */
	AeronBuffer* tiles;
	AeronBuffer* entries;
	uint32_t tile_count;
	/* For each tile, mask_words u32: bit e is set when emitter e reaches
	 * the tile. */
	AeronBuffer* tile_emitters;
	uint32_t mask_words;
	/* The entries' light: texture arrays of the block's BC4 and BC6H tiles,
	 * or NULL when it has no tiles of that kind. emissive_light.c gives the
	 * layout. */
	AeronTexture* bc4_light;
	AeronTexture* bc6h_light;
	/* One float4 per emitter: the colour that the lightmap holds the light
	 * of. It starts at 0. The colour pass updates it, and the lightmap pass
	 * reads it. */
	AeronBuffer* colours;
	/* 8 u32, written by the colour pass: bit e is set when emitter e's
	 * colour changed in its last run. */
	AeronBuffer* changed;
	/* The block's sky visibility, for the lightmap pass: 64 u8 per tile.
	 * Without it (has_sky false), the lightmap's alpha is 1. */
	AeronBuffer* sky;
	bool has_sky;
	/* Set when the lightmap may not hold the light of `colours`: the next
	 * lightmap pass then updates every tile. */
	bool refresh;
	/* The component of each optional part, which a profile can hide.
	 * Emitters on a hidden part give no light. */
	uint32_t part_count;
	uint32_t parts[AERON_FLIGHT_EMISSIVE_LIGHT_MAX_PARTS];
	uint64_t bytes; /* GPU memory of all the textures and buffers */
} AeronEmissiveLightSet;

/* A mesh with emissive light uploads these vertices in place of the model's.
 * Start with a zeroed struct. Each set that is created for the mesh adds the
 * copies that it needs. */
typedef struct AeronEmissiveLightGeometry {
	/* The model's vertices, the levels' added vertices included, then the
	 * copies. */
	AeronGltfVertex* vertices;
	uint32_t vertex_count;
	/* A vertex and its copies form a list. For each vertex, this is the next
	 * one of its list, or UINT32_MAX. */
	uint32_t* next;
} AeronEmissiveLightGeometry;

/* Builds the set of the block `light`, which was read against `render`, and
 * uploads it with `cmd`. The lightmap starts at zero, except a static one,
 * which holds its light. Adds the copies that the set needs to `geometry`,
 * which the caller uploads once all its sets are created, and frees with
 * AeronEmissiveLightGeometry_Free. Returns NULL when the set can't be made,
 * with a warning that names `name`. */
AeronEmissiveLightSet* AeronEmissiveLightSet_Create(AeronCommandBuffer* cmd, const AeronGltfModel* render,
													const AeronFlightEmissiveLight* light, const char* name,
													AeronEmissiveLightGeometry* geometry);
/* Creates the tables buffer, after the mesh's animation records are built.
 * Does nothing for a static set, which has no tables.
 * `frame_records[f]` is the animation record of the model's flipbook frame
 * f, or AERON_FLIGHT_EMISSIVE_LIGHT_NONE when the frame has no record.
 * `record_count` is the number of animation records, 0 when the mesh has
 * none. On failure, logs a warning with the mesh's `name` and returns
 * false. The caller then destroys the set. */
bool AeronEmissiveLightSet_SetFrameRecords(AeronEmissiveLightSet* set, AeronCommandBuffer* cmd,
										   const AeronFlightEmissiveLight* light,
										   const uint32_t* frame_records, uint32_t record_count,
										   const char* name);
void AeronEmissiveLightSet_Destroy(AeronEmissiveLightSet* set);
void AeronEmissiveLightGeometry_Free(AeronEmissiveLightGeometry* geometry);

#ifdef __cplusplus
}
#endif

#endif
