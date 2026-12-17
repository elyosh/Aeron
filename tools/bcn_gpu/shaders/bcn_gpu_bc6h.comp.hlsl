// Copyright (c) 2025, Nils Hasenbanck
// Copyright (c) 2016-2024, Intel Corporation
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
// documentation files (the "Software"), to deal in the Software without restriction, including without limitation
// the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
// permit persons to whom the Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all copies or substantial portions of
// the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
// THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
// TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

// Encodes blocks of RGB half floats in BC6H, with the same profile as
// bc6h_codec.cpp. A script translated this code to HLSL from bc6h.wgsl in
// block_compression 0.9.1, which is a port of Intel's ISPC Texture Compressor.

StructuredBuffer<uint> g_src : register(t0, space0); /* has 16 RGB half float pixels per block */
RWStructuredBuffer<uint> block_buffer : register(u0, space1);
cbuffer Params : register(b0, space2) {
    uint block_count;
    uint zero; /* is always 0 (see ZERO_FILL) */
};

/* The Metal compiler of macOS 27.0 has a bug: when a shader fills an array with
 * constant zeros and then overwrites them, it can still read the zeros. Taking
 * the zero from the uniform buffer avoids this. */
#define ZERO_FILL(array, count) for (uint zero_i = 0u; zero_i < count; zero_i++) { array[zero_i] = zero; }

struct Settings {
    uint slow_mode;
    uint fast_mode;
    uint refine_iterations_1p;
    uint refine_iterations_2p;
    uint fast_skip_threshold;
};

struct State {
    uint data[5];
    float best_err;
    float rgb_bounds[6];
    float max_span;
    uint max_span_idx;
    uint mode;
    uint epb;
    int qbounds[8];
};

static const uint get_pattern_pattern_table[128] = { 0x50505050u, 0x40404040u, 0x54545454u, 0x54505040u, 0x50404000u, 0x55545450u, 0x55545040u, 0x54504000u, 0x50400000u, 0x55555450u, 0x55544000u, 0x54400000u, 0x55555440u, 0x55550000u, 0x55555500u, 0x55000000u, 0x55150100u, 0x00004054u, 0x15010000u, 0x00405054u, 0x00004050u, 0x15050100u, 0x05010000u, 0x40505054u, 0x00404050u, 0x05010100u, 0x14141414u, 0x05141450u, 0x01155440u, 0x00555500u, 0x15014054u, 0x05414150u, 0x44444444u, 0x55005500u, 0x11441144u, 0x05055050u, 0x05500550u, 0x11114444u, 0x41144114u, 0x44111144u, 0x15055054u, 0x01055040u, 0x05041050u, 0x05455150u, 0x14414114u, 0x50050550u, 0x41411414u, 0x00141400u, 0x00041504u, 0x00105410u, 0x10541000u, 0x04150400u, 0x50410514u, 0x41051450u, 0x05415014u, 0x14054150u, 0x41050514u, 0x41505014u, 0x40011554u, 0x54150140u, 0x50505500u, 0x00555050u, 0x15151010u, 0x54540404u, 0xAA685050u, 0x6A5A5040u, 0x5A5A4200u, 0x5450A0A8u, 0xA5A50000u, 0xA0A05050u, 0x5555A0A0u, 0x5A5A5050u, 0xAA550000u, 0xAA555500u, 0xAAAA5500u, 0x90909090u, 0x94949494u, 0xA4A4A4A4u, 0xA9A59450u, 0x2A0A4250u, 0xA5945040u, 0x0A425054u, 0xA5A5A500u, 0x55A0A0A0u, 0xA8A85454u, 0x6A6A4040u, 0xA4A45000u, 0x1A1A0500u, 0x0050A4A4u, 0xAAA59090u, 0x14696914u, 0x69691400u, 0xA08585A0u, 0xAA821414u, 0x50A4A450u, 0x6A5A0200u, 0xA9A58000u, 0x5090A0A8u, 0xA8A09050u, 0x24242424u, 0x00AA5500u, 0x24924924u, 0x24499224u, 0x50A50A50u, 0x500AA550u, 0xAAAA4444u, 0x66660000u, 0xA5A0A5A0u, 0x50A050A0u, 0x69286928u, 0x44AAAA44u, 0x66666600u, 0xAA444444u, 0x54A854A8u, 0x95809580u, 0x96969600u, 0xA85454A8u, 0x80959580u, 0xAA141414u, 0x96960000u, 0xAAAA1414u, 0xA05050A0u, 0xA0A5A5A0u, 0x96000000u, 0x40804080u, 0xA9A8A9A8u, 0xAAAAAA44u, 0x2A4A5254u, };
static const uint get_pattern_mask_pattern_mask_table[128] = { 0xCCCC3333u, 0x88887777u, 0xEEEE1111u, 0xECC81337u, 0xC880377Fu, 0xFEEC0113u, 0xFEC80137u, 0xEC80137Fu, 0xC80037FFu, 0xFFEC0013u, 0xFE80017Fu, 0xE80017FFu, 0xFFE80017u, 0xFF0000FFu, 0xFFF0000Fu, 0xF0000FFFu, 0xF71008EFu, 0x008EFF71u, 0x71008EFFu, 0x08CEF731u, 0x008CFF73u, 0x73108CEFu, 0x3100CEFFu, 0x8CCE7331u, 0x088CF773u, 0x3110CEEFu, 0x66669999u, 0x366CC993u, 0x17E8E817u, 0x0FF0F00Fu, 0x718E8E71u, 0x399CC663u, 0xAAAA5555u, 0xF0F00F0Fu, 0x5A5AA5A5u, 0x33CCCC33u, 0x3C3CC3C3u, 0x55AAAA55u, 0x96966969u, 0xA55A5AA5u, 0x73CE8C31u, 0x13C8EC37u, 0x324CCDB3u, 0x3BDCC423u, 0x69969669u, 0xC33C3CC3u, 0x99666699u, 0x0660F99Fu, 0x0272FD8Du, 0x04E4FB1Bu, 0x4E40B1BFu, 0x2720D8DFu, 0xC93636C9u, 0x936C6C93u, 0x39C6C639u, 0x639C9C63u, 0x93366CC9u, 0x9CC66339u, 0x817E7E81u, 0xE71818E7u, 0xCCF0330Fu, 0x0FCCF033u, 0x774488BBu, 0xEE2211DDu, 0x08CC0133u, 0x8CC80037u, 0xCC80006Fu, 0xEC001331u, 0x330000FFu, 0x00CC3333u, 0xFF000033u, 0xCCCC0033u, 0x0F0000FFu, 0x0FF0000Fu, 0x00F0000Fu, 0x44443333u, 0x66661111u, 0x22221111u, 0x136C0013u, 0x008C8C63u, 0x36C80137u, 0x08CEC631u, 0x3330000Fu, 0xF0000333u, 0x00EE1111u, 0x88880077u, 0x22C0113Fu, 0x443088CFu, 0x0C22F311u, 0x03440033u, 0x69969009u, 0x9960009Fu, 0x03303443u, 0x00660699u, 0xC22C3113u, 0x8C0000EFu, 0x1300007Fu, 0xC4003331u, 0x004C1333u, 0x22229999u, 0x00F0F00Fu, 0x24929249u, 0x29429429u, 0xC30C30C3u, 0xC03C3C03u, 0x00AA0055u, 0xAA0000FFu, 0x30300303u, 0xC0C03333u, 0x90900909u, 0xA00A5005u, 0xAAA0000Fu, 0x0AAA0555u, 0xE0E01111u, 0x70700707u, 0x6660000Fu, 0x0EE01111u, 0x07707007u, 0x06660999u, 0x660000FFu, 0x00660099u, 0x0CC03333u, 0x03303003u, 0x60000FFFu, 0x80807777u, 0x10100101u, 0x000A0005u, 0x08CE8421u, };
static const uint get_skips_skip_table[128] = { 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0x20u, 0x80u, 0x20u, 0x20u, 0x80u, 0x80u, 0xf0u, 0x20u, 0x80u, 0x20u, 0x20u, 0x80u, 0x80u, 0x20u, 0x20u, 0xf0u, 0xf0u, 0x60u, 0x80u, 0x20u, 0x80u, 0xf0u, 0xf0u, 0x20u, 0x80u, 0x20u, 0x20u, 0x20u, 0xf0u, 0xf0u, 0x60u, 0x60u, 0x20u, 0x60u, 0x80u, 0xf0u, 0xf0u, 0x20u, 0x20u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0x20u, 0x20u, 0xf0u, 0x3fu, 0x38u, 0xf8u, 0xf3u, 0x8fu, 0x3fu, 0xf3u, 0xf8u, 0x8fu, 0x8fu, 0x6fu, 0x6fu, 0x6fu, 0x5fu, 0x3fu, 0x38u, 0x3fu, 0x38u, 0x8fu, 0xf3u, 0x3fu, 0x38u, 0x6fu, 0xa8u, 0x53u, 0x8fu, 0x86u, 0x6au, 0x8fu, 0x5fu, 0xfau, 0xf8u, 0x8fu, 0xf3u, 0x3fu, 0x5au, 0x6au, 0xa8u, 0x89u, 0xfau, 0xf6u, 0x3fu, 0xf8u, 0x5fu, 0xf3u, 0xf6u, 0xf6u, 0xf8u, 0x3fu, 0xf3u, 0x5fu, 0x5fu, 0x5fu, 0x8fu, 0x5fu, 0xafu, 0x5fu, 0xafu, 0x8fu, 0xdfu, 0xf3u, 0xcfu, 0x3fu, 0x38u, };
static const uint get_mode_prefix_mode_prefix_table[14] = { 0u, 1u, 2u, 6u, 10u, 14u, 18u, 22u, 26u, 30u, 3u, 7u, 11u, 15u };
static const float get_span_span_table[14] = { 0.9 * float(0xFFFF) /  64.0, 0.9 * float(0xFFFF) /   4.0, 0.8 * float(0xFFFF) / 256.0, -1.0, -1.0, 0.9 * float(0xFFFF) /  32.0, 0.9 * float(0xFFFF) /  16.0, -1.0, -1.0, float(0xFFFF), float(0xFFFF), 0.95 * float(0xFFFF) / 8.0, 0.95 * float(0xFFFF) / 32.0, 6.0, };
static const uint get_mode_bits_mode_bits_table[14] = { 10u, 7u, 11u, 0xFFFFFFFFu, 0xFFFFFFFFu, 9u, 8u, 0xFFFFFFFFu, 0xFFFFFFFFu, 6u, 10u, 11u, 12u, 16u, };

/* These are the settings of GetProfile_bc6h_basic in ispc_texcomp.cpp, in the
 * order of the fields of Settings. */
static const Settings settings = { 0u, 0u, 2u, 2u, 4u };

float sq(float x);
float rsqrt(float x);
int get_unquant_value(uint bits, int index);
uint get_pattern(int part_id);
uint get_pattern_mask(int part_id, uint j);
uint3 get_skips(int part_id);
uint get_mode_prefix(uint mode);
float get_span(uint mode);
uint get_mode_bits(uint mode);
void ep_quant_bc6h_8(inout State state, inout float ep[8], uint bits, uint pairs);
void compute_qbounds_core(inout State state, float3 rgb_span);
void compute_qbounds(inout State state, float span);
void compute_qbounds2(inout State state, float span, uint max_span_idx);
void partial_sort_list(inout int list[32], uint length, uint partial_count);
void put_bits(inout State state, inout uint pos, uint bits, uint v);
void data_shl_1bit_from(inout State state, uint from_bits);
void opt_endpoints(inout float ep[24], uint offset, inout float block[64], uint bits, uint2 qblock, uint mask, uint channels);
float get_pca_bound(float covar[10], uint channels);
void ssymv3(inout float4 a, inout float covar[10], inout float4 b);
void ssymv4(inout float4 a, inout float covar[10], inout float4 b);
void compute_axis(inout float4 axis, inout float covar[10], uint power_iterations, uint channels);
void compute_stats_masked(inout float stats[15], inout float block[64], uint mask, uint channels);
void covar_from_stats(inout float covar[10], float stats[15], uint channels);
void compute_covar_dc_masked(inout float covar[10], inout float4 dc, inout float block[64], uint mask, uint channels);
void block_pca_axis(inout float4 axis, inout float4 dc, inout float block[64], uint mask, uint channels);
float block_pca_bound_split(inout float block[64], uint mask, float full_stats[15], uint channels);
uint unpack_to_uf16(uint v, uint bits);
void ep_quant_bc6h(inout int qep[24], inout float ep[24], uint bits, uint pairs);
void ep_dequant_bc6h(inout float ep[24], inout int qep[24], uint bits, uint pairs);
void ep_quant_dequant_bc6h(inout State state, inout int qep[24], inout float ep[24], uint pairs);
float block_quant(inout uint2 qblock, inout float block[64], uint bits, inout float ep[24], uint pattern, uint channels);
void block_segment_core(inout float ep[24], uint offset, inout float block[64], uint mask, uint channels);
void block_segment(inout float ep[24], uint offset, inout float block[64], uint mask, uint channels);
void bc7_code_qblock(inout State state, inout uint qpos, uint2 qblock, uint bits, uint flips);
void bc7_code_adjust_skip_mode01237(inout State state, uint mode, int part_id);
void bc7_code_apply_swap_mode456(inout int qep[24], uint channels, inout uint2 qblock, uint bits);
uint bc7_code_apply_swap_mode01237(inout int qep[24], uint2 qblock, uint mode, int part_id);
void bc6h_code_2p(inout State state, inout int qep[24], uint2 qblock, int part_id, uint mode);
void bc6h_code_1p(inout State state, inout int qep[24], inout uint2 qblock, uint mode);
void bc6h_enc_2p(inout State state, inout float block[64]);
float bc6h_enc_2p_part_fast(inout State state, inout float block[64], inout int qep[24], inout uint2 qblock, int part_id);
void bc6h_enc_2p_list(inout State state, inout float block[64], inout int part_list[32], uint part_count);
void bc6h_enc_1p(inout State state, inout float block[64]);
void bc6h_test_mode(inout State state, inout float block[64], uint mode, bool enc, float margin);
uint bit_at(int v, uint pos);
uint reverse_bits(uint v, uint bits);
void bc6h_pack(inout uint4 packed, inout int qep[24], uint mode);
void bc6h_setup(inout State state, inout float block[64]);
void compress_bc6h_core(inout State state, inout float block[64]);

float sq(float x) {
    return x * x;
}

float rsqrt(float x) {
    return 1.0 / sqrt(x);
}

void load_block(inout float block[64], uint index) {
    for (uint k = 0u; k < 16u; k++) {
        for (uint channel = 0u; channel < 3u; channel++) {
            const uint at = k * 3u + channel;
            block[16u * channel + k] = float((g_src[index * 24u + at / 2u] >> (16u * (at & 1u))) & 0xFFFFu);
        }
        block[48u + k] = 0.0;
    }
}

void store_data(State state, uint index) {
    for (uint i = 0u; i < 4u; i++) {
        block_buffer[index * 4u + i] = state.data[i];
    }
}

static const int unquant_table3[16] = {0, 9, 18, 27, 37, 46, 55, 64, 0, 0, 0, 0, 0, 0, 0, 0};
static const int unquant_table4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

int get_unquant_value(uint bits, int index) {
    if (bits == 3u) { return unquant_table3[index]; }
    return unquant_table4[index];
}

uint get_pattern(int part_id) {
#define pattern_table get_pattern_pattern_table

    return pattern_table[part_id];
}
#undef pattern_table

uint get_pattern_mask(int part_id, uint j) {
#define pattern_mask_table get_pattern_mask_pattern_mask_table

    const uint mask_packed = pattern_mask_table[part_id];
    const uint mask0 = mask_packed & 0xFFFFu;
    const uint mask1 = mask_packed >> 16u;

    return ((j == 2) ? (~mask0 & ~mask1) : (((j == 0) ? (mask0) : (mask1))));
}
#undef pattern_mask_table

uint3 get_skips(int part_id) {
#define skip_table get_skips_skip_table

    const uint skip_packed = skip_table[part_id];

    return uint3(0u, skip_packed >> 4u, skip_packed & 15u);
}
#undef skip_table

uint get_mode_prefix(uint mode) {
#define mode_prefix_table get_mode_prefix_mode_prefix_table
    return mode_prefix_table[mode];
}
#undef mode_prefix_table

float get_span(uint mode) {
#define span_table get_span_span_table
    return span_table[mode];
}
#undef span_table

uint get_mode_bits(uint mode) {
#define mode_bits_table get_mode_bits_mode_bits_table
    return mode_bits_table[mode];
}
#undef mode_bits_table

void ep_quant_bc6h_8(inout State state, inout float ep[8], uint bits, uint pairs) {
    const uint levels = 1u << bits;

    for (uint i = 0u; i < 8u * pairs; i++) {
        const int v = int((ep[i] / (256.0 * 256.0 - 1.0) * float(levels - 1u) + 0.5));
        state.qbounds[i] = clamp(v, 0, int(levels - 1u));
    }
}

void compute_qbounds_core(inout State state, float3 rgb_span) {
    float bounds[8];
    ZERO_FILL(bounds, 8u)

    for (uint p = 0u; p < 3u; p++) {
        const float middle = (state.rgb_bounds[p] + state.rgb_bounds[3u + p]) / 2.0;
        bounds[p] = middle - rgb_span[p] / 2.0;
        bounds[4u + p] = middle + rgb_span[p] / 2.0;
    }

    ep_quant_bc6h_8(state, bounds, state.epb, 1);
}

void compute_qbounds(inout State state, float span) {
    compute_qbounds_core(state, float3(span, span, span));
}

void compute_qbounds2(inout State state, float span, uint max_span_idx) {
    float3 rgb_span = float3(span, span, span);
    if (max_span_idx < 3u) {
        rgb_span[max_span_idx] *= 2.0;
    }
    compute_qbounds_core(state, rgb_span);
}

void partial_sort_list(inout int list[32], uint length, uint partial_count) {
    for (uint k = 0u; k < partial_count; k++) {
        int best_idx = int(k);
        int best_value = list[k];

        for (uint i = k + 1u; i < length; i++) {
            if (best_value > list[i]) {
                best_value = list[i];
                best_idx = int(i);
            }
        }

        const int temp = list[k];
        list[k] = best_value;
        list[best_idx] = temp;
    }
}

void put_bits(inout State state, inout uint pos, uint bits, uint v) {
    state.data[pos / 32u] |= v << (pos % 32u);
    if (pos % 32u + bits > 32u) {
        state.data[pos / 32u + 1u] |= v >> (32u - pos % 32u);
    }
    pos += bits;
}

void data_shl_1bit_from(inout State state, uint from_bits) {
    if (from_bits < 96u) {
        const uint shifted = (state.data[2] >> 1u) | (state.data[3] << 31u);
        const uint mask = ((1u << (from_bits - 64u)) - 1u) >> 1u;
        state.data[2] = (mask & state.data[2]) | (~mask & shifted);
        state.data[3] = (state.data[3] >> 1u) | (state.data[4] << 31u);
        state.data[4] = state.data[4] >> 1u;
    } else if (from_bits < 128u) {
        const uint shifted = (state.data[3] >> 1u) | (state.data[4] << 31u);
        const uint mask = ((1u << (from_bits - 96u)) - 1u) >> 1u;
        state.data[3] = (mask & state.data[3]) | (~mask & shifted);
        state.data[4] = state.data[4] >> 1u;
    }
}

void opt_endpoints(inout float ep[24], uint offset, inout float block[64], uint bits, uint2 qblock, uint mask, uint channels) {
    const int levels = int(1u << bits);

    float4 Atb1 = (float4)0;
    float sum_q = 0.0;
    float sum_qq = 0.0;
    float sum[5];
    ZERO_FILL(sum, 5u)

    uint mask_shifted = mask << 1u;
    for (uint k1 = 0u; k1 < 2u; k1++) {
        uint qbits_shifted = qblock[k1];
        for (uint k2 = 0u; k2 < 8u; k2++) {
            const uint k = k1 * 8u + k2;
            const float q = float(qbits_shifted & 15u);
            qbits_shifted >>= 4u;

            mask_shifted >>= 1u;
            if ((mask_shifted & 1u) == 0u) {
                continue;
            }

            const float x = float(levels - 1) - q;
            const float y = q;

            sum_q += q;
            sum_qq += q * q;

            sum[4] += 1.0;
            for (uint p = 0u; p < channels; p++) {
                sum[p] += block[k + p * 16u];
                Atb1[p] += x * block[k + p * 16u];
            }
        }
    }

    float4 Atb2 = (float4)0;
    for (uint p = 0u; p < channels; p++) {
        Atb2[p] = float(levels - 1) * sum[p] - Atb1[p];
    }

    const float Cxx = sum[4] * sq(float(levels - 1)) - 2.0 * float(levels - 1) * sum_q + sum_qq;
    const float Cyy = sum_qq;
    const float Cxy = float(levels - 1) * sum_q - sum_qq;
    const float scale = float(levels - 1) / (Cxx * Cyy - Cxy * Cxy);

    for (uint p = 0u; p < channels; p++) {
        ep[offset + 0u + p] = (Atb1[p] * Cyy - Atb2[p] * Cxy) * scale;
        ep[offset + 4u + p] = (Atb2[p] * Cxx - Atb1[p] * Cxy) * scale;
    }

    if (abs(Cxx * Cyy - Cxy * Cxy) < 0.001) {

        for (uint p = 0u; p < channels; p++) {
            ep[offset + 0u + p] = sum[p] / sum[4];
            ep[offset + 4u + p] = ep[offset + 0u + p];
        }
    }
}

float get_pca_bound(float covar[10], uint channels) {
    const uint power_iterations = 4u;

    float covar_scaled[10];
    covar_scaled = covar;
    const float inv_var = 1.0 / (256.0 * 256.0);
    for (uint k = 0u; k < 10u; k++) {
        covar_scaled[k] *= inv_var;
    }

    const float eps = sq(0.001);
    covar_scaled[0] += eps;
    covar_scaled[4] += eps;
    covar_scaled[7] += eps;

    float4 axis = (float4)0;
    compute_axis(axis, covar_scaled, power_iterations, channels);

    float4 a_vec = (float4)0;
    if (channels == 3u) {
        ssymv3(a_vec, covar_scaled, axis);
    } else if (channels == 4u) {
        ssymv4(a_vec, covar_scaled, axis);
    }

    float sq_sum = 0.0;
    for (uint p = 0u; p < channels; p++) {
        sq_sum += sq(a_vec[p]);
    }
    const float lambda = sqrt(sq_sum);

    float bound = covar_scaled[0] + covar_scaled[4] + covar_scaled[7];
    if (channels == 4u) {
        bound += covar_scaled[9];
    }
    bound -= lambda;
    bound = max(bound, 0.0);

    return bound;
}

void ssymv3(inout float4 a, inout float covar[10], inout float4 b) {
    a[0] = covar[0] * b[0] + covar[1] * b[1] + covar[2] * b[2];
    a[1] = covar[1] * b[0] + covar[4] * b[1] + covar[5] * b[2];
    a[2] = covar[2] * b[0] + covar[5] * b[1] + covar[7] * b[2];
}

void ssymv4(inout float4 a, inout float covar[10], inout float4 b) {
    a[0] = covar[0] * b[0] + covar[1] * b[1] + covar[2] * b[2] + covar[3] * b[3];
    a[1] = covar[1] * b[0] + covar[4] * b[1] + covar[5] * b[2] + covar[6] * b[3];
    a[2] = covar[2] * b[0] + covar[5] * b[1] + covar[7] * b[2] + covar[8] * b[3];
    a[3] = covar[3] * b[0] + covar[6] * b[1] + covar[8] * b[2] + covar[9] * b[3];
}

void compute_axis(inout float4 axis, inout float covar[10], uint power_iterations, uint channels) {
    float4 a_vec = float4(1.0, 1.0, 1.0, 1.0);

    for (uint i = 0u; i < power_iterations; i++) {
        if (channels == 3u) {
            ssymv3(axis, covar, a_vec);
        } else if (channels == 4u) {
            ssymv4(axis, covar, a_vec);
        }

        for (uint p = 0u; p < channels; p++) {
            a_vec[p] = axis[p];
        }

        if (i % 2u == 1u) {
            float norm_sq = 0.0;
            for (uint p = 0u; p < channels; p++) {
                norm_sq += axis[p] * axis[p];
            }

            const float rnorm = rsqrt(norm_sq);
            for (uint p = 0u; p < channels; p++) {
                a_vec[p] *= rnorm;
            }
        }
    }

    for (uint p = 0u; p < channels; p++) {
        axis[p] = a_vec[p];
    }
}

void compute_stats_masked(inout float stats[15], inout float block[64], uint mask, uint channels) {
    uint mask_shifted = mask << 1u;
    for (uint k = 0u; k < 16u; k++) {
        mask_shifted = mask_shifted >> 1u;
        const float flag = float(mask_shifted & 1u);

        float4 rgba = (float4)0;
        for (uint p = 0u; p < channels; p++) {
            rgba[p] = block[k + p * 16u] * flag;
        }
        stats[14] += flag;

        stats[10] += rgba[0];
        stats[11] += rgba[1];
        stats[12] += rgba[2];

        stats[0] += rgba[0] * rgba[0];
        stats[1] += rgba[0] * rgba[1];
        stats[2] += rgba[0] * rgba[2];

        stats[4] += rgba[1] * rgba[1];
        stats[5] += rgba[1] * rgba[2];

        stats[7] += rgba[2] * rgba[2];

        if (channels == 4u) {
            stats[13] += rgba[3];
            stats[3] += rgba[0] * rgba[3];
            stats[6] += rgba[1] * rgba[3];
            stats[8] += rgba[2] * rgba[3];
            stats[9] += rgba[3] * rgba[3];
        }
    }
}

void covar_from_stats(inout float covar[10], float stats[15], uint channels) {
    covar[0] = stats[0] - stats[10] * stats[10] / stats[14];
    covar[1] = stats[1] - stats[10] * stats[11] / stats[14];
    covar[2] = stats[2] - stats[10] * stats[12] / stats[14];

    covar[4] = stats[4] - stats[11] * stats[11] / stats[14];
    covar[5] = stats[5] - stats[11] * stats[12] / stats[14];

    covar[7] = stats[7] - stats[12] * stats[12] / stats[14];

    if (channels == 4u) {
        covar[3] = stats[3] - stats[10] * stats[13] / stats[14];
        covar[6] = stats[6] - stats[11] * stats[13] / stats[14];
        covar[8] = stats[8] - stats[12] * stats[13] / stats[14];
        covar[9] = stats[9] - stats[13] * stats[13] / stats[14];
    }
}

void compute_covar_dc_masked(inout float covar[10], inout float4 dc, inout float block[64], uint mask, uint channels) {
    float stats[15];
    ZERO_FILL(stats, 15u)
    compute_stats_masked(stats, block, mask, channels);

    for (uint p = 0u; p < channels; p++) {
        dc[p] = stats[10u + p] / stats[14];
    }

    covar_from_stats(covar, stats, channels);
}

void block_pca_axis(inout float4 axis, inout float4 dc, inout float block[64], uint mask, uint channels) {
    const uint power_iterations = 8u;

    float covar[10];
    ZERO_FILL(covar, 10u)
    compute_covar_dc_masked(covar, dc, block, mask, channels);

    const float inv_var = 1.0 / (256.0 * 256.0);
    for (uint k = 0u; k < 10u; k++) {
        covar[k] *= inv_var;
    }

    const float eps = sq(0.001);
    covar[0] += eps;
    covar[4] += eps;
    covar[7] += eps;
    covar[9] += eps;

    compute_axis(axis, covar, power_iterations, channels);
}

float block_pca_bound_split(inout float block[64], uint mask, float full_stats[15], uint channels) {
    float stats[15];
    ZERO_FILL(stats, 15u)
    compute_stats_masked(stats, block, mask, channels);

    float covar1[10];
    ZERO_FILL(covar1, 10u)
    covar_from_stats(covar1, stats, channels);

    for (uint i = 0u; i < 15u; i++) {
        stats[i] = full_stats[i] - stats[i];
    }

    float covar2[10];
    ZERO_FILL(covar2, 10u)
    covar_from_stats(covar2, stats, channels);

    float bound = 0.0;
    bound += get_pca_bound(covar1, channels);
    bound += get_pca_bound(covar2, channels);

    return sqrt(bound) * 256.0;
}

uint unpack_to_uf16(uint v, uint bits) {
    if (bits >= 15u) {
        return v;
    }
    if (v == 0u) {
        return 0u;
    }
    if (v == (1u << bits) - 1u) {
        return 0xFFFFu;
    }

    return (v * 2u + 1u) << (15u - bits);
}

void ep_quant_bc6h(inout int qep[24], inout float ep[24], uint bits, uint pairs) {
    const uint levels = 1u << bits;

    for (uint i = 0u; i < 8u * pairs; i++) {
        const int v = int((ep[i] / (256.0 * 256.0 - 1.0) * float(levels - 1u) + 0.5));
        qep[i] = clamp(v, 0, int(levels - 1u));
    }
}

void ep_dequant_bc6h(inout float ep[24], inout int qep[24], uint bits, uint pairs) {
    for (uint i = 0u; i < 8u * pairs; i++) {
        ep[i] = float(unpack_to_uf16(uint(qep[i]), bits));
    }
}

void ep_quant_dequant_bc6h(inout State state, inout int qep[24], inout float ep[24], uint pairs) {
    const uint bits = state.epb;
    ep_quant_bc6h(qep, ep, bits, pairs);

    for (uint i = 0u; i < 2u * pairs; i++) {
        for (uint p = 0u; p < 3u; p++) {
            qep[i * 4u + p] = clamp(qep[i * 4u + p], state.qbounds[p], state.qbounds[4u + p]);
        }
    }

    ep_dequant_bc6h(ep, qep, bits, pairs);
}

float block_quant(inout uint2 qblock, inout float block[64], uint bits, inout float ep[24], uint pattern, uint channels) {
    float total_err = 0.0;
    const uint levels = 1u << bits;

    qblock[0] = 0u;
    qblock[1] = 0u;

    uint pattern_shifted = pattern;
    for (uint k = 0u; k < 16u; k++) {
        const uint j = pattern_shifted & 3u;
        pattern_shifted = pattern_shifted >> 2u;

        float proj = 0.0;
        float div = 0.0;
        for (uint p = 0u; p < channels; p++) {
            const float ep_a = ep[8u * j + 0u + p];
            const float ep_b = ep[8u * j + 4u + p];
            proj += (block[k + p * 16u] - ep_a) * (ep_b - ep_a);
            div += sq(ep_b - ep_a);
        }

        proj = proj / div;

        const int q1 = int(proj * float(levels) + 0.5);
        const int q1_clamped = clamp(q1, 1, int(levels) - 1);

        float err0 = 0.0;
        float err1 = 0.0;
        const int w0 = get_unquant_value(bits, q1_clamped - 1);
        const int w1 = get_unquant_value(bits, q1_clamped);

        for (uint p = 0u; p < channels; p++) {
            const float ep_a = ep[8u * j + 0u + p];
            const float ep_b = ep[8u * j + 4u + p];
            const float dec_v0 = float(int(((64.0 - float(w0)) * ep_a + float(w0) * ep_b + 32.0) / 64.0));
            const float dec_v1 = float(int(((64.0 - float(w1)) * ep_a + float(w1) * ep_b + 32.0) / 64.0));
            err0 += sq(dec_v0 - block[k + p * 16u]);
            err1 += sq(dec_v1 - block[k + p * 16u]);
        }

        float best_err = err1;
        int best_q = q1_clamped;
        if (err0 < err1) {
            best_err = err0;
            best_q = q1_clamped - 1;
        }

        qblock[k / 8u] |= uint(best_q) << (4u * (k % 8u));
        total_err += best_err;
    }

    return total_err;
}

void block_segment_core(inout float ep[24], uint offset, inout float block[64], uint mask, uint channels) {
    float4 axis = (float4)0;
    float4 dc = (float4)0;
    block_pca_axis(axis, dc, block, mask, channels);

    float2 ext = float2(3.40282347e38, -3.40282347e38);

    uint mask_shifted = mask << 1u;
    for (uint k = 0u; k < 16u; k++) {
        mask_shifted = mask_shifted >> 1u;
        if ((mask_shifted & 1u) == 0u) {
            continue;
        }

        float dot = 0.0;
        for (uint p = 0u; p < channels; p++) {
            dot += axis[p] * (block[16u * p + k] - dc[p]);
        }

        ext[0] = min(ext[0], dot);
        ext[1] = max(ext[1], dot);
    }

    if (ext[1] - ext[0] < 1.0) {
        ext[0] -= 0.5;
        ext[1] += 0.5;
    }

    for (uint i = 0u; i < 2u; i++) {
        for (uint p = 0u; p < channels; p++) {
            ep[offset + 4u * i + p] = ext[i] * axis[p] + dc[p];
        }
    }
}

void block_segment(inout float ep[24], uint offset, inout float block[64], uint mask, uint channels) {
    block_segment_core(ep, offset, block, mask, channels);

    for (uint i = 0u; i < 2u; i++) {
        for (uint p = 0u; p < channels; p++) {
            ep[offset + 4u * i + p] = clamp(ep[offset + 4u * i + p], 0.0, 255.0);
        }
    }
}

void bc7_code_qblock(inout State state, inout uint qpos, uint2 qblock, uint bits, uint flips) {
    const uint levels = 1u << bits;
    uint flips_shifted = flips;

    for (uint k1 = 0u; k1 < 2u; k1++) {
        uint qbits_shifted = qblock[k1];
        for (uint k2 = 0u; k2 < 8u; k2++) {
            uint q = qbits_shifted & 15u;
            if ((flips_shifted & 1u) > 0u) {
                q = (levels - 1u) - q;
            }

            if (k1 == 0u && k2 == 0u) {
                put_bits(state, qpos, bits - 1u, q);
            } else {
                put_bits(state, qpos, bits, q);
            }
            qbits_shifted >>= 4u;
            flips_shifted >>= 1u;
        }
    }
}

void bc7_code_adjust_skip_mode01237(inout State state, uint mode, int part_id) {
    const uint pairs = ((mode == 0u || mode == 2u) ? (3u) : (2u));
    const uint bits = ((mode == 0u || mode == 1u) ? (3u) : (2u));

    uint3 skips = get_skips(part_id);

    if (pairs > 2u && skips[1] < skips[2]) {
        const uint t = skips[1];
        skips[1] = skips[2];
        skips[2] = t;
    }

    for (uint j = 1u; j < pairs; j++) {
        const uint k = skips[j];
        data_shl_1bit_from(state, 128u + (pairs - 1u) - (15u - k) * bits);
    }
}

void bc7_code_apply_swap_mode456(inout int qep[24], uint channels, inout uint2 qblock, uint bits) {
    const uint levels = 1u << bits;

    if ((qblock[0] & 15u) >= levels / 2u) {
        for (uint p = 0u; p < channels; p++) {
            const int temp = qep[p];
            qep[p] = qep[channels + p];
            qep[channels + p] = temp;
        }

        for (uint k = 0u; k < 2u; k++) {
            qblock[k] = (0x11111111u * (levels - 1u)) - qblock[k];
        }
    }
}

uint bc7_code_apply_swap_mode01237(inout int qep[24], uint2 qblock, uint mode, int part_id) {
    const uint bits = ((mode == 0u || mode == 1u) ? (3u) : (2u));
    const uint pairs = ((mode == 0u || mode == 2u) ? (3u) : (2u));

    uint flips = 0u;
    const uint levels = 1u << bits;

    const uint3 skips = get_skips(part_id);

    for (uint j = 0u; j < pairs; j++) {
        const uint k0 = skips[j];

        const uint q = (qblock[k0 >> 3u] << (28u - (k0 & 7u) * 4u)) >> 28u;

        if (q >= levels / 2u) {
            for (uint p = 0u; p < 4u; p++) {
                const int temp = qep[8u * j + p];
                qep[8u * j + p] = qep[8u * j + 4u + p];
                qep[8u * j + 4u + p] = temp;
            }

            const uint pmask = get_pattern_mask(part_id, j);
            flips |= uint(pmask);
        }
    }

    return flips;
}

void bc6h_code_2p(inout State state, inout int qep[24], uint2 qblock, int part_id, uint mode) {
    const uint bits = 3u;

    const uint flips = bc7_code_apply_swap_mode01237(qep, qblock, 1u, part_id);

    for (uint k = 0u; k < 5u; k++) {
        state.data[k] = 0u;
    }
    uint pos = 0u;

    uint4 packed = (uint4)0;
    bc6h_pack(packed, qep, mode);

    put_bits(state, pos, 5u, packed[0]);

    put_bits(state, pos, 30u, packed[1]);
    put_bits(state, pos, 30u, packed[2]);
    put_bits(state, pos, 12u, packed[3]);

    put_bits(state, pos, 5u, uint(part_id));

    bc7_code_qblock(state, pos, qblock, bits, flips);
    bc7_code_adjust_skip_mode01237(state, 1u, part_id);
}

void bc6h_code_1p(inout State state, inout int qep[24], inout uint2 qblock, uint mode) {
    bc7_code_apply_swap_mode456(qep, 4u, qblock, 4u);

    for (uint k = 0u; k < 5u; k++) {
        state.data[k] = 0u;
    }
    uint pos = 0u;

    uint4 packed = (uint4)0;
    bc6h_pack(packed, qep, mode);

    put_bits(state, pos, 5u, packed[0]);

    put_bits(state, pos, 30u, packed[1]);
    put_bits(state, pos, 30u, packed[2]);

    bc7_code_qblock(state, pos, qblock, 4u, 0u);
}

void bc6h_enc_2p(inout State state, inout float block[64]) {
    float full_stats[15];
    ZERO_FILL(full_stats, 15u)
    compute_stats_masked(full_stats, block, 0xFFFFFFFFu, 3u);

    int part_list[32];
    ZERO_FILL(part_list, 32u)
    for (uint part = 0u; part < 32u; part++) {
        const uint mask = get_pattern_mask(int(part), 0u);
        const float bound12 = block_pca_bound_split(block, mask, full_stats, 3u);
        const int bound = int(bound12);
        part_list[part] = int(part) + bound * 64;
    }

    partial_sort_list(part_list, 32, settings.fast_skip_threshold);
    bc6h_enc_2p_list(state, block, part_list, settings.fast_skip_threshold);
}

float bc6h_enc_2p_part_fast(inout State state, inout float block[64], inout int qep[24], inout uint2 qblock, int part_id) {
    const uint pattern = get_pattern(part_id);
    const uint bits = 3u;
    const uint pairs = 2u;
    const uint channels = 3u;

    float ep[24];
    ZERO_FILL(ep, 24u)
    for (uint j = 0u; j < pairs; j++) {
        const uint mask = get_pattern_mask(part_id, j);
        block_segment_core(ep, j * 8u, block, mask, channels);
    }

    ep_quant_dequant_bc6h(state, qep, ep, 2u);

    return block_quant(qblock, block, bits, ep, pattern, channels);
}

void bc6h_enc_2p_list(inout State state, inout float block[64], inout int part_list[32], uint part_count) {
    if (part_count == 0u) {
        return;
    }

    const uint bits = 3u;
    const uint pairs = 2u;
    const uint channels = 3u;

    int best_qep[24];
    ZERO_FILL(best_qep, 24u)
    uint2 best_qblock = (uint2)0;
    int best_part_id = -1;
    float best_err = 3.40282347e38;

    for (uint part = 0u; part < part_count; part++) {
        const int part_id = part_list[part] & 31;

        int qep[24];
        ZERO_FILL(qep, 24u)
        uint2 qblock = (uint2)0;
        const float err = bc6h_enc_2p_part_fast(state, block, qep, qblock, part_id);

        if (err < best_err) {
            for (uint i = 0u; i < 8u * pairs; i++) {
                best_qep[i] = qep[i];
            }
            for (uint k = 0u; k < 2u; k++) {
                best_qblock[k] = qblock[k];
            }
            best_part_id = part_id;
            best_err = err;
        }
    }

    for (uint i = 0u; i < settings.refine_iterations_2p; i++) {
        float ep[24];
        ZERO_FILL(ep, 24u)
        for (uint j = 0u; j < pairs; j++) {
            const uint mask = get_pattern_mask(best_part_id, j);
            opt_endpoints(ep, j * 8u, block, bits, best_qblock, mask, channels);
        }

        int qep[24];
        ZERO_FILL(qep, 24u)
        uint2 qblock = (uint2)0;
        ep_quant_dequant_bc6h(state, qep, ep, 2u);

        const uint pattern = get_pattern(best_part_id);
        const float err = block_quant(qblock, block, bits, ep, pattern, channels);

        if (err < best_err) {
            for (uint i = 0u; i < 8u * pairs; i++) {
                best_qep[i] = qep[i];
            }
            for (uint k = 0u; k < 2u; k++) {
                best_qblock[k] = qblock[k];
            }
            best_err = err;
        }
    }

    if (best_err < state.best_err) {
        state.best_err = best_err;
        bc6h_code_2p(state, best_qep, best_qblock, best_part_id, state.mode);
    }
}

void bc6h_enc_1p(inout State state, inout float block[64]) {
    float ep[24];
    ZERO_FILL(ep, 24u)
    block_segment_core(ep, 0, block, 0xFFFFFFFFu, 3u);

    int qep[24];
    ZERO_FILL(qep, 24u)
    ep_quant_dequant_bc6h(state, qep, ep, 1u);

    uint2 qblock = (uint2)0;
    float err = block_quant(qblock, block, 4u, ep, 0u, 3u);

    const uint refine_iterations = settings.refine_iterations_1p;
    for (uint i = 0u; i < refine_iterations; i++) {
        opt_endpoints(ep, 0, block, 4, qblock, 0xFFFFFFFFu, 3u);
        ep_quant_dequant_bc6h(state, qep, ep, 1u);
        err = block_quant(qblock, block, 4u, ep, 0u, 3u);
    }

    if (err < state.best_err) {
        state.best_err = err;
        bc6h_code_1p(state, qep, qblock, state.mode);
    }
}

void bc6h_test_mode(inout State state, inout float block[64], uint mode, bool enc, float margin) {
    const uint mode_bits = get_mode_bits(mode);
    const float span = get_span(mode);
    const float max_span = state.max_span;
    const uint max_span_idx = state.max_span_idx;

    if (max_span * margin > span) {
        return;
    }

    if (mode >= 10u) {
        state.epb = mode_bits;
        state.mode = mode;
        compute_qbounds(state, span);
        if (enc) {
            bc6h_enc_1p(state, block);
        }
    } else if (mode <= 1u || mode == 5u || mode == 9u) {
        state.epb = mode_bits;
        state.mode = mode;
        compute_qbounds(state, span);
        if (enc) {
            bc6h_enc_2p(state, block);
        }
    } else {
        state.epb = mode_bits;
        state.mode = mode + max_span_idx;
        compute_qbounds2(state, span, max_span_idx);
        if (enc) {
            bc6h_enc_2p(state, block);
        }
    }
}

uint bit_at(int v, uint pos) {
    return uint((v >> pos) & 1);
}

uint reverse_bits(uint v, uint bits) {
    if (bits == 2u) {
        return (v >> 1u) + (v & 1u) * 2u;
    }

    if (bits == 6u) {
        const uint vv = (v & 0x5555u) * 2u + ((v >> 1u) & 0x5555u);
        return (vv >> 4u) + ((vv >> 2u) & 3u) * 4u + (vv & 3u) * 16u;
    }

    return 0u;
}

void bc6h_pack(inout uint4 packed, inout int qep[24], uint mode) {
    if (mode == 0u) {
        int pred_qep[16];
        ZERO_FILL(pred_qep, 16u)
        for (uint p = 0u; p < 3u; p++) {
            pred_qep[p] = qep[p];
            pred_qep[4u + p] = (qep[4u + p] - qep[p]) & 31;
            pred_qep[8u + p] = (qep[8u + p] - qep[p]) & 31;
            pred_qep[12u + p] = (qep[12u + p] - qep[p]) & 31;
        }

        uint pqep[10];
        ZERO_FILL(pqep, 10u)

        pqep[4] = uint(pred_qep[4]) + (uint(pred_qep[8 + 1] & 15) * 64u);
        pqep[5] = uint(pred_qep[5]) + (uint(pred_qep[12 + 1] & 15) * 64u);
        pqep[6] = uint(pred_qep[6]) + (uint(pred_qep[8 + 2] & 15) * 64u);

        pqep[4] += bit_at(pred_qep[12 + 1], 4u) << 5u;
        pqep[5] += bit_at(pred_qep[12 + 2], 0u) << 5u;
        pqep[6] += bit_at(pred_qep[12 + 2], 1u) << 5u;

        pqep[8] = uint(pred_qep[8]) + bit_at(pred_qep[12 + 2], 2u) * 32u;
        pqep[9] = uint(pred_qep[12]) + bit_at(pred_qep[12 + 2], 3u) * 32u;

        packed[0] = get_mode_prefix(0);
        packed[0] += bit_at(pred_qep[8 + 1], 4u) << 2u;
        packed[0] += bit_at(pred_qep[8 + 2], 4u) << 3u;
        packed[0] += bit_at(pred_qep[12 + 2], 4u) << 4u;

        packed[1] = (uint(pred_qep[2]) << 20u) + (uint(pred_qep[1]) << 10u) + uint(pred_qep[0]);
        packed[2] = (pqep[6] << 20u) + (pqep[5] << 10u) + pqep[4];
        packed[3] = (pqep[9] << 6u) + pqep[8];
    }
    else if (mode == 1u) {
        int pred_qep[16];
        ZERO_FILL(pred_qep, 16u)
        for (uint p = 0u; p < 3u; p++) {
            pred_qep[p] = qep[p];
            pred_qep[4u + p] = (qep[4u + p] - qep[p]) & 63;
            pred_qep[8u + p] = (qep[8u + p] - qep[p]) & 63;
            pred_qep[12u + p] = (qep[12u + p] - qep[p]) & 63;
        }

        uint pqep[8];
        ZERO_FILL(pqep, 8u)

        pqep[0] = uint(pred_qep[0]);
        pqep[0] += bit_at(pred_qep[12 + 2], 0u) << 7u;
        pqep[0] += bit_at(pred_qep[12 + 2], 1u) << 8u;
        pqep[0] += bit_at(pred_qep[8 + 2], 4u) << 9u;

        pqep[1] = uint(pred_qep[1]);
        pqep[1] += bit_at(pred_qep[8 + 2], 5u) << 7u;
        pqep[1] += bit_at(pred_qep[12 + 2], 2u) << 8u;
        pqep[1] += bit_at(pred_qep[8 + 1], 4u) << 9u;

        pqep[2] = uint(pred_qep[2]);
        pqep[2] += bit_at(pred_qep[12 + 2], 3u) << 7u;
        pqep[2] += bit_at(pred_qep[12 + 2], 5u) << 8u;
        pqep[2] += bit_at(pred_qep[12 + 2], 4u) << 9u;

        pqep[4] = uint(pred_qep[4]) + (uint(pred_qep[8 + 1] & 15) * 64u);
        pqep[5] = uint(pred_qep[5]) + (uint(pred_qep[12 + 1] & 15) * 64u);
        pqep[6] = uint(pred_qep[6]) + (uint(pred_qep[8 + 2] & 15) * 64u);

        packed[0] = get_mode_prefix(1);
        packed[0] += bit_at(pred_qep[8 + 1], 5u) << 2u;
        packed[0] += bit_at(pred_qep[12 + 1], 4u) << 3u;
        packed[0] += bit_at(pred_qep[12 + 1], 5u) << 4u;

        packed[1] = (pqep[2] << 20u) + (pqep[1] << 10u) + pqep[0];
        packed[2] = (pqep[6] << 20u) + (pqep[5] << 10u) + pqep[4];
        packed[3] = (uint(pred_qep[12]) << 6u) + uint(pred_qep[8]);
    }
    else if (mode == 2u || mode == 3u || mode == 4u) {
        int dqep[16];
        ZERO_FILL(dqep, 16u)
        for (uint p = 0u; p < 3u; p++) {
            const int mask = ((p == mode - 2u) ? (31) : (15));
            dqep[p] = qep[p];
            dqep[4u + p] = (qep[4u + p] - qep[p]) & mask;
            dqep[8u + p] = (qep[8u + p] - qep[p]) & mask;
            dqep[12u + p] = (qep[12u + p] - qep[p]) & mask;
        }

        uint pqep[10];
        ZERO_FILL(pqep, 10u)

        pqep[0] = uint(dqep[0] & 1023);
        pqep[1] = uint(dqep[1] & 1023);
        pqep[2] = uint(dqep[2] & 1023);

        pqep[4] = uint(dqep[4]) + (uint(dqep[8 + 1] & 15) * 64u);
        pqep[5] = uint(dqep[5]) + (uint(dqep[12 + 1] & 15) * 64u);
        pqep[6] = uint(dqep[6]) + (uint(dqep[8 + 2] & 15) * 64u);

        pqep[8] = uint(dqep[8]);
        pqep[9] = uint(dqep[12]);

        if (mode == 2u) {
            packed[0] = get_mode_prefix(2u);

            pqep[5] += bit_at(dqep[0 + 1], 10u) << 4u;
            pqep[6] += bit_at(dqep[0 + 2], 10u) << 4u;

            pqep[4] += bit_at(dqep[0 + 0], 10u) << 5u;
            pqep[5] += bit_at(dqep[12 + 2], 0u) << 5u;
            pqep[6] += bit_at(dqep[12 + 2], 1u) << 5u;
            pqep[8] += bit_at(dqep[12 + 2], 2u) << 5u;
            pqep[9] += bit_at(dqep[12 + 2], 3u) << 5u;
        } else if (mode == 3u) {
            packed[0] = get_mode_prefix(3u);

            pqep[4] += bit_at(dqep[0 + 0], 10u) << 4u;
            pqep[6] += bit_at(dqep[0 + 2], 10u) << 4u;
            pqep[8] += bit_at(dqep[12 + 2], 0u) << 4u;
            pqep[9] += bit_at(dqep[8 + 1], 4u) << 4u;

            pqep[4] += bit_at(dqep[12 + 1], 4u) << 5u;
            pqep[5] += bit_at(dqep[0 + 1], 10u) << 5u;
            pqep[6] += bit_at(dqep[12 + 2], 1u) << 5u;
            pqep[8] += bit_at(dqep[12 + 2], 2u) << 5u;
            pqep[9] += bit_at(dqep[12 + 2], 3u) << 5u;
        } else if (mode == 4u) {
            packed[0] = get_mode_prefix(4u);

            pqep[4] += bit_at(dqep[0 + 0], 10u) << 4u;
            pqep[5] += bit_at(dqep[0 + 1], 10u) << 4u;
            pqep[8] += bit_at(dqep[12 + 2], 1u) << 4u;
            pqep[9] += bit_at(dqep[12 + 2], 4u) << 4u;

            pqep[4] += bit_at(dqep[8 + 2], 4u) << 5u;
            pqep[5] += bit_at(dqep[12 + 2], 0u) << 5u;
            pqep[6] += bit_at(dqep[0 + 2], 10u) << 5u;
            pqep[8] += bit_at(dqep[12 + 2], 2u) << 5u;
            pqep[9] += bit_at(dqep[12 + 2], 3u) << 5u;
        }

        packed[1] = (pqep[2] << 20u) + (pqep[1] << 10u) + pqep[0];
        packed[2] = (pqep[6] << 20u) + (pqep[5] << 10u) + pqep[4];
        packed[3] = (pqep[9] << 6u) + pqep[8];
    }
    else if (mode == 5u) {
        int dqep[16];
        ZERO_FILL(dqep, 16u)
        for (uint p = 0u; p < 3u; p++) {
            dqep[p] = qep[p];
            dqep[4u + p] = (qep[4u + p] - qep[p]) & 31;
            dqep[8u + p] = (qep[8u + p] - qep[p]) & 31;
            dqep[12u + p] = (qep[12u + p] - qep[p]) & 31;
        }

        uint pqep[10];
        ZERO_FILL(pqep, 10u)

        pqep[0] = uint(dqep[0]);
        pqep[1] = uint(dqep[1]);
        pqep[2] = uint(dqep[2]);
        pqep[4] = uint(dqep[4]) + uint(dqep[8 + 1] & 15) * 64u;
        pqep[5] = uint(dqep[5]) + uint(dqep[12 + 1] & 15) * 64u;
        pqep[6] = uint(dqep[6]) + uint(dqep[8 + 2] & 15) * 64u;
        pqep[8] = uint(dqep[8]);
        pqep[9] = uint(dqep[12]);

        pqep[0] += bit_at(dqep[8 + 2], 4u) << 9u;
        pqep[1] += bit_at(dqep[8 + 1], 4u) << 9u;
        pqep[2] += bit_at(dqep[12 + 2], 4u) << 9u;

        pqep[4] += bit_at(dqep[12 + 1], 4u) << 5u;
        pqep[5] += bit_at(dqep[12 + 2], 0u) << 5u;
        pqep[6] += bit_at(dqep[12 + 2], 1u) << 5u;

        pqep[8] += bit_at(dqep[12 + 2], 2u) << 5u;
        pqep[9] += bit_at(dqep[12 + 2], 3u) << 5u;

        packed[0] = get_mode_prefix(5u);

        packed[1] = (pqep[2] << 20u) + (pqep[1] << 10u) + pqep[0];
        packed[2] = (pqep[6] << 20u) + (pqep[5] << 10u) + pqep[4];
        packed[3] = (pqep[9] << 6u) + pqep[8];
    }
    else if (mode == 6u || mode == 7u || mode == 8u) {
        int dqep[16];
        ZERO_FILL(dqep, 16u)
        for (uint p = 0u; p < 3u; p++) {
            const int mask = ((p == mode - 6u) ? (63) : (31));
            dqep[p] = qep[p];
            dqep[4u + p] = (qep[4u + p] - qep[p]) & mask;
            dqep[8u + p] = (qep[8u + p] - qep[p]) & mask;
            dqep[12u + p] = (qep[12u + p] - qep[p]) & mask;
        }

        uint pqep[10];
        ZERO_FILL(pqep, 10u)

        pqep[0] = uint(dqep[0]);
        pqep[0] += bit_at(dqep[8 + 2], 4u) << 9u;

        pqep[1] = uint(dqep[1]);
        pqep[1] += bit_at(dqep[8 + 1], 4u) << 9u;

        pqep[2] = uint(dqep[2]);
        pqep[2] += bit_at(dqep[12 + 2], 4u) << 9u;

        pqep[4] = uint(dqep[4]) + uint(dqep[8 + 1] & 15) * 64u;
        pqep[5] = uint(dqep[5]) + uint(dqep[12 + 1] & 15) * 64u;
        pqep[6] = uint(dqep[6]) + uint(dqep[8 + 2] & 15) * 64u;

        pqep[8] = uint(dqep[8]);
        pqep[9] = uint(dqep[12]);

        if (mode == 6u) {
            packed[0] = get_mode_prefix(6u);

            pqep[0] += bit_at(dqep[12 + 1], 4u) << 8u;
            pqep[1] += bit_at(dqep[12 + 2], 2u) << 8u;
            pqep[2] += bit_at(dqep[12 + 2], 3u) << 8u;
            pqep[5] += bit_at(dqep[12 + 2], 0u) << 5u;
            pqep[6] += bit_at(dqep[12 + 2], 1u) << 5u;
        }
        else if (mode == 7u) {
            packed[0] = get_mode_prefix(7u);

            pqep[0] += bit_at(dqep[12 + 2], 0u) << 8u;
            pqep[1] += bit_at(dqep[8 + 1], 5u) << 8u;
            pqep[2] += bit_at(dqep[12 + 1], 5u) << 8u;
            pqep[4] += bit_at(dqep[12 + 1], 4u) << 5u;
            pqep[6] += bit_at(dqep[12 + 2], 1u) << 5u;
            pqep[8] += bit_at(dqep[12 + 2], 2u) << 5u;
            pqep[9] += bit_at(dqep[12 + 2], 3u) << 5u;
        }
        else if (mode == 8u) {
            packed[0] = get_mode_prefix(8u);

            pqep[0] += bit_at(dqep[12 + 2], 1u) << 8u;
            pqep[1] += bit_at(dqep[8 + 2], 5u) << 8u;
            pqep[2] += bit_at(dqep[12 + 2], 5u) << 8u;
            pqep[4] += bit_at(dqep[12 + 1], 4u) << 5u;
            pqep[5] += bit_at(dqep[12 + 2], 0u) << 5u;
            pqep[8] += bit_at(dqep[12 + 2], 2u) << 5u;
            pqep[9] += bit_at(dqep[12 + 2], 3u) << 5u;
        }

        packed[1] = (pqep[2] << 20u) + (pqep[1] << 10u) + pqep[0];
        packed[2] = (pqep[6] << 20u) + (pqep[5] << 10u) + pqep[4];
        packed[3] = (pqep[9] << 6u) + pqep[8];
    }
    else if (mode == 9u) {
        uint pqep[10];
        ZERO_FILL(pqep, 10u)

        pqep[0] = uint(qep[0]);
        pqep[0] += bit_at(qep[12 + 1], 4u) << 6u;
        pqep[0] += bit_at(qep[12 + 2], 0u) << 7u;
        pqep[0] += bit_at(qep[12 + 2], 1u) << 8u;
        pqep[0] += bit_at(qep[8 + 2], 4u) << 9u;

        pqep[1] = uint(qep[1]);
        pqep[1] += bit_at(qep[8 + 1], 5u) << 6u;
        pqep[1] += bit_at(qep[8 + 2], 5u) << 7u;
        pqep[1] += bit_at(qep[12 + 2], 2u) << 8u;
        pqep[1] += bit_at(qep[8 + 1], 4u) << 9u;

        pqep[2] = uint(qep[2]);
        pqep[2] += bit_at(qep[12 + 1], 5u) << 6u;
        pqep[2] += bit_at(qep[12 + 2], 3u) << 7u;
        pqep[2] += bit_at(qep[12 + 2], 5u) << 8u;
        pqep[2] += bit_at(qep[12 + 2], 4u) << 9u;

        pqep[4] = uint(qep[4]) + uint(qep[8 + 1] & 15) * 64u;
        pqep[5] = uint(qep[5]) + uint(qep[12 + 1] & 15) * 64u;
        pqep[6] = uint(qep[6]) + uint(qep[8 + 2] & 15) * 64u;

        packed[0] = get_mode_prefix(9u);
        packed[1] = (pqep[2] << 20u) + (pqep[1] << 10u) + pqep[0];
        packed[2] = (pqep[6] << 20u) + (pqep[5] << 10u) + pqep[4];
        packed[3] = (uint(qep[12]) << 6u) + uint(qep[8]);
    }
    else if (mode == 10u) {
        packed[0] = get_mode_prefix(10u);
        packed[1] = (uint(qep[2]) << 20u) + (uint(qep[1]) << 10u) + uint(qep[0]);
        packed[2] = (uint(qep[6]) << 20u) + (uint(qep[5]) << 10u) + uint(qep[4]);
    }
    else if (mode == 11u) {
        int dqep[8];
        ZERO_FILL(dqep, 8u)
        for (uint p = 0u; p < 3u; p++) {
            dqep[p] = qep[p];
            dqep[4u + p] = (qep[4u + p] - qep[p]) & 511;
        }

        uint pqep[8];
        ZERO_FILL(pqep, 8u)

        pqep[0] = uint(dqep[0] & 1023);
        pqep[1] = uint(dqep[1] & 1023);
        pqep[2] = uint(dqep[2] & 1023);

        pqep[4] = uint(dqep[4]) + uint(dqep[0] >> 10) * 512u;
        pqep[5] = uint(dqep[5]) + uint(dqep[1] >> 10) * 512u;
        pqep[6] = uint(dqep[6]) + uint(dqep[2] >> 10) * 512u;

        packed[0] = get_mode_prefix(11u);
        packed[1] = (pqep[2] << 20u) + (pqep[1] << 10u) + pqep[0];
        packed[2] = (pqep[6] << 20u) + (pqep[5] << 10u) + pqep[4];
    }
    else if (mode == 12u) {
        int dqep[8];
        ZERO_FILL(dqep, 8u)
        for (uint p = 0u; p < 3u; p++) {
            dqep[p] = qep[p];
            dqep[4u + p] = (qep[4u + p] - qep[p]) & 255;
        }

        uint pqep[8];
        ZERO_FILL(pqep, 8u)

        pqep[0] = uint(dqep[0] & 1023);
        pqep[1] = uint(dqep[1] & 1023);
        pqep[2] = uint(dqep[2] & 1023);

        pqep[4] = uint(dqep[4]) + reverse_bits(uint(dqep[0] >> 10), 2u) * 256u;
        pqep[5] = uint(dqep[5]) + reverse_bits(uint(dqep[1] >> 10), 2u) * 256u;
        pqep[6] = uint(dqep[6]) + reverse_bits(uint(dqep[2] >> 10), 2u) * 256u;

        packed[0] = get_mode_prefix(12u);
        packed[1] = (pqep[2] << 20u) + (pqep[1] << 10u) + pqep[0];
        packed[2] = (pqep[6] << 20u) + (pqep[5] << 10u) + pqep[4];
    }
    else if (mode == 13u) {
        int dqep[8];
        ZERO_FILL(dqep, 8u)
        for (uint p = 0u; p < 3u; p++) {
            dqep[p] = qep[p];
            dqep[4u + p] = (qep[4u + p] - qep[p]) & 15;
        }

        uint pqep[8];
        ZERO_FILL(pqep, 8u)

        pqep[0] = uint(dqep[0] & 1023);
        pqep[1] = uint(dqep[1] & 1023);
        pqep[2] = uint(dqep[2] & 1023);

        pqep[4] = uint(dqep[4]) + reverse_bits(uint(dqep[0] >> 10), 6u) * 16u;
        pqep[5] = uint(dqep[5]) + reverse_bits(uint(dqep[1] >> 10), 6u) * 16u;
        pqep[6] = uint(dqep[6]) + reverse_bits(uint(dqep[2] >> 10), 6u) * 16u;

        packed[0] = get_mode_prefix(13u);
        packed[1] = (pqep[2] << 20u) + (pqep[1] << 10u) + pqep[0];
        packed[2] = (pqep[6] << 20u) + (pqep[5] << 10u) + pqep[4];
    }
}

void bc6h_setup(inout State state, inout float block[64]) {
    for (uint p = 0u; p < 3u; p++) {
        state.rgb_bounds[p] = float(0xFFFF);
        state.rgb_bounds[3u + p] = 0.0;
    }

    for (uint p = 0u; p < 3u; p++) {
        for (uint k = 0u; k < 16u; k++) {
            const float value = (block[p * 16u + k] / 31.0) * 64.0;
            block[p * 16u + k] = value;
            state.rgb_bounds[p] = min(state.rgb_bounds[p], value);
            state.rgb_bounds[3u + p] = max(state.rgb_bounds[3u + p], value);
        }
    }

    state.max_span = 0.0;
    state.max_span_idx = 0u;

    for (uint p = 0u; p < 3u; p++) {
        const float span = state.rgb_bounds[3u + p] - state.rgb_bounds[p];
        if (span > state.max_span) {
            state.max_span_idx = p;
            state.max_span = span;
        }
    }
}

void compress_bc6h_core(inout State state, inout float block[64]) {
    bc6h_setup(state, block);

    if (settings.slow_mode != 0u) {
        bc6h_test_mode(state, block, 0u, true, 0.0);
        bc6h_test_mode(state, block, 1u, true, 0.0);
        bc6h_test_mode(state, block, 2u, true, 0.0);
        bc6h_test_mode(state, block, 5u, true, 0.0);
        bc6h_test_mode(state, block, 6u, true, 0.0);
        bc6h_test_mode(state, block, 9u, true, 0.0);
        bc6h_test_mode(state, block, 10u, true, 0.0);
        bc6h_test_mode(state, block, 11u, true, 0.0);
        bc6h_test_mode(state, block, 12u, true, 0.0);
        bc6h_test_mode(state, block, 13u, true, 0.0);
    } else {
        if (settings.fast_skip_threshold > 0u) {
            bc6h_test_mode(state, block, 9u, false, 0.0);

            if (settings.fast_mode != 0u) {
                bc6h_test_mode(state, block, 1u, false, 1.0);
            }

            bc6h_test_mode(state, block, 6u, false, 1.0 / 1.2);
            bc6h_test_mode(state, block, 5u, false, 1.0 / 1.2);
            bc6h_test_mode(state, block, 0u, false, 1.0 / 1.2);
            bc6h_test_mode(state, block, 2u, false, 1.0);
            bc6h_enc_2p(state, block);

            if (settings.fast_mode == 0u) {
                bc6h_test_mode(state, block, 1u, true, 0.0);
            }
        }

        bc6h_test_mode(state, block, 10u, false, 0.0);
        bc6h_test_mode(state, block, 11u, false, 1.0);
        bc6h_test_mode(state, block, 12u, false, 1.0);
        bc6h_test_mode(state, block, 13u, false, 1.0);
        bc6h_enc_1p(state, block);
    }
}

[numthreads(64, 1, 1)]
void main(uint3 global_id : SV_DispatchThreadID) {
    const uint index = global_id.x;
    if (index >= block_count) {
        return;
    }

    float block[64];
    ZERO_FILL(block, 64u)

    load_block(block, index);

    State state = (State)0;
    state.best_err = 3.40282347e38;

    compress_bc6h_core(state, block);

    store_data(state, index);
}

