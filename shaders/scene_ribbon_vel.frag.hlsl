/*
 * Ribbons' velocity (src/scene/ribbons.c): stamps the velocity
 * (SV_Target1) where the ribbon is at least half opaque, as the billboards do
 * (scene_billboard3d_vel.frag). SV_Target0 is the normal G-buffer, masked off
 * by the pipeline.
 */
#include "scene_flat_frame.hlsli"
#include "scene_ribbon.hlsli"

Texture2DArray<float4> g_flat : register(t0, space2);
SamplerState s_flat : register(s0, space2);

/* RibbonVelFS in ribbons.c */
cbuffer RibbonVelFS : register(b0, space3)
{
	/* x 1 / the size of the flat array's layers */
	float4 pages;
};

struct VSOut
{
	float4 position : SV_Position;
	float2 picture : TEXCOORD0;
	float2 vel : TEXCOORD1;
	float opacity : TEXCOORD2;
	nointerpolation float4 crop : TEXCOORD3;
	nointerpolation float4 box : TEXCOORD4;
	nointerpolation float2 size : TEXCOORD5;
};

struct FSOut
{
	float2 normal : SV_Target0;
	float2 velocity : SV_Target1;
};

FSOut main(VSOut i)
{
	float level = flat_frame_level(i.crop, ddx(i.picture) * i.size, ddy(i.picture) * i.size);
	float a = flat_frame_read(g_flat, s_flat, pages.x, i.crop, i.box, ribbon_point(i.picture, i.size), level).a *
	          i.opacity;
	if (a < 0.5)
		discard;
	FSOut o;
	o.normal = float2(0.0, 0.0);
	o.velocity = i.vel;
	return o;
}
