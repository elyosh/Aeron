/*
 * The nearest depth over blocks of a depth image (src/scene/volume_effect.c):
 * the scene's depth over the render pixels of each march pixel, once for
 * every explosion's rays; then that over the march pixels of each pixel of
 * the coarse march, for the explosions close to the camera, marched at a
 * fraction of the march's resolution. Reverse-Z: the largest value is the
 * nearest. Drawn with the scene's full-screen vertex shader.
 */

Texture2D<float> g_depth : register(t0, space2);
SamplerState g_depth_sampler : register(s0, space2);

cbuffer CoarseDepth : register(b0, space3)
{
	/* x the depth image's pixels per output pixel along each axis, yz its
	 * first pixel */
	float4 block;
	/* xy the depth texture's size */
	float4 depth_size;
};

float main(float4 position : SV_Position) : SV_Target0
{
	int n = (int)block.x;
	int2 first = (int2)block.yz + (int2)floor(position.xy) * n;
	int2 last = (int2)depth_size.xy - 1;
	float nearest = 0.0;
	[loop] for (int y = 0; y < n; ++y)
		[loop] for (int x = 0; x < n; ++x)
			nearest = max(nearest, g_depth.Load(int3(min(first + int2(x, y), last), 0)));
	return nearest;
}
