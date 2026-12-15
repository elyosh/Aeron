/* This is the vertex shader of the depth, normal and velocity prepass for
 * alpha-masked materials. */

/* The prepass reads the lightmap UVs to tell which vertices have one. */
#define AERON_PBR_LIGHTMAP_UVS 1
#include "scene_pbr_vertex_common.hlsli"
#include "scene_pbr_vsout.hlsli"
#include "scene_pbr_prepass_common.hlsli"

PbrMaskPrepassVSOut main(VSIn input)
{
	PbrCurrentVertex current;
	PbrMaskPrepassVSOut output;
	if (!pbr_build_current_vertex(input, current)) {
		output.position = current.raster_position;
		output.world_pos = float3(0.0f, 0.0f, 0.0f);
		output.world_normal = float3(0.0f, 0.0f, 1.0f);
		output.clip_curr = current.raster_position;
		output.clip_prev = current.raster_position;
		output.normal_flags = 0u;
		output.uv = float2(0.0f, 0.0f);
		output.material_lookup = uint4(0xFFFFFFFFu, 0u, 0u, 0u);
		return output;
	}

	float3 rotated_normal;
	rotated_normal.x = dot(current.row0.xyz, input.normal);
	rotated_normal.y = dot(current.row1.xyz, input.normal);
	rotated_normal.z = dot(current.row2.xyz, input.normal);

	output.position = current.raster_position;
	output.world_pos = current.world_position.xyz;
	output.world_normal =
		pbr_safe_normalize(mul((float3x3)craft_to_world, rotated_normal),
						   float3(0.0f, 0.0f, 1.0f));
	pbr_build_velocity(input, current, output.clip_curr, output.clip_prev);
	output.normal_flags = pbr_prepass_normal_flags(receiver_local_shadow, emissive_light);
	/* A vertex without a lightmap UV has no baked sky occlusion, so it keeps
	 * its SSAO. */
	if ((output.normal_flags & OCT_FLAG_NO_AO) != 0u && lightmap_uvs[input.vertex_id] == 0xFFFFFFFFu)
		output.normal_flags &= ~OCT_FLAG_NO_AO;
	output.uv = input.uv;
	output.material_lookup =
		uint4(input.prim_id, variant_row_base, variant_group_count, material_count);
	return output;
}
