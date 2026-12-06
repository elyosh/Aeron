// A 3x3 convolution of the denoiser's U-Net (emissive_light_denoise.c): zero
// padding, bias, then ReLU.
//   POOL:   the output is max-pooled 2x2, so it is half size.
//   CONCAT: the input is src0 upsampled 2x (nearest), then src1.
//
// Tensors are float planes, one per channel. A plane holds `rows` rows of the
// tensor from row `row0`: all of it, or a band. Texels outside the tensor
// read as zero.
//
// Each thread computes 2 x 2 texels of 8 output channels. The weights of 32
// input channels at a time go to threadgroup memory.

StructuredBuffer<float> g_src0 : register(t0, space0);
StructuredBuffer<float> g_src1 : register(t1, space0);
StructuredBuffer<float4> g_weight : register(t2, space0); // [ic][3][3][oc], oc padded to a multiple of 8
StructuredBuffer<float> g_bias : register(t3, space0);    // padded to a multiple of 8
RWStructuredBuffer<float> g_dst : register(u0, space1);

cbuffer Params : register(b0, space2) {
	uint g_h, g_w;   // the convolution's size, before pooling
	uint g_c0, g_c1; // input channels: src0, then src1 (CONCAT)
	uint g_oc;       // output channels
	uint g_y0, g_y1; // the rows to compute, before pooling
	uint g_never;    // never 12345: see below
	int g_src0_row0;
	uint g_src0_rows;
	int g_src1_row0;
	uint g_src1_rows;
	int g_dst_row0; // after pooling
	uint g_dst_rows;
	uint2 g_pad;
};

#define BLOCK 2
#define OCB 8
#define IC_CHUNK 32

groupshared float4 s_weight[IC_CHUNK * 9 * OCB / 4];

// The texels that a thread reads: rows y0 - 1 to y0 + BLOCK and columns x0 - 1
// to x0 + BLOCK. Their offsets in a plane are found once, clamped inside
// the tensor, and the texels outside it are multiplied by 0.
struct Reads {
	uint row0[BLOCK + 2], col0[BLOCK + 2]; // in src0
#ifdef CONCAT
	uint row1[BLOCK + 2], col1[BLOCK + 2]; // in src1
#endif
	float inside[BLOCK + 2][BLOCK + 2];
};

Reads find_reads(int x0, int y0) {
	Reads r;
	float row_inside[BLOCK + 2], col_inside[BLOCK + 2];
	[unroll] for (int d = 0; d < BLOCK + 2; ++d) {
		const int y = y0 + d - 1, x = x0 + d - 1;
		row_inside[d] = y >= 0 && y < (int)g_h ? 1.0f : 0.0f;
		col_inside[d] = x >= 0 && x < (int)g_w ? 1.0f : 0.0f;
		const int yc = clamp(y, 0, (int)g_h - 1), xc = clamp(x, 0, (int)g_w - 1);
#ifdef CONCAT
		r.row0[d] = (uint)clamp(yc / 2 - g_src0_row0, 0, (int)g_src0_rows - 1) * (g_w / 2);
		r.col0[d] = (uint)xc / 2;
		r.row1[d] = (uint)clamp(yc - g_src1_row0, 0, (int)g_src1_rows - 1) * g_w;
		r.col1[d] = (uint)xc;
#else
		r.row0[d] = (uint)clamp(yc - g_src0_row0, 0, (int)g_src0_rows - 1) * g_w;
		r.col0[d] = (uint)xc;
#endif
	}
	[unroll] for (int dy = 0; dy < BLOCK + 2; ++dy)
		[unroll] for (int dx = 0; dx < BLOCK + 2; ++dx)
			r.inside[dy][dx] = row_inside[dy] * col_inside[dx];
	return r;
}

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint tid : SV_GroupIndex) {
	const int x0 = (int)((group.x * 8 + thread.x) * BLOCK);
	const int y0 = (int)(g_y0 + (group.y * 8 + thread.y) * BLOCK);
	const uint oc0 = group.z * OCB;
	const bool outside = x0 >= (int)g_w || y0 >= (int)g_y1;
	const uint ic_count = g_c0 + g_c1;
	const uint oc_padded = (g_oc + OCB - 1) / OCB * OCB;
	float acc[OCB][BLOCK][BLOCK];
	[unroll] for (uint o = 0; o < OCB; ++o) {
		const float b = g_bias[oc0 + o];
		[unroll] for (uint by = 0; by < BLOCK; ++by)
			[unroll] for (uint bx = 0; bx < BLOCK; ++bx)
				acc[o][by][bx] = b;
	}
	// Metal drops the buffers that a shader doesn't use, which would move the
	// bindings of the others.
	if (g_never == 12345u)
		acc[0][0][0] += g_src1[0];
	const Reads reads = find_reads(x0, y0);
	for (uint ic_base = 0; ic_base < ic_count; ic_base += IC_CHUNK) {
		for (uint i = tid; i < IC_CHUNK * 9 * OCB / 4; i += 64) {
			const uint ic = ic_base + i / (9 * OCB / 4), r = i % (9 * OCB / 4);
			s_weight[i] = ic < ic_count ? g_weight[((ic * 9 + r / (OCB / 4)) * oc_padded + oc0) / 4 + r % (OCB / 4)]
										: float4(0.0f, 0.0f, 0.0f, 0.0f);
		}
		GroupMemoryBarrierWithGroupSync();
		const uint ic_end = min(ic_base + IC_CHUNK, ic_count);
		for (uint ic = ic_base; ic < ic_end && !outside; ++ic) {
			float v[BLOCK + 2][BLOCK + 2];
#ifdef CONCAT
			if (ic < g_c0) {
				const uint plane = ic * g_src0_rows * (g_w / 2);
				[unroll] for (int dy = 0; dy < BLOCK + 2; ++dy)
					[unroll] for (int dx = 0; dx < BLOCK + 2; ++dx)
						v[dy][dx] = g_src0[plane + reads.row0[dy] + reads.col0[dx]] * reads.inside[dy][dx];
			} else {
				const uint plane = (ic - g_c0) * g_src1_rows * g_w;
				[unroll] for (int dy = 0; dy < BLOCK + 2; ++dy)
					[unroll] for (int dx = 0; dx < BLOCK + 2; ++dx)
						v[dy][dx] = g_src1[plane + reads.row1[dy] + reads.col1[dx]] * reads.inside[dy][dx];
			}
#else
			const uint plane = ic * g_src0_rows * g_w;
			[unroll] for (int dy = 0; dy < BLOCK + 2; ++dy)
				[unroll] for (int dx = 0; dx < BLOCK + 2; ++dx)
					v[dy][dx] = g_src0[plane + reads.row0[dy] + reads.col0[dx]] * reads.inside[dy][dx];
#endif
			[unroll] for (uint ky = 0; ky < 3; ++ky)
				[unroll] for (uint kx = 0; kx < 3; ++kx) {
					const uint base = ((ic - ic_base) * 9 + ky * 3 + kx) * (OCB / 4);
					[unroll] for (uint q = 0; q < OCB / 4; ++q) {
						const float4 w4 = s_weight[base + q];
						[unroll] for (uint j = 0; j < 4; ++j)
							[unroll] for (uint by = 0; by < BLOCK; ++by)
								[unroll] for (uint bx = 0; bx < BLOCK; ++bx)
									acc[q * 4 + j][by][bx] = mad(v[by + ky][bx + kx], w4[j], acc[q * 4 + j][by][bx]);
					}
				}
		}
		GroupMemoryBarrierWithGroupSync();
	}
	if (outside)
		return;
	[unroll] for (uint o = 0; o < OCB; ++o) {
		const uint oc = oc0 + o;
		if (oc >= g_oc)
			break;
#ifdef POOL
		const float m = max(max(acc[o][0][0], acc[o][0][1]), max(acc[o][1][0], acc[o][1][1]));
		const uint wp = g_w / 2;
		const uint py = (uint)y0 / 2, px = (uint)x0 / 2;
		if (px < wp)
			g_dst[(oc * g_dst_rows + (uint)((int)py - g_dst_row0)) * wp + px] = max(m, 0.0f);
#else
		[unroll] for (uint by = 0; by < BLOCK; ++by)
			[unroll] for (uint bx = 0; bx < BLOCK; ++bx) {
				const uint y = (uint)y0 + by, x = (uint)x0 + bx;
				if (y < g_y1 && x < g_w)
					g_dst[(oc * g_dst_rows + (uint)((int)y - g_dst_row0)) * g_w + x] = max(acc[o][by][bx], 0.0f);
			}
#endif
	}
}
