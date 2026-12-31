/*
 * Forward vertex shader for the glTF mesh path.
 *
 * Vertex stream is AeronGltfVertex (56 B). Per-vertex component selects an
 * articulated component's mesh-table entry; prim_id selects material/variant data in the
 * fragment shader.
 */

/* Single instances read the emissive light's UVs; batches never draw an
 * instance with the light. */
#ifndef AERON_PBR_INSTANCED
#define AERON_PBR_LIGHTMAP_UVS 1
#endif

#include "scene_pbr_vertex_common.hlsli"
#include "scene_pbr_vsout.hlsli"

/* The vertex's lightmap UV, or (-1, -1) without one. */
float2 pbr_lightmap_uv(VSIn input)
{
#if AERON_PBR_LIGHTMAP_UVS
	if (emissive_light != 0u) {
		uint packed = lightmap_uvs[input.vertex_id];
		if (packed != 0xFFFFFFFFu)
			return float2(float(packed & 0xFFFFu), float(packed >> 16u)) * (1.0f / 65535.0f);
	}
#endif
	return float2(-1.0f, -1.0f);
}

PbrForwardVSOut main(VSIn input)
{
	PbrCurrentVertex current;
	PbrForwardVSOut output;
	if (!pbr_build_current_vertex(input, current)) {
		output.position = current.raster_position;
		output.world_pos = float3(0.0f, 0.0f, 0.0f);
		output.world_normal = float3(0.0f, 0.0f, 1.0f);
		output.world_tangent = float3(1.0f, 0.0f, 0.0f);
		output.tangent_sign = 1.0f;
		output.uv = float2(0.0f, 0.0f);
		output.lightmap_uv = float2(-1.0f, -1.0f);
		output.emissive_mul = 1.0f;
		output.prim_id = 0xFFFFFFFFu;
		output.surface_flags = 0u;
		output.variant_row_base = 0u;
		output.variant_group_count = 0u;
		output.material_count = 0u;
#if AERON_PBR_ANIM
		output.model_pos = float3(0.0f, 0.0f, 0.0f);
		output.model_normal = float3(0.0f, 0.0f, 1.0f);
#endif
		return output;
	}

	float3 rotated_normal;
	rotated_normal.x = dot(current.row0.xyz, input.normal);
	rotated_normal.y = dot(current.row1.xyz, input.normal);
	rotated_normal.z = dot(current.row2.xyz, input.normal);

	float3 rotated_tangent;
	rotated_tangent.x = dot(current.row0.xyz, input.tangent.xyz);
	rotated_tangent.y = dot(current.row1.xyz, input.tangent.xyz);
	rotated_tangent.z = dot(current.row2.xyz, input.tangent.xyz);

	float3 world_normal =
		pbr_safe_normalize(mul((float3x3)craft_to_world, rotated_normal),
						   float3(0.0f, 0.0f, 1.0f));
	float3 world_tangent =
		pbr_safe_normalize(mul((float3x3)craft_to_world, rotated_tangent),
						   float3(1.0f, 0.0f, 0.0f));

	uint component = current.component;
	output.position = current.raster_position;
	output.world_pos = current.world_position.xyz;
	output.world_normal = world_normal;
	output.world_tangent = world_tangent;
	/* The game draws its ships with a mirrored transform. Mirroring also
	 * reverses the bitangent that the fragment shader rebuilds with a cross
	 * product, so the sign changes with it. */
	output.tangent_sign = determinant((float3x3)craft_to_world) < 0.0f ? -input.tangent.w : input.tangent.w;
	output.uv = input.uv;
	output.lightmap_uv = pbr_lightmap_uv(input);
	output.emissive_mul = mesh_table_lane(AERON_MESH_LANE_EMISSIVE, component);
	output.prim_id = input.prim_id;
	output.surface_flags = (receive_shadow != 0u ? PBR_SHADOW_RECEIVE : 0u) |
						   (screen_shadow != 0u ? PBR_SHADOW_SCREEN : 0u) |
						   (pbr_surface_dark(input.prim_id) ? PBR_SURFACE_DARK : 0u) |
						   ((emissive_light & 31u) << 3u);
	output.variant_row_base = variant_row_base;
	output.variant_group_count = variant_group_count;
	output.material_count = material_count;
#if AERON_PBR_ANIM
	output.model_pos = input.position;
	output.model_normal = input.normal;
#endif
	return output;
}
