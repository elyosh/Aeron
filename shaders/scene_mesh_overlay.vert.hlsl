#include "scene_fog.hlsli"
cbuffer OverlayVS : register(b0, space1) {
	row_major float4x4 view_proj;
	row_major float4x4 model_to_world;
	/* x = view-space depth bias, y = 1 when the fog fades the colour as
	 * well as the alpha (additive and premultiplied blending) */
	float4             params;
	uint               mesh_table_base;
	uint               table_component_count;
	uint2              _pad;
	/* Zero for no fade. */
	SceneFog           fog;
};
#include "mesh_table_layout.hlsli"
/* The fog volume, storage texture 0, then the storage buffers. */
Texture3D<float4>        g_fog_volume : register(t0, space0);
StructuredBuffer<float4> mesh_tables  : register(t1, space0);
struct VSIn {
	float3 pos : POSITION;
	float2 uv : TEXCOORD0;
	float  component : COLOR0;
	float3 normal : NORMAL;
};
/* The world position and normal are read by the lit overlays only. `fog`
 * is what the colour and the alpha keep through the fog: what is under an
 * overlay is already in fog, so the overlay only fades out. */
struct VSOut {
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
	float3 world_pos : TEXCOORD1;
	float3 world_normal : TEXCOORD2;
	float2 fog : TEXCOORD3;
};
VSOut main(VSIn input) {
	VSOut output;
	int   component = clamp((int)round(input.component), 0,
							 (int)table_component_count - 1);
	uint table_base = mesh_table_base;
	output.uv           = input.uv;
	output.world_pos    = float3(0, 0, 0);
	output.world_normal = float3(0, 0, 1);
	output.fog          = float2(1, 1);
	if (mesh_tables[table_base + 3u * table_component_count +
					AERON_MESH_LANE_VISIBILITY * AERON_MESH_LANE_VEC4(table_component_count) +
					((uint)component >> 2u)][(uint)component & 3u] < 0.5f) {
		output.pos = float4(0, 0, 0, -1);
		return output;
	}
	float4 rotation_row_0 = mesh_tables[table_base + (uint)component * 3u + 0u];
	float4 rotation_row_1 = mesh_tables[table_base + (uint)component * 3u + 1u];
	float4 rotation_row_2 = mesh_tables[table_base + (uint)component * 3u + 2u];
	float3 articulated_position =
		float3(dot(rotation_row_0.xyz, input.pos) + rotation_row_0.w,
			   dot(rotation_row_1.xyz, input.pos) + rotation_row_1.w,
			   dot(rotation_row_2.xyz, input.pos) + rotation_row_2.w);
	float3 articulated_normal = float3(dot(rotation_row_0.xyz, input.normal), dot(rotation_row_1.xyz, input.normal),
									   dot(rotation_row_2.xyz, input.normal));
	float4 world_position = mul(model_to_world, float4(articulated_position, 1));
	float4 clip_position  = mul(view_proj, world_position);
	if (params.x > 0.0f && clip_position.w - params.x > 0.001f) {
		clip_position.z = clip_position.z * clip_position.w / (clip_position.w - params.x);
	}
	/* As the mesh shader turns its normals. */
	float3 world_normal = mul((float3x3)model_to_world, articulated_normal);
	float  length_sq    = dot(world_normal, world_normal);
	output.pos          = clip_position;
	output.world_pos    = world_position.xyz;
	output.world_normal = length_sq > 1e-12f ? world_normal * rsqrt(length_sq) : float3(0, 0, 1);
	float fade          = scene_fog_effect_transmittance(g_fog_volume, fog, world_position.xyz);
	output.fog          = float2(lerp(1.0f, fade, params.y), fade);
	return output;
}
