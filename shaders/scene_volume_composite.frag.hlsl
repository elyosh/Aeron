/*
 * Blends the volume effects (src/scene/volume_effect.c) over the scene,
 * right after the opaque meshes: the march's image (premultiplied alpha, at
 * a reduced resolution, each explosion already in the scene's values and
 * faded by the fog) scaled up with bilinear filtering. Drawn with the
 * scene's full-screen vertex shader.
 */

Texture2D<float4> g_march : register(t0, space2);
SamplerState g_march_sampler : register(s0, space2);

cbuffer Composite : register(b0, space3)
{
	/* xy the viewport's uv to the march target's, zw the largest uv: the
	 * centre of the last pixel marched, in the target's top-left (wider
	 * march pixels march only part of it) */
	float4 uv_scale;
};

struct PSIn
{
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
};

float4 main(PSIn input) : SV_Target0
{
	float4 c = g_march.SampleLevel(g_march_sampler, min(input.uv * uv_scale.xy, uv_scale.zw), 0);
	if (c.a <= 0.0 && max(c.r, max(c.g, c.b)) <= 0.0)
		discard;
	return c;
}
