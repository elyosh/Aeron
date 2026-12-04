/*
 * Flat sprites' motion vectors (src/scene/sprites.c), with the six-way
 * sprites' vertex shader (scene_sixway_vel.vert): the sprite's motion where
 * frame A of the moment shown, at the unmoved point, times the sprite's
 * opacity, is at least half opaque, as the six-way sprites stamp theirs
 * (scene_sixway_vel.frag). The read is kept inside frame A's crop, so
 * outside the crop it reads the crop's empty border. sprites.c draws no
 * motion for a frame without a crop.
 */
#include "scene_flat_sprite.hlsli"
#include "scene_flat_frame.hlsli"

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
	float2 texel = flat_frame_texel(frame_a, frame_a_box, i.picture * timing.yz);
	if (g_flat.Sample(s_flat, float3(texel * pages.x, frame_a.z)).a * color.a < 0.5)
		discard;
	PSOut o;
	o.normal = 0.0;
	o.velocity = i.velocity;
	return o;
}
