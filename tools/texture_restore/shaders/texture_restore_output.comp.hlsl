// Writes the restoration network's output (texture_restore.c) over the
// image's colors. It maps a tensor of 3 channels (cnn.h) of the network's
// size from -1..1 to 0..255, and rounds. The image's alpha doesn't change.
StructuredBuffer<uint> g_src : register(t0, space0);     // holds two planes: red and green, then blue
RWStructuredBuffer<uint> g_image : register(u0, space1); // holds RGBA8 texels, top row first

cbuffer Params : register(b0, space2) {
	uint g_h, g_w; // set the network's size
	uint g_image_h, g_image_w;
	uint g_stride; // counts the threads per row of the dispatch
	uint3 g_pad;
};

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	const uint i = id.x + id.y * g_stride;
	if (i >= g_image_h * g_image_w)
		return;
	const uint y = i / g_image_w, x = i % g_image_w;
	const uint at = y * g_w + x;
	const uint rg = g_src[at], b = g_src[g_h * g_w + at];
	const float3 v = saturate((float3(f16tof32(rg), f16tof32(rg >> 16), f16tof32(b)) + 1.0f) * 0.5f) * 255.0f;
	const uint3 q = (uint3)floor(v + 0.5f);
	g_image[i] = q.r | (q.g << 8) | (q.b << 16) | (g_image[i] & 0xFF000000u);
}
