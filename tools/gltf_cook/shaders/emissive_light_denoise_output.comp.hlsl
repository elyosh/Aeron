// The denoiser's output transform, Open Image Denoise's: clamped to [0, max
// float], exp(x * log(65505)) - 1, then divided by the input scale. It reads a
// band of the network's output and writes its rows of the image.
StructuredBuffer<uint> g_src : register(t0, space0); // the band: half floats, red and green, then blue
RWStructuredBuffer<float> g_color : register(u0, space1); // RGB per texel, top row first

cbuffer Params : register(b0, space2) {
	uint g_w;    // padded
	uint g_image_w;
	uint g_y0;   // the band's first row
	uint g_rows; // the rows to write
	uint g_src_rows;
	float g_output_scale; // 1 / the input scale
	float g_denorm;       // log(65505)
	uint g_stride;        // threads per row of the dispatch
};

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	const uint i = id.x + id.y * g_stride;
	if (i >= g_rows * g_image_w)
		return;
	const uint y = i / g_image_w, x = i % g_image_w;
	const uint rg = g_src[y * g_w + x], b = g_src[(g_src_rows + y) * g_w + x];
	const float network[3] = { f16tof32(rg), f16tof32(rg >> 16), f16tof32(b) };
	[unroll] for (uint c = 0; c < 3; ++c) {
		float v = network[c];
		v = isnan(v) ? 0.0f : clamp(v, 0.0f, 3.402823466e38f);
		v = exp(v * g_denorm) - 1.0f;
		g_color[((g_y0 + y) * g_image_w + x) * 3 + c] = v * g_output_scale;
	}
}
