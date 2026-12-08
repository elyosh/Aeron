// Applies the denoiser's input transform, which is Open Image Denoise's
// transform for HDR color with its log transfer function. It multiplies by
// the input scale, clamps to [0, max float], then computes
// log(x + 1) / log(65505). It writes the network's input as half floats,
// padded to a multiple of 16 with zeros: red and green in the first plane,
// then blue and zero (a tensor of 3 channels: cnn.h).
StructuredBuffer<float> g_color : register(t0, space0); // RGB per texel, top row first
RWStructuredBuffer<uint> g_dst : register(u0, space1);

cbuffer Params : register(b0, space2) {
	uint g_h, g_w; // padded
	uint g_image_h, g_image_w;
	float g_scale; // scales the input
	float g_norm;  // 1 / log(65505)
	uint g_stride; // threads per row of the dispatch
	uint g_pad;
};

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	const uint i = id.x + id.y * g_stride;
	if (i >= g_h * g_w)
		return;
	const uint y = i / g_w, x = i % g_w;
	float v[3];
	[unroll] for (uint c = 0; c < 3; ++c) {
		v[c] = 0.0f;
		if (y < g_image_h && x < g_image_w) {
			v[c] = g_color[(y * g_image_w + x) * 3 + c] * g_scale;
			v[c] = isnan(v[c]) ? 0.0f : clamp(v[c], 0.0f, 3.402823466e38f);
			v[c] = log(v[c] + 1.0f) * g_norm;
		}
	}
	g_dst[y * g_w + x] = f32tof16(v[0]) | (f32tof16(v[1]) << 16);
	g_dst[(g_h + y) * g_w + x] = f32tof16(v[2]);
}
