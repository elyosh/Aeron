/*
 * The particles' image (src/scene/particles.c): at the start of the view's
 * first ring, writes the explosion layer so far (the volume effects' and the
 * six-way sprites') into the particles' layer, which was just cleared, at
 * the render's resolution. The particles are then drawn over it with the
 * layer's blends, which combine them as merging two layers does
 * (scene_sprites_layer_merge.frag): the nearest start, the farthest end, and
 * the two opacities one over the other. It's drawn over the viewport with
 * the scene's full-screen vertex shader, and the particles' image isn't
 * written.
 */

/* storage texture 0: the explosion layer so far, at the render's resolution or in blocks */
Texture2D<float4> g_explosion_layer : register(t0, space2);

cbuffer Seed : register(b0, space3)
{
	/* x: the size of a block of the layer so far, in render pixels */
	float4 seed;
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

PSOut main(PSIn input)
{
	PSOut o;
	o.color = 0.0;
	o.layer = g_explosion_layer.Load(int3((int2)floor(input.position.xy / seed.x), 0));
	return o;
}
