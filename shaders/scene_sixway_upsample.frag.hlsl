/*
 * Scales the six-way sprites drawn at half resolution, the magnified ones
 * (src/scene/sixway_effect.c), up into the sprites' full-resolution buffer
 * and explosion layer, before the other sprites go under them. Drawn with
 * the scene's full-screen vertex shader, over the rectangle around them.
 *
 * The light and opacity are the bilinear mix of the coarse pixels around.
 * The layer's nearest start and farthest end (red and green, kept with MAX)
 * take the largest of the four coarse pixels around, and its opacity the
 * bilinear mix.
 */

Texture2D<float4> g_coarse : register(t0, space2);
Texture2D<float4> g_coarse_layer : register(t1, space2);
SamplerState s_coarse : register(s0, space2);
SamplerState s_coarse_layer : register(s1, space2);

cbuffer Upsample : register(b0, space3)
{
	/* xy the coarse buffer's size in pixels, zw 1 / that */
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
	/* this pixel's centre in coarse pixels */
	float2 coarse = i.position.xy * 0.5;
	float2 uv = coarse * coarse_size.zw;
	PSOut o;
	o.color = g_coarse.SampleLevel(s_coarse, uv, 0.0);
	float opacity = g_coarse_layer.SampleLevel(s_coarse_layer, uv, 0.0).a;
	int2 base = (int2)floor(coarse - 0.5);
	int2 last = (int2)coarse_size.xy - 1;
	float2 ends = 0.0;
	[unroll] for (int k = 0; k < 4; ++k) {
		int2 p = clamp(base + int2(k & 1, k >> 1), 0, last);
		ends = max(ends, g_coarse_layer.Load(int3(p, 0)).rg);
	}
	o.layer = float4(ends, 0.0, opacity);
	return o;
}
