/*
 * Particles (src/scene/particles.c): blends the particles over the scene,
 * in the forward pass before the overlay billboards. Their colour is the
 * weighted mean of their colours (the weighted sums of colour over those of
 * opacity, scene_particles.frag) times the share of the light behind them
 * that they hide; premultiplied "over". Drawn with the scene's full-screen
 * vertex shader. The two images are the viewport's size.
 */

Texture2D<float4> g_sums : register(t0, space2);
Texture2D<float4> g_hidden : register(t1, space2);
SamplerState s_sums : register(s0, space2);
SamplerState s_hidden : register(s1, space2);

struct PSIn
{
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
};

float4 main(PSIn i) : SV_Target0
{
	float hidden = g_hidden.SampleLevel(s_hidden, i.uv, 0.0).r;
	if (hidden <= 0.0)
		discard;
	float4 sums = g_sums.SampleLevel(s_sums, i.uv, 0.0);
	return float4(sums.rgb / max(sums.a, 1e-6) * hidden, hidden);
}
