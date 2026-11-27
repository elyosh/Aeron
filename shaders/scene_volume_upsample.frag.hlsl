/*
 * Scales the coarse march (src/scene/volume_effect.c) up to the march's
 * resolution: the explosions close to the camera, marched at a fraction of
 * it, written into the march's image and the explosion layer before the
 * other explosions go under them. Drawn with the scene's full-screen vertex
 * shader, over the coarse explosions' rectangles.
 *
 * Each march pixel takes the coarse pixels around it with bilinear weights.
 * Where the scene's depth differs between this pixel and any of those coarse
 * pixels, as along a ship's edge, the coarse rays stopped at another surface
 * than this pixel's would: the pixel stays empty, and the third target marks
 * it (alpha 0) for the close explosions to be marched again there at the
 * march's resolution. Elsewhere it's marked done (alpha 1).
 *
 * The layer's nearest start and farthest end (red and green, kept with MAX
 * blending by the march) take the largest of the coarse pixels around; its
 * opacity the bilinear mix.
 */

Texture2D<float4> g_coarse : register(t0, space2);
Texture2D<float4> g_coarse_layer : register(t1, space2);
Texture2D<float> g_coarse_depth : register(t2, space2);
/* the scene's nearest depth per march pixel (reverse-Z: 1 at the near plane,
 * 0 for the sky; scene_volume_coarse_depth) */
Texture2D<float> g_depth : register(t3, space2);
SamplerState g_coarse_sampler : register(s0, space2);
SamplerState g_coarse_layer_sampler : register(s1, space2);
SamplerState g_coarse_depth_sampler : register(s2, space2);
SamplerState g_depth_sampler : register(s3, space2);

cbuffer Upsample : register(b0, space3)
{
	/* x the march pixels per coarse pixel, yz the coarse image's size in
	 * pixels, w g_depth's pixels per march pixel */
	float4 coarse;
	/* xy g_depth's first pixel, zw its size */
	float4 depth_rect;
	/* x the largest ratio between two depths taken as the same surface */
	float4 edge;
};

struct UpsampleOut
{
	float4 color : SV_Target0;
	float4 layer : SV_Target1;
	float4 mask : SV_Target2;
};

/* Whether two depths are the same surface for the coarse march: both sky, or
 * within edge.x of each other. */
bool same_surface(float a, float b)
{
	if (a <= 0.0 || b <= 0.0)
		return a <= 0.0 && b <= 0.0;
	return max(a, b) <= min(a, b) * edge.x;
}

UpsampleOut main(float4 position : SV_Position)
{
	/* this march pixel's nearest depth, as the march takes it */
	int block = (int)coarse.w;
	int2 first = (int2)depth_rect.xy + (int2)floor(position.xy) * block;
	int2 last = (int2)depth_rect.zw - 1;
	float own = 0.0;
	[loop] for (int y = 0; y < block; ++y)
		[loop] for (int x = 0; x < block; ++x)
			own = max(own, g_depth.Load(int3(min(first + int2(x, y), last), 0)));

	/* the four coarse pixels around, whose centres are at (c + 0.5) * coarse.x */
	float2 p = position.xy / coarse.x - 0.5;
	int2 c0 = (int2)floor(p);
	float2 f = p - (float2)c0;
	int2 cmax = (int2)coarse.yz - 1;
	int2 cs[4] = { clamp(c0, 0, cmax), clamp(c0 + int2(1, 0), 0, cmax), clamp(c0 + int2(0, 1), 0, cmax),
	               clamp(c0 + int2(1, 1), 0, cmax) };
	float w[4] = { (1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y };

	UpsampleOut o;
	o.color = 0.0;
	o.layer = 0.0;
	o.mask = float4(0.0, 0.0, 0.0, 1.0);
	[unroll] for (int i = 0; i < 4; ++i) {
		if (!same_surface(own, g_coarse_depth.Load(int3(cs[i], 0)))) {
			o.mask = 0.0;
			return o;
		}
	}
	[unroll] for (int k = 0; k < 4; ++k) {
		float4 l = g_coarse_layer.Load(int3(cs[k], 0));
		o.color += w[k] * g_coarse.Load(int3(cs[k], 0));
		o.layer.rg = max(o.layer.rg, l.rg);
		o.layer.a += w[k] * l.a;
	}
	return o;
}
