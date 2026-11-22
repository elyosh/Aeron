/*
 * Back-face fill vertex shader: the shared precise raster position, and the
 * world position for the fog, so the fill costs little more than the
 * transform (no normal or velocity).
 */

#include "scene_pbr_vertex_common.hlsli"

struct BackfaceVSOut
{
	float4 position : SV_Position;
	float3 world_pos : TEXCOORD0;
};

BackfaceVSOut main(VSIn input)
{
	PbrCurrentVertex current;
	pbr_build_current_vertex(input, current);
	BackfaceVSOut output;
	output.position  = current.raster_position;
	output.world_pos = current.world_position.xyz;
	return output;
}
