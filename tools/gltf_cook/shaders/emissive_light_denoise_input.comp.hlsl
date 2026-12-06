// The denoiser's input transform, Open Image Denoise's for HDR colour with
// its log transfer function: times the input scale, clamped to [0, max
// float], then log(x + 1) / log(65505). It writes the 3 planes of the
// network's input, which is padded to a multiple of 16 with zeros.
StructuredBuffer<float> g_color : register(t0, space0); // RGB per texel, top row first
RWStructuredBuffer<float> g_dst : register(u0, space1);

cbuffer Params : register(b0, space2) {
	uint g_h, g_w; // padded
	uint g_image_h, g_image_w;
	float g_scale; // the input scale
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
	[unroll] for (uint c = 0; c < 3; ++c) {
		float v = 0.0f;
		if (y < g_image_h && x < g_image_w) {
			v = g_color[(y * g_image_w + x) * 3 + c] * g_scale;
			v = isnan(v) ? 0.0f : clamp(v, 0.0f, 3.402823466e38f);
			v = log(v + 1.0f) * g_norm;
		}
		g_dst[(c * g_h + y) * g_w + x] = v;
	}
}
