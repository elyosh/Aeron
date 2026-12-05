/*
 * Ribbons (src/scene/ribbons.c): the picture, premultiplied, from the pool's
 * flat array, repeated along the ribbon, times the vertex colour. The
 * picture is empty outside its frame's crop. A texel without opacity or
 * colour is left out (scene_picture.hlsli). Drawn after
 * the effects, a ribbon fades by their smoke in front of it, per pixel
 * (scene_effects_opacity.hlsli), as the billboards do.
 */
#include "scene_effects_opacity.hlsli"
#include "scene_flat_frame.hlsli"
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
	nointerpolation float4 box : TEXCOORD3;
	nointerpolation float2 size : TEXCOORD4;
};

float4 main(VSOut i) : SV_Target
{
	float level = flat_frame_level(i.crop, ddx(i.picture) * i.size, ddy(i.picture) * i.size);
	float4 c = flat_frame_read(g_flat, s_flat, pages.x, i.crop, i.box, ribbon_point(i.picture, i.size), level) * i.color;
	if (scene_picture_empty(c))
		discard;
	return c * scene_effects_opacity_fade(g_opacity_volumes, g_opacity_sprites, g_opacity_particles, fog,
	                                      i.position.xy, i.world);
}
