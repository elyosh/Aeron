/*
 * Six-way sprites' motion vectors (src/scene/sprites.c): the sprite's
 * motion where frame A of the moment shown, times the look's opacity, is at
 * least half opaque, as the billboards stamp theirs
 * (scene_billboard3d_vel.frag).
 */
#include "scene_sixway.hlsli"

Texture2DArray<float4> g_shape : register(t0, space2);
SamplerState s_shape : register(s0, space2);

/* the sprite's block is scene_sixway.hlsli's: frame A's crop, the pictures' width, the pages' size and the look's
 * opacity (smoke_tint.a) */

struct PSIn
{
	float4 position : SV_Position;
	float2 picture : TEXCOORD0;
	float2 velocity : TEXCOORD1;
};

struct PSOut
{
	float2 normal : SV_Target0; /* masked off by the pipeline */
	float2 velocity : SV_Target1;
};

PSOut main(PSIn i)
{
	float3 uv = sixway_page_uv(frame_a, frame_a_box, i.picture * timing.y, timing.z);
	if (g_shape.Sample(s_shape, uv).y * smoke_tint.a < 0.5)
		discard;
	PSOut o;
	o.normal = 0.0;
	o.velocity = i.velocity;
	return o;
}
