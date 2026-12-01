/*
 * Flat sprites' motion vectors (src/scene/sixway_effect.c), with the six-way
 * sprites' vertex shader (scene_sixway_vel.vert): the sprite's motion where
 * its picture, times its opacity, is at least half opaque, as the billboards
 * stamp theirs (scene_billboard3d_vel.frag).
 */
#include "scene_flat_sprite.hlsli"

Texture2DArray<float4> g_flat : register(t0, space2);
SamplerState s_flat : register(s0, space2);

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
	if (g_flat.Sample(s_flat, float3(flat_sprite_texel(i.picture) * pages.x, crop.z)).a * color.a < 0.5)
		discard;
	PSOut o;
	o.normal = 0.0;
	o.velocity = i.velocity;
	return o;
}
