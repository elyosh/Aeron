#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_MODEL_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_MODEL_H

/* Small helpers that the light bakes' files share: the model's triangles
 * and a random number generator. */

#include "aeron/asset/flight_model.h"
#include "aeron/scene/gltf_mesh.h"

#include <math.h>
#include <stdint.h>

static inline const AeronGltfVertex* emissive_corner(const AeronGltfModel* render, uint32_t triangle,
													 uint32_t c) {
	return &render->vertices[render->indices[3 * (size_t)triangle + c]];
}

/* Returns the component of a level-0 triangle: the component of its
 * mesh-table row, or of the control that the row belongs to. UINT32_MAX
 * when it has none. */
static inline uint32_t emissive_triangle_component(const AeronFlightModel* model, uint32_t triangle) {
	const uint32_t row = (uint32_t)emissive_corner(&model->render, triangle, 0)->component;
	if (row < model->component_count)
		return row;
	if (row - model->component_count < model->control_count)
		return model->controls[row - model->component_count].component;
	return UINT32_MAX;
}

/* The column-0 material of a level-0 triangle, or AERON_GLTF_NO_MATERIAL. */
static inline uint32_t emissive_triangle_material(const AeronGltfModel* render, uint32_t triangle) {
	const uint32_t prim = emissive_corner(render, triangle, 0)->prim_id;
	if (prim >= render->total_prim_count || !render->prim_variant_material)
		return AERON_GLTF_NO_MATERIAL;
	const uint32_t material = render->prim_variant_material[(size_t)prim * render->variant_columns];
	return material < render->material_count ? material : AERON_GLTF_NO_MATERIAL;
}

/* The unit normal of a triangle's front face: the side that its vertex
 * normals point to. Returns its area, 0 for a triangle without area. */
static inline float emissive_triangle_front(const AeronGltfModel* render, uint32_t triangle,
											float normal[3]) {
	const float* a = emissive_corner(render, triangle, 0)->pos;
	const float* b = emissive_corner(render, triangle, 1)->pos;
	const float* c = emissive_corner(render, triangle, 2)->pos;
	const float ab[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
	const float ac[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
	float n[3] = { ab[1] * ac[2] - ab[2] * ac[1], ab[2] * ac[0] - ab[0] * ac[2],
				   ab[0] * ac[1] - ab[1] * ac[0] };
	const float length = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
	float sum = 0.0f;
	for (uint32_t k = 0; k < 3; ++k) {
		const float* vn = emissive_corner(render, triangle, k)->normal;
		sum += vn[0] * n[0] + vn[1] * n[1] + vn[2] * n[2];
	}
	const float scale = length > 0.0f ? (sum < 0.0f ? -1.0f : 1.0f) / length : 0.0f;
	for (int i = 0; i < 3; ++i)
		normal[i] = n[i] * scale;
	return 0.5f * length;
}

/* Returns the luminance of linear Rec. 709 RGB. */
static inline float emissive_luminance(const float rgb[3]) {
	return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}

/* PCG32 (O'Neill), so that each piece of work has its own sequence. */
typedef struct EmissiveRandom {
	uint64_t state;
} EmissiveRandom;

static inline uint32_t emissive_random_next(EmissiveRandom* r) {
	const uint64_t old = r->state;
	r->state = old * 6364136223846793005ull + 1442695040888963407ull;
	const uint32_t shifted = (uint32_t)(((old >> 18u) ^ old) >> 27u);
	const uint32_t rotation = (uint32_t)(old >> 59u);
	return shifted >> rotation | shifted << ((32u - rotation) & 31u);
}

static inline EmissiveRandom emissive_random_seed(uint64_t a, uint64_t b) {
	EmissiveRandom r = { (a + 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull ^ b * 0x94D049BB133111EBull };
	emissive_random_next(&r);
	return r;
}

/* A float in [0, 1). */
static inline float emissive_random_float(EmissiveRandom* r) {
	return (float)(emissive_random_next(r) >> 8) * (1.0f / 16777216.0f);
}

#endif
