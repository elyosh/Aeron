/*
 * Blends the six-way sprites (src/scene/sixway_effect.c) over the scene, right
 * after the opaque meshes, when the nearest of them were drawn at half
 * resolution: their image, scaled up with bilinear filtering, over the
 * full-resolution image of the others, which are behind them. Drawn with the
 * scene's full-screen vertex shader. Without sprites at half resolution, the
 * composite is scene_volume_composite.frag.
 */

Texture2D<float4> g_full : register(t0, space2);
Texture2D<float4> g_coarse : register(t1, space2);
SamplerState s_full : register(s0, space2);
SamplerState s_coarse : register(s1, space2);

cbuffer Composite : register(b0, space3)
{
	/* xy the viewport's uv to the half-resolution image's */
	float4 coarse_scale;
};

struct PSIn
{
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
};

float4 main(PSIn input) : SV_Target0
{
	float4 full = g_full.SampleLevel(s_full, input.uv, 0);
	float4 coarse = g_coarse.SampleLevel(s_coarse, input.uv * coarse_scale.xy, 0);
	float4 c = coarse + (1.0 - coarse.a) * full;
	if (c.a <= 0.0 && max(c.r, max(c.g, c.b)) <= 0.0)
		discard;
	return c;
}
