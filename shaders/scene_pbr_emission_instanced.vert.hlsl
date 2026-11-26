/* Vertex shader for batches of emission_only instances
 * (AeronSceneMeshInstance.emission_only). */

#define AERON_PBR_INSTANCED 1
#define AERON_PBR_FOG_VOLUME 1
#include "scene_pbr_vertex_common.hlsli"
#include "scene_pbr_vsout.hlsli"

#include "scene_pbr_emission_widen.hlsli"

PbrEmissionVSOut main(VSIn input)
{
	PbrCurrentVertex current;
	PbrEmissionVSOut output;
	const float width_factor = pbr_emission_widen(input);
	if (!pbr_build_current_vertex(input, current)) {
		output.position = current.raster_position;
		output.uv = float2(0.0f, 0.0f);
		output.emissive_mul = 0.0f;
		output.material_lookup = uint4(0xFFFFFFFFu, 0u, 0u, 0u);
		output.fog = 1.0f;
		output.world = 0.0f;
		return output;
	}
	output.position = current.raster_position;
	output.uv = input.uv;
	output.emissive_mul =
		mesh_table_lane(AERON_MESH_LANE_EMISSIVE, current.component) * emissive_scale * width_factor;
	output.material_lookup = uint4(input.prim_id, variant_row_base, variant_group_count, material_count);
	/* What is behind a bolt is already in fog, so the bolt only fades out:
	 * its emission and its alpha both, as it blends premultiplied. */
	output.fog = scene_fog_effect_transmittance(g_fog_volume, emission_fog, current.world_position.xyz);
	output.emissive_mul *= output.fog;
	output.world = current.world_position.xyz;
	return output;
}
