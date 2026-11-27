/*
 * Six-way sprites' motion vectors (src/scene/sixway_effect.c): the sprite's
 * motion where frame A of the moment shown is at least half opaque, as the
 * billboards stamp theirs (scene_billboard3d_vel.frag).
 */
#include "scene_sixway.hlsli"

Texture2DArray<float4> g_colour : register(t0, space2);
SamplerState s_colour : register(s0, space2);

cbuffer SixwayVelFS : register(b0, space3)
{
	/* frame A's crop: xy its first texel in its page, z the page; where it
	 * starts in the picture and its size (scene_sixway.frag's) */
	float4 frame_a;
	float4 frame_a_box;
	/* y the pictures' width in pixels, z 1 / the pages' size */
	float4 timing;
};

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
	if (g_colour.Sample(s_colour, uv).b < 0.5)
		discard;
	PSOut o;
	o.normal = 0.0;
	o.velocity = i.velocity;
	return o;
}
