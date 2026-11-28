/*
 * The scene's nearest depth for the explosions' march (src/scene/volume_effect.c), in one dispatch: over the render
 * pixels of each march pixel, which every explosion's rays stop at, and over the march pixels of each pixel of the
 * coarse march, for the explosions close to the camera. Reverse-Z: the largest value is the nearest. Each thread is a
 * march pixel; a coarse pixel's march pixels lie in its 8 x 8 group (coarse is 2 or 4), and the first of them takes
 * their nearest after a barrier.
 */

/* the scene's depth, read at texel centres (a compute shader without its sampler can't be made on Metal) */
Texture2D<float> g_depth : register(t0, space0);
SamplerState g_depth_sampler : register(s0, space0);
RWTexture2D<float> g_march_depth : register(u0, space1);
RWTexture2D<float> g_coarse_depth : register(u1, space1);

cbuffer Depth : register(b0, space2)
{
	/* xy the first march pixel (a multiple of 8, so a coarse pixel's march pixels are in one group), zw the march's
	 * size */
	int4 area;
	/* x the render pixels per march pixel, yz the viewport's first render pixel, w the march pixels per coarse pixel
	 * (0: no coarse march) */
	int4 block;
	/* xy 1 / the depth texture's size, zw its size */
	float4 depth_size;
	/* xy the coarse image's size */
	int4 coarse_size;
};

groupshared float g_nearest[64];

[numthreads(8, 8, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex)
{
	int2 pixel = area.xy + int2(group.xy) * 8 + int2(thread.xy);
	bool inside = all(pixel < area.zw);
	int n = block.x;
	int2 first = block.yz + pixel * n;
	int2 last = int2(depth_size.zw) - 1;
	float nearest = 0.0;
	[branch] if (n == 2) {
		/* the usual 2 x 2: one gather of the four texels around their shared corner (the sampler clamps at the edges) */
		float4 four = g_depth.GatherRed(g_depth_sampler, float2(first + 1) * depth_size.xy);
		nearest = max(max(four.x, four.y), max(four.z, four.w));
	} else {
		[loop] for (int y = 0; y < n; ++y)
			[loop] for (int x = 0; x < n; ++x)
				nearest = max(nearest, g_depth.SampleLevel(g_depth_sampler, (float2(min(first + int2(x, y), last)) + 0.5) * depth_size.xy, 0));
	}
	if (inside)
		g_march_depth[pixel] = nearest;
	/* the coarse pixels: the first march pixel of each takes the nearest of its block */
	g_nearest[index] = inside ? nearest : 0.0;
	GroupMemoryBarrierWithGroupSync();
	int c = block.w;
	if (c > 1 && (thread.x % (uint)c) == 0u && (thread.y % (uint)c) == 0u) {
		float coarse = 0.0;
		for (int y = 0; y < c; ++y)
			for (int x = 0; x < c; ++x)
				coarse = max(coarse, g_nearest[(thread.y + (uint)y) * 8u + thread.x + (uint)x]);
		int2 cp = pixel / c;
		if (all(cp < coarse_size.xy))
			g_coarse_depth[cp] = coarse;
	}
}
