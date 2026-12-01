/*
 * Ribbons (src/scene/ribbons.c): the picture, premultiplied, from the pool's
 * flat array, repeated along the ribbon, times the vertex colour. A texel
 * without opacity or colour is left out (scene_picture.hlsli). Drawn after
 * the effects, a ribbon fades by their smoke in front of it, per pixel
 * (scene_effects_opacity.hlsli), as the billboards do.
 */
#include "scene_effects_opacity.hlsli"
#include "scene_picture.hlsli"
#include "scene_ribbon.hlsli"

Texture2DArray<float4> g_flat : register(t0, space2);
SamplerState s_flat : register(s0, space2);
/* The effects' opacity targets, storage textures 0 to 2, after the sampled
 * texture (AeronSceneEffects_BindOpacity). */
Texture2D<float4> g_opacity_volumes : register(t1, space2);
Texture2D<float4> g_opacity_sprites : register(t2, space2);
Texture2D<float4> g_opacity_particles : register(t3, space2);

/* RibbonFS in ribbons.c */
cbuffer RibbonFS : register(b0, space3)
{
	/* x 1 / the size of the flat array's layers */
	float4 pages;
	/* the effects' opacity targets' values (the fog itself fades the ribbons
	 * per vertex) */
	SceneFog fog;
};

struct VSOut
{
	float4 position : SV_Position;
	float2 picture : TEXCOORD0;
	float4 color : COLOR0;
	float3 world : TEXCOORD1;
	nointerpolation float4 crop : TEXCOORD2;
	nointerpolation float2 size : TEXCOORD3;
};

float4 main(VSOut i) : SV_Target
{
	float level = ribbon_level(ddx(i.picture), ddy(i.picture), i.crop, i.size);
	float2 texel = ribbon_texel(i.picture, i.crop, i.size);
	float4 c = g_flat.SampleLevel(s_flat, float3(texel * pages.x, i.crop.z), level) * i.color;
	if (scene_picture_empty(c))
		discard;
	return c * scene_effects_opacity_fade(g_opacity_volumes, g_opacity_sprites, g_opacity_particles, fog,
	                                      i.position.xy, i.world);
}
