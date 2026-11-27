/*
 * The scene's nearest depth over the render pixels of each pixel of the
 * coarse march (src/scene/volume_effect.c): explosions close to the camera,
 * whose voxels cover several march pixels, are marched at a fraction of the
 * march's resolution, and their rays stop at this depth, as the march's own
 * rays stop at the nearest depth of their render pixels. Reverse-Z: the
 * largest value is the nearest. Drawn with the scene's full-screen vertex
 * shader.
 */

Texture2D<float> g_depth : register(t0, space2);
SamplerState g_depth_sampler : register(s0, space2);

cbuffer CoarseDepth : register(b0, space3)
{
	/* x the render pixels per coarse pixel along each axis, yz the viewport's
	 * first render pixel */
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
