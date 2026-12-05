/*
 * Ribbons (src/scene/ribbons.c): each vertex on its side of the ribbon,
 * across the line from the camera, faded by the fog in front of it.
 */
#include "scene_fog.hlsli"
#include "scene_ribbon.hlsli"

/* RibbonVS in ribbons.c */
cbuffer RibbonVS : register(b0, space1)
{
	row_major float4x4 view_proj;
	/* xyz the camera, in the scene */
	float4 camera;
	/* zero without fog */
	SceneFog fog;
};

/* the fog volume, storage texture 0 */
Texture3D<float4> g_fog_volume : register(t0, space0);

struct VSOut
{
	float4 position : SV_Position;
	/* x 0 to 1 across the picture, y along it, before it wraps */
	float2 picture : TEXCOORD0;
	float4 color : COLOR0;
	float3 world : TEXCOORD1;
	nointerpolation float4 crop : TEXCOORD2;
	nointerpolation float4 box : TEXCOORD3;
	nointerpolation float2 size : TEXCOORD4;
};

VSOut main(RibbonVertex v)
{
	VSOut o;
	o.world = ribbon_vertex_position(v, camera.xyz);
	o.position = mul(view_proj, float4(o.world, 1.0));
	o.picture = float2(v.edge.x > 0.0 ? 1.0 : 0.0, v.edge.z);
	/* What is behind the ribbon is already in fog, so the ribbon only fades
	 * out: its light and its opacity, as it's premultiplied. */
	o.color = v.color * scene_fog_effect_transmittance(g_fog_volume, fog, o.world);
	o.crop = v.crop;
	o.box = v.box;
	o.size = v.size;
	return o;
}
