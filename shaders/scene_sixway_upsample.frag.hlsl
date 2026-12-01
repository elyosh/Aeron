/*
 * Scales the explosion layer of the six-way sprites drawn at half resolution,
 * the magnified ones (src/scene/sixway_effect.c), up into the sprites'
 * full-resolution layer, before the other sprites go under them. Their image
 * isn't scaled up here: the composite reads it at half resolution
 * (scene_sixway_composite.frag). Drawn with the scene's full-screen vertex
 * shader, over the rectangle around them; the image target isn't written.
 *
 * The layer's nearest start and farthest end (red and green, kept with MAX)
 * take the largest of the four half-resolution pixels around, and its opacity
 * their bilinear mix.
 */

Texture2D<float4> g_coarse_layer : register(t0, space2);
SamplerState s_coarse_layer : register(s0, space2);

cbuffer Upsample : register(b0, space3)
{
	/* xy the half-resolution layer's size in pixels, zw 1 / that */
	float4 coarse_size;
};

struct PSIn
{
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
};

struct PSOut
{
	float4 color : SV_Target0;
	float4 layer : SV_Target1;
};

PSOut main(PSIn i)
{
	/* this pixel's centre in half-resolution pixels */
	float2 coarse = i.position.xy * 0.5;
	PSOut o;
	o.color = 0.0;
	/* the four half-resolution pixels around, as bilinear filtering reads them, clamped at the edges */
	float2 uv = coarse * coarse_size.zw;
	float opacity = g_coarse_layer.SampleLevel(s_coarse_layer, uv, 0.0).a;
	float4 starts = g_coarse_layer.GatherRed(s_coarse_layer, uv);
	float4 ends = g_coarse_layer.GatherGreen(s_coarse_layer, uv);
	o.layer = float4(max(max(starts.x, starts.y), max(starts.z, starts.w)), max(max(ends.x, ends.y), max(ends.z, ends.w)),
	                 0.0, opacity);
	return o;
}
