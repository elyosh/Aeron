/*
 * Ribbons' velocity (src/scene/ribbons.c): stamps the velocity
 * (SV_Target1) where the ribbon is at least half opaque, as the billboards do
 * (scene_billboard3d_vel.frag). SV_Target0 is the normal G-buffer, masked off
 * by the pipeline.
 */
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
	nointerpolation float2 size : TEXCOORD4;
};

struct FSOut
{
	float2 normal : SV_Target0;
	float2 velocity : SV_Target1;
};

FSOut main(VSOut i)
{
	float level = ribbon_level(ddx(i.picture), ddy(i.picture), i.crop, i.size);
	float2 texel = ribbon_texel(i.picture, i.crop, i.size);
	float a = g_flat.SampleLevel(s_flat, float3(texel * pages.x, i.crop.z), level).a * i.opacity;
	if (a < 0.5)
		discard;
	FSOut o;
	o.normal = float2(0.0, 0.0);
	o.velocity = i.vel;
	return o;
}
