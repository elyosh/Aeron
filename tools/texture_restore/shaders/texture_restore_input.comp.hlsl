// Makes the restoration network's input (texture_restore.c). It maps the
// image's colors from 0..255 to -1..1 into a tensor of 3 channels (cnn.h):
// two planes, red and green, then blue and 0. The tensor has the network's
// size, which pads the image at the bottom and right. Like the PyTorch
// runner, the padding mirrors the image without repeating its last row and
// column, or repeats them when the image is too small to mirror.
StructuredBuffer<uint> g_image : register(t0, space0); // holds RGBA8 texels, top row first
RWStructuredBuffer<uint> g_dst : register(u0, space1);

cbuffer Params : register(b0, space2) {
	uint g_h, g_w; // set the network's size
	uint g_image_h, g_image_w;
	uint g_repeat; // is 1 to repeat the last row and column, 0 to mirror
	uint g_stride; // counts the threads per row of the dispatch
	uint2 g_pad;
};

uint source(uint i, uint size) {
	if (i < size)
		return i;
	return g_repeat != 0u ? size - 1 : 2 * (size - 1) - i;
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	const uint i = id.x + id.y * g_stride;
	if (i >= g_h * g_w)
		return;
	const uint y = i / g_w, x = i % g_w;
	const uint p = g_image[source(y, g_image_h) * g_image_w + source(x, g_image_w)];
	const float3 v = float3(p & 255u, (p >> 8) & 255u, (p >> 16) & 255u) / 255.0f * 2.0f - 1.0f;
	g_dst[i] = f32tof16(v.r) | (f32tof16(v.g) << 16);
	g_dst[g_h * g_w + i] = f32tof16(v.b);
}
