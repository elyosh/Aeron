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
 */

#include <stdbool.h>
#include <stdint.h>

#include "aeron/asset/flight_model.h"
#include "aeron/render.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AeronEmissiveLightSet {
	/* RGBA16F, width x height texels: the light in rgb, as irradiance / pi.
	 * The PBR shaders sample it with `sampler`, linear and clamped to the
	 * edge. */
	AeronTexture* lightmap;
	AeronSampler* sampler;
	uint32_t      width;
	uint32_t      height;
	/* One u32 per GPU vertex: its lightmap UV, u in the low 16 bits and v in
	 * the high 16 bits, as in the block's corner UVs, or
	 * AERON_FLIGHT_EMISSIVE_LIGHT_NO_UV. */
	AeronBuffer* uvs;
	/* The vertices added after the model's for their UVs. */
	uint32_t copy_count;
	uint64_t bytes; /* the lightmap and the UVs */
} AeronEmissiveLightSet;

/* What a mesh with an emissive light uploads in place of the model's
 * vertices and indices. */
typedef struct AeronEmissiveLightGeometry {
	/* The model's vertices, the levels' added vertices included, then the
	 * copies. */
	AeronGltfVertex* vertices;
	uint32_t         vertex_count;
	/* The model's indices (level 0), pointing at a copy where a corner needs
	 * one. */
	uint32_t* indices;
} AeronEmissiveLightGeometry;

/* Builds the set of `model`, whose render arrays the block `light` was read
 * against, and uploads it with `cmd`. The lightmap starts at zero. Fills
 * `geometry`, which the caller uploads and frees with
 * AeronEmissiveLightGeometry_Free. Returns NULL and leaves `geometry` empty
 * when the set can't be made, with a warning that names `name`: the mesh
 * then draws without the light. */
AeronEmissiveLightSet* AeronEmissiveLightSet_Create(AeronCommandBuffer* cmd, const AeronFlightModel* model,
													const char* name, AeronEmissiveLightGeometry* geometry);
void                   AeronEmissiveLightSet_Destroy(AeronEmissiveLightSet* set);
void                   AeronEmissiveLightGeometry_Free(AeronEmissiveLightGeometry* geometry);

#ifdef __cplusplus
}
#endif

#endif
