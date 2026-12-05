/*
 * Scales the opacity target of the six-way sprites drawn at half resolution,
 * the magnified ones (src/scene/sprites.c), up into the sprites'
 * full-resolution opacity target, before the other sprites are drawn. Their image is
 * scaled up over the others after them, by scene_volume_composite.frag.
 * Drawn with the scene's full-screen vertex shader, over the rectangle around
 * them; the colour target isn't written.
 *
 * The opacity target's nearest start and farthest end (red and green, kept with MAX)
 * take the largest of the four half-resolution pixels around, and its opacity
 * their bilinear mix.
 */

Texture2D<float4> g_coarse_opacity : register(t0, space2);
SamplerState s_coarse_opacity : register(s0, space2);

cbuffer Upsample : register(b0, space3)
{
	/* xy unused, zw 1 / the full-resolution opacity target's size in pixels */
	float4 full_size;
};

struct PSIn
{
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
};

struct PSOut
{
	float4 color : SV_Target0;
	float4 opacity : SV_Target1;
};

PSOut main(PSIn i)
{
	PSOut o;
	o.color = 0.0;
	/* the four half-resolution pixels around this pixel's centre, as bilinear filtering reads them, clamped at the
	 * edges. The half-resolution pass maps the whole viewport onto its target, so this pixel's uv is the same in both,
	 * even when the viewport's size is odd and the half-resolution target's is rounded up. */
	float2 uv = i.position.xy * full_size.zw;
	float opacity = g_coarse_opacity.SampleLevel(s_coarse_opacity, uv, 0.0).a;
	float4 starts = g_coarse_opacity.GatherRed(s_coarse_opacity, uv);
	float4 ends = g_coarse_opacity.GatherGreen(s_coarse_opacity, uv);
	o.opacity = float4(max(max(starts.x, starts.y), max(starts.z, starts.w)), max(max(ends.x, ends.y), max(ends.z, ends.w)),
	                 0.0, opacity);
	return o;
}
