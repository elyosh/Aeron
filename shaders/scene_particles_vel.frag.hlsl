/*
 * Particles' motion vectors (src/scene/particles.c): the particle's motion
 * where frame A of the moment shown, times the particle's opacity, is at
 * least half opaque, as the six-way sprites stamp theirs
 * (scene_sixway_vel.frag). A flat look's frame is read from the flat
 * array, where a sprite flipbook's crops have an empty border.
 */
#include "scene_flat_frame.hlsli"
#include "scene_sixway_maps.hlsli"
#include "scene_particles_frag.hlsli"

/* the pool's shape pages (the opacity in green), and its flat pages */
Texture2DArray<float4> g_shape : register(t0, space2);
Texture2DArray<float4> g_flat : register(t1, space2);
SamplerState s_shape : register(s0, space2);
SamplerState s_flat : register(s1, space2);

struct PSIn
{
	float4 position : SV_Position;
	float2 picture_px : TEXCOORD0;
	float2 velocity : TEXCOORD1;
	nointerpolation float4 frame_a : TEXCOORD2;
	nointerpolation float4 frame_a_box : TEXCOORD3;
	nointerpolation float opacity : TEXCOORD4;
	nointerpolation float flat : TEXCOORD5;
};

struct PSOut
{
	float2 normal : SV_Target0; /* masked off by the pipeline */
	float2 velocity : SV_Target1;
};

PSOut main(PSIn i)
{
	if (i.flat > 0.5) {
		/* a frame without a crop shows nothing; outside the crop, the read shows the crop's empty border */
		if (i.frame_a.w < 0.5)
			discard;
		float2 texel = flat_frame_texel(i.frame_a, i.frame_a_box, i.picture_px);
		if (g_flat.Sample(s_flat, float3(texel * pages.w, i.frame_a.z)).a * i.opacity < 0.5)
			discard;
	} else {
		if (!sixway_in_frame(i.frame_a, i.frame_a_box, i.picture_px))
			discard;
		float3 uv = sixway_page_uv(i.frame_a, i.frame_a_box, i.picture_px, pages.x);
		if (g_shape.Sample(s_shape, uv).y * i.opacity < 0.5)
			discard;
	}
	PSOut o;
	o.normal = 0.0;
	o.velocity = i.velocity;
	return o;
}
