// Runs a 3x3 convolution of a network on the GPU (cnn.c), with zero padding
// and a bias. Then it applies a ReLU when g_relu is set (leaky, with slope
// g_leak below 0), and adds the texel of g_add when g_add_on is set. It
// reads the input in one of these ways:
//   (neither): one input of the output's size.
//   DOWN:      with a stride of 2, so the input is twice the output's size.
//   UP:        upsampled 2x (nearest), so the input is half the output's size.
// With CAT, it also reads src1, which has the output's size, and src1's
// channels come after src0's. With POOL, it max-pools the output 2x2 to half
// size.
//
// Tensors hold half floats, two channels in each uint: channel 2k in the
// low 16 bits and channel 2k + 1 in the high 16 bits. So a tensor has one
// plane of uints per pair of channels. A plane holds `rows` rows of the
// tensor starting at row `row0`: the whole tensor or a band. Texels outside
// the tensor read as zero. The uints avoid 16-bit types in buffers, which
// shadercross can't compile to DXIL.
//
// Each thread computes BLOCK x BLOCK texels of OCB output channels. The
// weights of IC_CHUNK input channels at a time go to threadgroup memory.
// The multiply-adds take nearly all the time, on an Apple M4 Pro at least,
// so the loop does little else. The sums are kept in pairs of output
// channels, so that GPUs with packed 16-bit math (AMD, Intel, NVIDIA) do two
// multiply-adds in one instruction.
//
// Without HALF_VALUES, everything is in floats. With HALF_VALUES, the input
// texels and the weights are halves, and the shader needs 16-bit types. The
// sums are floats, or halves when HALF_SUMS is also set. On an Apple M4 Pro,
// HALF_VALUES makes the emissive light's denoiser about 1.4 times faster,
// and HALF_SUMS makes the texture restoration about 20% faster. GPUs that do
// two 16-bit multiply-adds per instruction should gain more.
//
// Tried on an Apple M4 Pro and left out: more output channels or texels per
// thread (the 32-bit shader spills registers, and the 16-bit one is no
// faster), threadgroups of 128 or 256 threads (no faster), and Winograd's
// F(2x2, 3x3) (fewer multiplications but slower, from the registers and the
// extra additions it needs).

StructuredBuffer<uint> g_src0 : register(t0, space0);
StructuredBuffer<uint> g_src1 : register(t1, space0);
StructuredBuffer<uint> g_add : register(t2, space0);
StructuredBuffer<float4> g_weight : register(t3, space0); // holds [ic][3][3][oc], with oc padded to a multiple of OCB
StructuredBuffer<float> g_bias : register(t4, space0);    // is padded to a multiple of OCB
RWStructuredBuffer<uint> g_dst : register(u0, space1);

cbuffer Params : register(b0, space2) {
	uint g_h, g_w;   // set the convolution's size: its output size before pooling
	uint g_c0, g_c1; // count the input channels of src0 and src1 (CAT), both even
	uint g_oc;       // counts the output channels
	uint g_y0, g_y1; // set the rows to compute, before pooling
	uint g_never;    // is never 12345: see below
	int g_src0_row0;
	uint g_src0_rows;
	int g_src1_row0;
	uint g_src1_rows;
	int g_add_row0;
	uint g_add_rows;
	int g_dst_row0; // counts rows after pooling
	uint g_dst_rows;
	uint g_relu;   // is 1 to apply a ReLU after the bias
	uint g_add_on; // is 1 to add g_add's texel after the ReLU
	float g_leak;  // sets the ReLU's slope below 0; 0 gives a plain ReLU
	uint g_pad;
};

// cnn.c's CONV_BLOCK, CONV_OCB and CONV_GROUP must match these.
#define BLOCK 2
#define OCB 8
#define GROUP 8
#define IC_CHUNK 32

// A thread reads WIN x WIN input texels, starting from the one before the
// first texel of its block. Tap (ky, kx) of output texel (by, bx) is texel
// (TAP(by, ky), TAP(bx, kx)) of these.
#ifdef DOWN
#define WIN (2 * BLOCK + 1)
#define TAP(b, k) (2 * (b) + (k))
#else
#define WIN (BLOCK + 2)
#define TAP(b, k) ((b) + (k))
#endif

#ifdef HALF_VALUES
#define value_t half
#define value4_t half4
#else
#define value_t float
#define value4_t float4
#endif
#ifdef HALF_SUMS
#define sum_t half
#define sum2_t half2
#else
#define sum_t float
#define sum2_t float2
#endif

groupshared value4_t s_weight[IC_CHUNK * 9 * OCB / 4];

// Holds the texels that a thread reads: their offsets in a plane of src0
// (and of src1 with CAT), clamped inside the planes, and whether each texel,
// and all of them, are inside the tensors.
struct Reads {
	uint row0[WIN], col0[WIN]; // are offsets in src0
#ifdef CAT
	uint row1[WIN], col1[WIN]; // are offsets in src1
#endif
	bool inside[WIN][WIN];
	bool all_inside;
};

Reads find_reads(int x0, int y0) {
	Reads r;
	bool row_inside[WIN], col_inside[WIN];
	[unroll] for (int d = 0; d < WIN; ++d) {
#ifdef DOWN
		// Output texel y reads input rows 2y - 1 to 2y + 1.
		const int y = 2 * y0 - 1 + d, x = 2 * x0 - 1 + d;
		const int h = 2 * (int)g_h, w = 2 * (int)g_w;
#else
		const int y = y0 - 1 + d, x = x0 - 1 + d;
		const int h = (int)g_h, w = (int)g_w;
#endif
		row_inside[d] = y >= 0 && y < h;
		col_inside[d] = x >= 0 && x < w;
		const int yc = clamp(y, 0, h - 1), xc = clamp(x, 0, w - 1);
#if defined(UP)
		// Row y of the upsampled input is row y / 2 of the input.
		r.row0[d] = (uint)clamp(yc / 2 - g_src0_row0, 0, (int)g_src0_rows - 1) * (g_w / 2);
		r.col0[d] = (uint)xc / 2;
#else
		r.row0[d] = (uint)clamp(yc - g_src0_row0, 0, (int)g_src0_rows - 1) * (uint)w;
		r.col0[d] = (uint)xc;
#endif
#ifdef CAT
		r.row1[d] = (uint)clamp(yc - g_src1_row0, 0, (int)g_src1_rows - 1) * g_w;
		r.col1[d] = (uint)xc;
#endif
	}
	r.all_inside = true;
	[unroll] for (int dy = 0; dy < WIN; ++dy)
		[unroll] for (int dx = 0; dx < WIN; ++dx) {
			r.inside[dy][dx] = row_inside[dy] && col_inside[dx];
			r.all_inside = r.all_inside && r.inside[dy][dx];
		}
	return r;
}

// Reads the pairs of channels of plane `plane` of `buffer` that a thread
// needs into `pair`, at the row offsets `rows` and columns `cols` of
// find_reads, with zeros outside the tensor. Threads whose texels are all
// inside skip the test, which keeps the 16-bit shaders as fast as without
// the test.
#define READ_PAIRS(buffer, plane, rows, cols)                                                          \
	[branch] if (reads.all_inside) {                                                                   \
		[unroll] for (int dy = 0; dy < WIN; ++dy)                                                      \
			[unroll] for (int dx = 0; dx < WIN; ++dx)                                                  \
				pair[dy][dx] = buffer[plane + rows[dy] + cols[dx]];                                    \
	} else {                                                                                           \
		[unroll] for (int dy = 0; dy < WIN; ++dy)                                                      \
			[unroll] for (int dx = 0; dx < WIN; ++dx)                                                  \
				pair[dy][dx] = reads.inside[dy][dx] ? buffer[plane + rows[dy] + cols[dx]] : 0u;        \
	}

float2 activate(float2 v) {
	if (g_relu == 0u)
		return v;
	return g_leak != 0.0f ? max(v, 0.0f) + g_leak * min(v, 0.0f) : max(v, 0.0f);
}

[numthreads(GROUP, GROUP, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint tid : SV_GroupIndex) {
	const int x0 = (int)((group.x * GROUP + thread.x) * BLOCK);
	const int y0 = (int)(g_y0 + (group.y * GROUP + thread.y) * BLOCK);
	const uint oc0 = group.z * OCB;
	const bool outside = x0 >= (int)g_w || y0 >= (int)g_y1;
	const uint ic_count = g_c0 + g_c1;
	const uint oc_padded = (g_oc + OCB - 1) / OCB * OCB;
#if defined(DOWN)
	const uint plane0 = g_src0_rows * 2 * g_w;
#elif defined(UP)
	const uint plane0 = g_src0_rows * (g_w / 2);
#else
	const uint plane0 = g_src0_rows * g_w;
#endif
	// acc[p] holds output channels oc0 + 2p and oc0 + 2p + 1.
	sum2_t acc[OCB / 2][BLOCK][BLOCK];
	[unroll] for (uint p = 0; p < OCB / 2; ++p) {
		const sum2_t b = (sum2_t)float2(g_bias[oc0 + 2 * p], g_bias[oc0 + 2 * p + 1]);
		[unroll] for (uint by = 0; by < BLOCK; ++by)
			[unroll] for (uint bx = 0; bx < BLOCK; ++bx)
				acc[p][by][bx] = b;
	}
	// Metal drops the buffers that a shader doesn't use, which would move the
	// bindings of the others.
	if (g_never == 12345u)
		acc[0][0][0].x += (sum_t)((float)g_src1[0] + (float)g_add[0]);
	const Reads reads = find_reads(x0, y0);
	for (uint ic_base = 0; ic_base < ic_count; ic_base += IC_CHUNK) {
		for (uint i = tid; i < IC_CHUNK * 9 * OCB / 4; i += GROUP * GROUP) {
			const uint ic = ic_base + i / (9 * OCB / 4), r = i % (9 * OCB / 4);
			s_weight[i] = ic < ic_count ? (value4_t)g_weight[((ic * 9 + r / (OCB / 4)) * oc_padded + oc0) / 4 + r % (OCB / 4)]
										: (value4_t)0;
		}
		GroupMemoryBarrierWithGroupSync();
		const uint ic_end = min(ic_base + IC_CHUNK, ic_count);
		for (uint ic = ic_base; ic < ic_end && !outside; ic += 2) {
			uint pair[WIN][WIN];
#ifdef CAT
			if (ic >= g_c0) {
				const uint plane = (ic - g_c0) / 2 * g_src1_rows * g_w;
				READ_PAIRS(g_src1, plane, reads.row1, reads.col1)
			} else
#endif
			{
				const uint plane = ic / 2 * plane0;
				READ_PAIRS(g_src0, plane, reads.row0, reads.col0)
			}
			[unroll] for (uint c = 0; c < 2; ++c) {
				value_t v[WIN][WIN];
				[unroll] for (int dy = 0; dy < WIN; ++dy)
					[unroll] for (int dx = 0; dx < WIN; ++dx)
						v[dy][dx] = (value_t)f16tof32(pair[dy][dx] >> (16 * c));
				[unroll] for (uint ky = 0; ky < 3; ++ky)
					[unroll] for (uint kx = 0; kx < 3; ++kx) {
						const uint base = ((ic + c - ic_base) * 9 + ky * 3 + kx) * (OCB / 4);
						[unroll] for (uint q = 0; q < OCB / 4; ++q) {
							const value4_t w4 = s_weight[base + q];
							[unroll] for (uint by = 0; by < BLOCK; ++by)
								[unroll] for (uint bx = 0; bx < BLOCK; ++bx) {
									const sum2_t x2 = (sum2_t)v[TAP(by, ky)][TAP(bx, kx)];
									acc[2 * q][by][bx] = mad(x2, (sum2_t)w4.xy, acc[2 * q][by][bx]);
									acc[2 * q + 1][by][bx] = mad(x2, (sum2_t)w4.zw, acc[2 * q + 1][by][bx]);
								}
						}
					}
			}
		}
		GroupMemoryBarrierWithGroupSync();
	}
	if (outside)
		return;
#ifdef POOL
	const uint out_w = g_w / 2;
#else
	const uint out_w = g_w;
#endif
	const uint dst_plane = g_dst_rows * out_w, add_plane = g_add_rows * out_w;
	[unroll] for (uint o = 0; o < OCB; o += 2) {
		const uint oc = oc0 + o;
		if (oc >= g_oc)
			break;
#ifdef POOL
		// The ReLU keeps the order of values, so it can come after the max.
		const uint p = o / 2;
		float2 v = activate(max(max((float2)acc[p][0][0], (float2)acc[p][0][1]),
								max((float2)acc[p][1][0], (float2)acc[p][1][1])));
		const uint y = (uint)y0 / 2, x = (uint)x0 / 2;
		if (x < out_w) {
#else
		[unroll] for (uint by = 0; by < BLOCK; ++by)
			[unroll] for (uint bx = 0; bx < BLOCK; ++bx) {
				const uint y = (uint)y0 + by, x = (uint)x0 + bx;
				if (y >= g_y1 || x >= g_w)
					continue;
				float2 v = activate((float2)acc[o / 2][by][bx]);
#endif
				if (g_add_on != 0u) {
					const uint a = g_add[oc / 2 * add_plane + (uint)((int)y - g_add_row0) * out_w + x];
					v += float2(f16tof32(a), f16tof32(a >> 16));
				}
				g_dst[oc / 2 * dst_plane + (uint)((int)y - g_dst_row0) * out_w + x] =
					f32tof16(v.x) | (f32tof16(v.y) << 16);
			}
	}
}
