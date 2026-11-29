/*
 * Merges the six-way sprites' explosion layer with the volume effects'
 * layer (src/scene/sixway_effect.c), at the render's resolution. What is
 * drawn after the explosions reads the result (scene_volume_layer.hlsli).
 * For each pixel it keeps the nearest start of the smoke, the farthest end,
 * and the two opacities combined. It's drawn over the viewport with the
 * scene's full-screen vertex shader.
 */

/* storage textures 0 and 1: the sprites' layer, at the render's resolution, and the volumes', in blocks */
Texture2D<float4> g_sixway_layer : register(t0, space2);
Texture2D<float4> g_volume_layer : register(t1, space2);

cbuffer Merge : register(b0, space3)
{
	/* x: the size of a block of the volumes' layer, in render pixels */
	float4 merge;
};

struct PSIn
{
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
};

float4 main(PSIn input) : SV_Target0
{
	int2 pixel = (int2)input.position.xy;
	float4 a = g_sixway_layer.Load(int3(pixel, 0));
	float4 b = g_volume_layer.Load(int3((int2)floor(input.position.xy / merge.x), 0));
	/* red is 1 / the start and green the end / 256 (0 when there's no smoke), so MAX keeps the nearest start and
	   the farthest end; the opacities combine as one layer over the other */
	return float4(max(a.r, b.r), max(a.g, b.g), 0.0, 1.0 - (1.0 - a.a) * (1.0 - b.a));
}
