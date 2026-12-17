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

// Encodes a block in BC7. A script translated this code to HLSL from bc7.wgsl in
// block_compression 0.9.1, which is a port of Intel's ISPC Texture Compressor.
//
// bcn_gpu_bc7.comp.hlsl includes it once for each encoder profile, in a
// namespace that defines `settings`. The constant settings let the shader
// compiler remove the code that a profile doesn't use.

static const uint get_pattern_pattern_table[128] = { 0x50505050u, 0x40404040u, 0x54545454u, 0x54505040u, 0x50404000u, 0x55545450u, 0x55545040u, 0x54504000u, 0x50400000u, 0x55555450u, 0x55544000u, 0x54400000u, 0x55555440u, 0x55550000u, 0x55555500u, 0x55000000u, 0x55150100u, 0x00004054u, 0x15010000u, 0x00405054u, 0x00004050u, 0x15050100u, 0x05010000u, 0x40505054u, 0x00404050u, 0x05010100u, 0x14141414u, 0x05141450u, 0x01155440u, 0x00555500u, 0x15014054u, 0x05414150u, 0x44444444u, 0x55005500u, 0x11441144u, 0x05055050u, 0x05500550u, 0x11114444u, 0x41144114u, 0x44111144u, 0x15055054u, 0x01055040u, 0x05041050u, 0x05455150u, 0x14414114u, 0x50050550u, 0x41411414u, 0x00141400u, 0x00041504u, 0x00105410u, 0x10541000u, 0x04150400u, 0x50410514u, 0x41051450u, 0x05415014u, 0x14054150u, 0x41050514u, 0x41505014u, 0x40011554u, 0x54150140u, 0x50505500u, 0x00555050u, 0x15151010u, 0x54540404u, 0xAA685050u, 0x6A5A5040u, 0x5A5A4200u, 0x5450A0A8u, 0xA5A50000u, 0xA0A05050u, 0x5555A0A0u, 0x5A5A5050u, 0xAA550000u, 0xAA555500u, 0xAAAA5500u, 0x90909090u, 0x94949494u, 0xA4A4A4A4u, 0xA9A59450u, 0x2A0A4250u, 0xA5945040u, 0x0A425054u, 0xA5A5A500u, 0x55A0A0A0u, 0xA8A85454u, 0x6A6A4040u, 0xA4A45000u, 0x1A1A0500u, 0x0050A4A4u, 0xAAA59090u, 0x14696914u, 0x69691400u, 0xA08585A0u, 0xAA821414u, 0x50A4A450u, 0x6A5A0200u, 0xA9A58000u, 0x5090A0A8u, 0xA8A09050u, 0x24242424u, 0x00AA5500u, 0x24924924u, 0x24499224u, 0x50A50A50u, 0x500AA550u, 0xAAAA4444u, 0x66660000u, 0xA5A0A5A0u, 0x50A050A0u, 0x69286928u, 0x44AAAA44u, 0x66666600u, 0xAA444444u, 0x54A854A8u, 0x95809580u, 0x96969600u, 0xA85454A8u, 0x80959580u, 0xAA141414u, 0x96960000u, 0xAAAA1414u, 0xA05050A0u, 0xA0A5A5A0u, 0x96000000u, 0x40804080u, 0xA9A8A9A8u, 0xAAAAAA44u, 0x2A4A5254u, };
static const uint get_pattern_mask_pattern_mask_table[128] = { 0xCCCC3333u, 0x88887777u, 0xEEEE1111u, 0xECC81337u, 0xC880377Fu, 0xFEEC0113u, 0xFEC80137u, 0xEC80137Fu, 0xC80037FFu, 0xFFEC0013u, 0xFE80017Fu, 0xE80017FFu, 0xFFE80017u, 0xFF0000FFu, 0xFFF0000Fu, 0xF0000FFFu, 0xF71008EFu, 0x008EFF71u, 0x71008EFFu, 0x08CEF731u, 0x008CFF73u, 0x73108CEFu, 0x3100CEFFu, 0x8CCE7331u, 0x088CF773u, 0x3110CEEFu, 0x66669999u, 0x366CC993u, 0x17E8E817u, 0x0FF0F00Fu, 0x718E8E71u, 0x399CC663u, 0xAAAA5555u, 0xF0F00F0Fu, 0x5A5AA5A5u, 0x33CCCC33u, 0x3C3CC3C3u, 0x55AAAA55u, 0x96966969u, 0xA55A5AA5u, 0x73CE8C31u, 0x13C8EC37u, 0x324CCDB3u, 0x3BDCC423u, 0x69969669u, 0xC33C3CC3u, 0x99666699u, 0x0660F99Fu, 0x0272FD8Du, 0x04E4FB1Bu, 0x4E40B1BFu, 0x2720D8DFu, 0xC93636C9u, 0x936C6C93u, 0x39C6C639u, 0x639C9C63u, 0x93366CC9u, 0x9CC66339u, 0x817E7E81u, 0xE71818E7u, 0xCCF0330Fu, 0x0FCCF033u, 0x774488BBu, 0xEE2211DDu, 0x08CC0133u, 0x8CC80037u, 0xCC80006Fu, 0xEC001331u, 0x330000FFu, 0x00CC3333u, 0xFF000033u, 0xCCCC0033u, 0x0F0000FFu, 0x0FF0000Fu, 0x00F0000Fu, 0x44443333u, 0x66661111u, 0x22221111u, 0x136C0013u, 0x008C8C63u, 0x36C80137u, 0x08CEC631u, 0x3330000Fu, 0xF0000333u, 0x00EE1111u, 0x88880077u, 0x22C0113Fu, 0x443088CFu, 0x0C22F311u, 0x03440033u, 0x69969009u, 0x9960009Fu, 0x03303443u, 0x00660699u, 0xC22C3113u, 0x8C0000EFu, 0x1300007Fu, 0xC4003331u, 0x004C1333u, 0x22229999u, 0x00F0F00Fu, 0x24929249u, 0x29429429u, 0xC30C30C3u, 0xC03C3C03u, 0x00AA0055u, 0xAA0000FFu, 0x30300303u, 0xC0C03333u, 0x90900909u, 0xA00A5005u, 0xAAA0000Fu, 0x0AAA0555u, 0xE0E01111u, 0x70700707u, 0x6660000Fu, 0x0EE01111u, 0x07707007u, 0x06660999u, 0x660000FFu, 0x00660099u, 0x0CC03333u, 0x03303003u, 0x60000FFFu, 0x80807777u, 0x10100101u, 0x000A0005u, 0x08CE8421u, };
static const uint get_skips_skip_table[128] = { 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0x20u, 0x80u, 0x20u, 0x20u, 0x80u, 0x80u, 0xf0u, 0x20u, 0x80u, 0x20u, 0x20u, 0x80u, 0x80u, 0x20u, 0x20u, 0xf0u, 0xf0u, 0x60u, 0x80u, 0x20u, 0x80u, 0xf0u, 0xf0u, 0x20u, 0x80u, 0x20u, 0x20u, 0x20u, 0xf0u, 0xf0u, 0x60u, 0x60u, 0x20u, 0x60u, 0x80u, 0xf0u, 0xf0u, 0x20u, 0x20u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0xf0u, 0x20u, 0x20u, 0xf0u, 0x3fu, 0x38u, 0xf8u, 0xf3u, 0x8fu, 0x3fu, 0xf3u, 0xf8u, 0x8fu, 0x8fu, 0x6fu, 0x6fu, 0x6fu, 0x5fu, 0x3fu, 0x38u, 0x3fu, 0x38u, 0x8fu, 0xf3u, 0x3fu, 0x38u, 0x6fu, 0xa8u, 0x53u, 0x8fu, 0x86u, 0x6au, 0x8fu, 0x5fu, 0xfau, 0xf8u, 0x8fu, 0xf3u, 0x3fu, 0x5au, 0x6au, 0xa8u, 0x89u, 0xfau, 0xf6u, 0x3fu, 0xf8u, 0x5fu, 0xf3u, 0xf6u, 0xf6u, 0xf8u, 0x3fu, 0xf3u, 0x5fu, 0x5fu, 0x5fu, 0x8fu, 0x5fu, 0xafu, 0x5fu, 0xafu, 0x8fu, 0xdfu, 0xf3u, 0xcfu, 0x3fu, 0x38u, };
static const uint ep_quant_pairs_table[8] = {3u, 2u, 3u, 2u, 1u, 1u, 1u, 2u};
static const uint ep_dequant_pairs_table[8] = {3u, 2u, 3u, 2u, 1u, 1u, 1u, 2u};

float sq(float x);
float rsqrt(float x);
int get_unquant_value(uint bits, int index);
uint get_pattern(int part_id);
uint get_pattern_mask(int part_id, uint j);
uint3 get_skips(int part_id);
float get_pca_bound(float covar[10], uint channels);
void ssymv3(inout float4 a, inout float covar[10], inout float4 b);
void ssymv4(inout float4 a, inout float covar[10], inout float4 b);
void compute_axis(inout float4 axis, inout float covar[10], uint power_iterations, uint channels);
void compute_stats_masked(inout float stats[15], inout float block[64], uint mask, uint channels);
void covar_from_stats(inout float covar[10], float stats[15], uint channels);
void compute_covar_dc_masked(inout float covar[10], inout float4 dc, inout float block[64], uint mask, uint channels);
void block_pca_axis(inout float4 axis, inout float4 dc, inout float block[64], uint mask, uint channels);
float block_pca_bound_split(inout float block[64], uint mask, float full_stats[15], uint channels);
int unpack_to_byte(int v, uint bits);
void ep_quant0367(inout int qep[24], inout float ep[24], uint offset, uint mode, uint channels);
void ep_quant1(inout int qep[24], inout float ep[24], uint offset);
void ep_quant245(inout int qep[24], inout float ep[24], uint offset, uint mode);
void ep_quant(inout int qep[24], inout float ep[24], uint mode, uint channels);
void ep_dequant(inout float ep[24], inout int qep[24], uint mode);
void ep_quant_dequant(inout int qep[24], inout float ep[24], uint mode, uint channels);
float block_quant(inout uint2 qblock, inout float block[64], uint bits, inout float ep[24], uint pattern, uint channels);
void block_segment_core(inout float ep[24], uint offset, inout float block[64], uint mask, uint channels);
void block_segment(inout float ep[24], uint offset, inout float block[64], uint mask, uint channels);
float opt_channel(inout uint2 qblock, inout int2 qep, inout float channel_block[16], uint bits, uint epbits);
void channel_quant_dequant(inout int2 qep, inout float2 ep, uint epbits);
float channel_opt_quant(inout uint2 qblock, inout float channel_block[16], uint bits, inout float2 ep);
void channel_opt_endpoints(inout float2 ep, inout float channel_block[16], uint bits, uint2 qblock);
void partial_sort_list(inout int list[64], int length, int partial_count);
void put_bits(inout State state, inout uint pos, uint bits, uint v);
void data_shl_1bit_from(inout State state, uint from_bits);
void opt_endpoints(inout float ep[24], uint offset, inout float block[64], uint bits, uint2 qblock, uint mask, uint channels);
void bc7_code_qblock(inout State state, inout uint qpos, uint2 qblock, uint bits, uint flips);
void bc7_code_adjust_skip_mode01237(inout State state, uint mode, int part_id);
void bc7_code_apply_swap_mode456(inout int qep[24], uint channels, inout uint2 qblock, uint bits);
uint bc7_code_apply_swap_mode01237(inout int qep[24], uint2 qblock, uint mode, int part_id);
void bc7_code_mode01237(inout State state, inout int qep[24], uint2 qblock, int part_id, uint mode);
void bc7_code_mode45(inout State state, inout Mode45Parameters params, uint mode);
void bc7_code_mode6(inout State state, inout int qep[24], inout uint2 qblock);
float bc7_enc_mode01237_part_fast(inout int qep[24], inout uint2 qblock, inout float block[64], int part_id, uint mode);
void bc7_enc_mode01237(inout State state, inout float block[64], uint mode, int part_list[64], uint part_count);
void bc7_enc_mode02(inout State state, inout float block[64]);
void bc7_enc_mode13(inout State state, inout float block[64]);
void bc7_enc_mode45_candidate(inout Mode45Parameters best_candidate, inout float best_err, inout float block[64], uint mode, uint rotation, uint swap);
void bc7_enc_mode45(inout State state, inout float block[64]);
void bc7_enc_mode6(inout State state, inout float block[64]);
void bc7_enc_mode7(inout State state, inout float block[64]);
void compress_block_bc7_core(inout State state, inout float block[64]);
float compute_opaque_err(inout float block[64]);

float sq(float x) {
    return x * x;
}

float rsqrt(float x) {
    return 1.0 / sqrt(x);
}

static const int unquant_table2[16] = {0, 21, 43, 64, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const int unquant_table3[16] = {0, 9, 18, 27, 37, 46, 55, 64, 0, 0, 0, 0, 0, 0, 0, 0};
static const int unquant_table4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

int get_unquant_value(uint bits, int index) {
    if (bits == 2u) {
        return unquant_table2[index];
    }
    if (bits == 3u) {
        return unquant_table3[index];
    }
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

float get_pca_bound(float covar[10], uint channels) {
    float covar_scaled[10];
    float4 axis;
    float4 a_vec;
    const uint power_iterations = 4u;

    covar_scaled = covar;
    const float inv_var = 1.0 / (256.0 * 256.0);
    for (uint k = 0u; k < 10u; k++) {
        covar_scaled[k] *= inv_var;
    }

    const float eps = sq(0.001);
    covar_scaled[0] += eps;
    covar_scaled[4] += eps;
    covar_scaled[7] += eps;

    axis = (float4)0;
    compute_axis(axis, covar_scaled, power_iterations, channels);

    a_vec = (float4)0;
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
    float4 a_vec;
    a_vec = float4(1.0, 1.0, 1.0, 1.0);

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
    float4 rgba;
    uint mask_shifted = mask << 1u;
    for (uint k = 0u; k < 16u; k++) {
        mask_shifted = mask_shifted >> 1u;
        const float flag = float(mask_shifted & 1u);

        rgba = (float4)0;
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
    float covar[10];
    const uint power_iterations = 8u;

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
    float covar1[10];
    float covar2[10];
    ZERO_FILL(stats, 15u)
    compute_stats_masked(stats, block, mask, channels);

    covar_from_stats(covar1, stats, channels);

    for (uint i = 0u; i < 15u; i++) {
        stats[i] = full_stats[i] - stats[i];
    }

    covar_from_stats(covar2, stats, channels);

    float bound = 0.0;
    bound += get_pca_bound(covar1, channels);
    bound += get_pca_bound(covar2, channels);

    return sqrt(bound) * 256.0;
}

int unpack_to_byte(int v, uint bits) {
    const int vv = v << (8u - bits);
    return vv + (vv >> bits);
}

void ep_quant0367(inout int qep[24], inout float ep[24], uint offset, uint mode, uint channels) {
    int qep_b[8];
    float ep_b[8];
    const uint bits = ((mode == 0u) ? (4u) : (((mode == 7u) ? (5u) : (7u))));
    const int levels = int(1u << bits);
    const int levels2 = levels * 2 - 1;

    for (uint i = 0u; i < 2u; i++) {

        for (uint b = 0u; b < 2u; b++) {
            for (uint p = 0u; p < 4u; p++) {
                const int v = int((ep[offset + i * 4 + p] / 255.0 * float(levels2) - float(b)) / 2.0 + 0.5) * 2 + int(b);
                qep_b[b * 4 + p] = clamp(v, int(b), levels2 - 1 + int(b));
            }
        }

        for (uint j = 0u; j < 8u; j++) {
            ep_b[j] = float(qep_b[j]);
        }

        if (mode == 0u) {
            for (uint j = 0u; j < 8u; j++) {
                ep_b[j] = float(unpack_to_byte(qep_b[j], 5u));
            }
        }

        float err0 = 0.0;
        float err1 = 0.0;
        for (uint p = 0u; p < channels; p++) {
            err0 += sq(ep[offset + i * 4u + p] - ep_b[0u + p]);
            err1 += sq(ep[offset + i * 4u + p] - ep_b[4u + p]);
        }

        for (uint p = 0u; p < 4u; p++) {
            qep[offset + i * 4u + p] = ((err0 < err1) ? (qep_b[0u + p]) : (qep_b[4u + p]));
        }
    }
}

void ep_quant1(inout int qep[24], inout float ep[24], uint offset) {
    int qep_b[16];
    float ep_b[16];

    for (uint b = 0u; b < 2u; b++) {
        for (uint i = 0u; i < 8u; i++) {
            const int v = int((ep[offset + i] / 255.0 * 127.0 - float(b)) / 2.0 + 0.5) * 2 + int(b);
            qep_b[b * 8u + i] = clamp(v, int(b), 126 + int(b));
        }
    }

    for (uint k = 0u; k < 16u; k++) {
        ep_b[k] = float(unpack_to_byte(qep_b[k], 7u));
    }

    float err0 = 0.0;
    float err1 = 0.0;
    for (uint j = 0u; j < 2u; j++) {
        for (uint p = 0u; p < 3u; p++) {
            err0 += sq(ep[offset + j * 4u + p] - ep_b[0u + j * 4u + p]);
            err1 += sq(ep[offset + j * 4u + p] - ep_b[8u + j * 4u + p]);
        }
    }

    for (uint i = 0u; i < 8u; i++) {
        qep[offset + i] = ((err0 < err1) ? (qep_b[0u + i]) : (qep_b[8u + i]));
    }
}

void ep_quant245(inout int qep[24], inout float ep[24], uint offset, uint mode) {
    const uint bits = ((mode == 5u) ? (7u) : (5u));
    const int levels = int(1u << bits);

    for (uint i = 0u; i < 8u; i++) {
        const int v = int(ep[offset + i] / 255.0 * float(levels - 1) + 0.5);
        qep[offset + i] = clamp(v, 0, levels - 1);
    }
}

void ep_quant(inout int qep[24], inout float ep[24], uint mode, uint channels) {
#define pairs_table ep_quant_pairs_table
    const uint pairs = pairs_table[mode];

    if (mode == 0u || mode == 3u || mode == 6u || mode == 7u) {
        for (uint i = 0u; i < pairs; i++) {
            ep_quant0367(qep, ep, i * 8u, mode, channels);
        }
    } else if (mode == 1u) {
        for (uint i = 0u; i < pairs; i++) {
            ep_quant1(qep, ep, i * 8u);
        }
    } else if (mode == 2u || mode == 4u || mode == 5u) {
        for (uint i = 0u; i < pairs; i++) {
            ep_quant245(qep, ep, i * 8u, mode);
        }
    }
}
#undef pairs_table

void ep_dequant(inout float ep[24], inout int qep[24], uint mode) {
#define pairs_table ep_dequant_pairs_table
    const uint pairs = pairs_table[mode];

    if (mode == 3u || mode == 6u) {
        for (uint i = 0u; i < 8u * pairs; i++) {
            ep[i] = float(qep[i]);
        }
    } else if (mode == 1u || mode == 5u) {
        for (uint i = 0u; i < 8u * pairs; i++) {
            ep[i] = float(unpack_to_byte(qep[i], 7u));
        }
    } else if (mode == 0u || mode == 2u || mode == 4u) {
        for (uint i = 0u; i < 8u * pairs; i++) {
            ep[i] = float(unpack_to_byte(qep[i], 5u));
        }
    } else if (mode == 7u) {
        for (uint i = 0u; i < 8u * pairs; i++) {
            ep[i] = float(unpack_to_byte(qep[i], 6u));
        }
    }
}
#undef pairs_table

void ep_quant_dequant(inout int qep[24], inout float ep[24], uint mode, uint channels) {
    ep_quant(qep, ep, mode, channels);
    ep_dequant(ep, qep, mode);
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
            const float dec_v0 = float(((64 - w0) * int(ep_a) + w0 * int(ep_b) + 32) / 64);
            const float dec_v1 = float(((64 - w1) * int(ep_a) + w1 * int(ep_b) + 32) / 64);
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
    float4 axis;
    float4 dc;
    float2 ext;
    axis = (float4)0;
    dc = (float4)0;
    block_pca_axis(axis, dc, block, mask, channels);

    ext = float2(3.40282347e38, -3.40282347e38);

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

float opt_channel(inout uint2 qblock, inout int2 qep, inout float channel_block[16], uint bits, uint epbits) {
    float2 ep;
    ep = float2(255.0, 0.0);

    for (uint k = 0u; k < 16u; k++) {
        ep[0] = min(ep[0], channel_block[k]);
        ep[1] = max(ep[1], channel_block[k]);
    }

    channel_quant_dequant(qep, ep, epbits);
    float err = channel_opt_quant(qblock, channel_block, bits, ep);

    const uint refine_iterations = settings.refine_iterations_channel;
    for (uint i = 0u; i < refine_iterations; i++) {
        channel_opt_endpoints(ep, channel_block, bits, qblock);
        channel_quant_dequant(qep, ep, epbits);
        err = channel_opt_quant(qblock, channel_block, bits, ep);
    }

    return err;
}

void channel_quant_dequant(inout int2 qep, inout float2 ep, uint epbits) {
    const int elevels = int(1u << epbits);

    for (uint i = 0u; i < 2u; i++) {
        const int v = int(ep[i] / 255.0 * float(elevels - 1) + 0.5);
        qep[i] = clamp(v, 0, elevels - 1);
        ep[i] = float(unpack_to_byte(qep[i], epbits));
    }
}

float channel_opt_quant(inout uint2 qblock, inout float channel_block[16], uint bits, inout float2 ep) {
    const int levels = int(1u << bits);

    qblock[0] = 0u;
    qblock[1] = 0u;

    float total_err = 0.0;

    for (uint k = 0u; k < 16u; k++) {
        const float proj = (channel_block[k] - ep[0]) / (ep[1] - ep[0] + 0.001);

        const int q1 = int(proj * float(levels) + 0.5);
        const int q1_clamped = clamp(q1, 1, levels - 1);

        float err0 = 0.0;
        float err1 = 0.0;
        const int w0 = get_unquant_value(bits, q1_clamped - 1);
        const int w1 = get_unquant_value(bits, q1_clamped);

        const float dec_v0 = float(((64 - w0) * int(ep[0]) + w0 * int(ep[1]) + 32) / 64);
        const float dec_v1 = float(((64 - w1) * int(ep[0]) + w1 * int(ep[1]) + 32) / 64);
        err0 += sq(dec_v0 - channel_block[k]);
        err1 += sq(dec_v1 - channel_block[k]);

        const float best_err = ((err0 < err1) ? (err0) : (err1));
        const int best_q = ((err0 < err1) ? (q1_clamped - 1) : (q1_clamped));

        qblock[k / 8u] |= uint(best_q) << (4u * (k % 8u));
        total_err += best_err;
    }

    return total_err;
}

void channel_opt_endpoints(inout float2 ep, inout float channel_block[16], uint bits, uint2 qblock) {
    const int levels = int(1u << bits);

    float Atb1 = 0.0;
    float sum_q = 0.0;
    float sum_qq = 0.0;
    float sum = 0.0;

    for (uint k1 = 0u; k1 < 2u; k1++) {
        uint qbits_shifted = qblock[k1];
        for (uint k2 = 0u; k2 < 8u; k2++) {
            const uint k = k1 * 8u + k2;
            const float q = float(qbits_shifted & 15u);
            qbits_shifted >>= 4u;

            const float x = float(levels - 1) - q;

            sum_q += q;
            sum_qq += q * q;

            sum += channel_block[k];
            Atb1 += x * channel_block[k];
        }
    }

    const float Atb2 = float(levels - 1) * sum - Atb1;

    const float Cxx = 16.0 * sq(float(levels - 1)) - 2.0 * float(levels - 1) * sum_q + sum_qq;
    const float Cyy = sum_qq;
    const float Cxy = float(levels - 1) * sum_q - sum_qq;
    const float scale = float(levels - 1) / (Cxx * Cyy - Cxy * Cxy);

    ep[0] = (Atb1 * Cyy - Atb2 * Cxy) * scale;
    ep[1] = (Atb2 * Cxx - Atb1 * Cxy) * scale;

    ep[0] = clamp(ep[0], 0.0, 255.0);
    ep[1] = clamp(ep[1], 0.0, 255.0);

    if (abs(Cxx * Cyy - Cxy * Cxy) < 0.001) {
        ep[0] = sum / 16.0;
        ep[1] = ep[0];
    }
}

void partial_sort_list(inout int list[64], int length, int partial_count) {
    for (int k = 0; k < partial_count; k++) {
        int best_idx = int(k);
        int best_value = list[k];

        for (int i = k + 1; i < length; i++) {
            if (best_value > list[i]) {
                best_value = list[i];
                best_idx = i;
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
    float4 Atb1;
    float sum[5];
    float4 Atb2;
    const int levels = int(1u << bits);

    Atb1 = (float4)0;
    float sum_q = 0.0;
    float sum_qq = 0.0;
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

            sum_q += q;
            sum_qq += q * q;

            sum[4] += 1.0;
            for (uint p = 0u; p < channels; p++) {
                sum[p] += block[k + p * 16u];
                Atb1[p] += x * block[k + p * 16u];
            }
        }
    }

    Atb2 = (float4)0;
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
    uint3 skips;
    const uint pairs = ((mode == 0u || mode == 2u) ? (3u) : (2u));
    const uint bits = ((mode == 0u || mode == 1u) ? (3u) : (2u));

    skips = get_skips(part_id);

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

void bc7_code_mode01237(inout State state, inout int qep[24], uint2 qblock, int part_id, uint mode) {
    const uint bits = ((mode == 0u || mode == 1u) ? (3u) : (2u));
    const uint pairs = ((mode == 0u || mode == 2u) ? (3u) : (2u));
    const uint channels = ((mode == 7u) ? (4u) : (3u));

    const uint flips = bc7_code_apply_swap_mode01237(qep, qblock, mode, part_id);

    for (uint k = 0u; k < 5u; k++) {
        state.data[k] = 0u;
    }

    uint pos = 0u;

    put_bits(state, pos, mode + 1u, 1u << mode);

    if (mode == 0u) {
        put_bits(state, pos, 4u, uint(part_id & 15));
    } else {
        put_bits(state, pos, 6u, uint(part_id & 63));
    }

    for (uint p = 0u; p < channels; p++) {
        for (uint j = 0u; j < pairs * 2u; j++) {
            if (mode == 0u) {
                put_bits(state, pos, 4u, uint(qep[j * 4u + p]) >> 1u);
            } else if (mode == 1u) {
                put_bits(state, pos, 6u, uint(qep[j * 4u + p]) >> 1u);
            } else if (mode == 2u) {
                put_bits(state, pos, 5u, uint(qep[j * 4u + p]));
            } else if (mode == 3u) {
                put_bits(state, pos, 7u, uint(qep[j * 4u + p]) >> 1u);
            } else if (mode == 7u) {
                put_bits(state, pos, 5u, uint(qep[j * 4u + p]) >> 1u);
            }
        }
    }

    if (mode == 1u) {
        for (uint j = 0u; j < 2u; j++) {
            put_bits(state, pos, 1u, uint(qep[j * 8u]) & 1u);
        }
    }

    if (mode == 0u || mode == 3u || mode == 7u) {
        for (uint j = 0u; j < pairs * 2u; j++) {
            put_bits(state, pos, 1u, uint(qep[j * 4u]) & 1u);
        }
    }

    bc7_code_qblock(state, pos, qblock, bits, flips);
    bc7_code_adjust_skip_mode01237(state, mode, part_id);
}

void bc7_code_mode45(inout State state, inout Mode45Parameters params, uint mode) {
    int qep[24];
    uint2 qblock;
    int aqep[24];
    uint2 aqblock;
    qblock = (uint2)0;
    aqblock = (uint2)0;

    for (uint i = 0u; i < 8u; i++) {
        qep[i] = params.qep[i];
    }
    for (uint i = 0u; i < 2u; i++) {
        qblock[i] = params.qblock[i];
        aqep[i] = params.aqep[i];
        aqblock[i] = params.aqblock[i];
    }
    const uint rotation = params.rotation;
    const uint swap = params.swap;

    const uint bits = 2u;
    const uint abits = ((mode == 4u) ? (3u) : (2u));
    const uint epbits = ((mode == 4u) ? (5u) : (7u));
    const uint aepbits = ((mode == 4u) ? (6u) : (8u));

    if (swap == 0) {
        bc7_code_apply_swap_mode456(qep, 4u, qblock, bits);
        bc7_code_apply_swap_mode456(aqep, 1u, aqblock, abits);
    } else {

        const uint2 temp_block = qblock;
        qblock = aqblock;
        aqblock = temp_block;

        bc7_code_apply_swap_mode456(aqep, 1u, qblock, bits);
        bc7_code_apply_swap_mode456(qep, 4u, aqblock, abits);
    }

    for (uint k = 0u; k < 5u; k++) {
        state.data[k] = 0u;
    }
    uint pos = 0u;

    put_bits(state, pos, mode + 1u, 1u << mode);

    put_bits(state, pos, 2u, (rotation + 1u) & 3u);

    if (mode == 4u) {
        put_bits(state, pos, 1u, swap);
    }

    for (uint p = 0u; p < 3u; p++) {
        put_bits(state, pos, epbits, uint(qep[0u + p]));
        put_bits(state, pos, epbits, uint(qep[4u + p]));
    }

    put_bits(state, pos, aepbits, uint(aqep[0]));
    put_bits(state, pos, aepbits, uint(aqep[1]));

    bc7_code_qblock(state, pos, qblock, bits, 0u);
    bc7_code_qblock(state, pos, aqblock, abits, 0u);
}

void bc7_code_mode6(inout State state, inout int qep[24], inout uint2 qblock) {
    bc7_code_apply_swap_mode456(qep, 4u, qblock, 4u);

    for (uint k = 0u; k < 5u; k++) {
        state.data[k] = 0u;
    }
    uint pos = 0u;

    put_bits(state, pos, 7u, 64u);

    for (uint p = 0u; p < 4u; p++) {
        put_bits(state, pos, 7u, uint(qep[0u + p]) >> 1u);
        put_bits(state, pos, 7u, uint(qep[4u + p]) >> 1u);
    }

    put_bits(state, pos, 1u, uint(qep[0]) & 1u);
    put_bits(state, pos, 1u, uint(qep[4]) & 1u);

    bc7_code_qblock(state, pos, qblock, 4u, 0u);
}

float bc7_enc_mode01237_part_fast(inout int qep[24], inout uint2 qblock, inout float block[64], int part_id, uint mode) {
    float ep[24];
    const uint pattern = get_pattern(part_id);
    const uint bits = ((mode == 0u || mode == 1u) ? (3u) : (2u));
    const uint pairs = ((mode == 0u || mode == 2u) ? (3u) : (2u));
    const uint channels = ((mode == 7u) ? (4u) : (3u));

    for (uint j = 0u; j < pairs; j++) {
        const uint mask = get_pattern_mask(part_id, j);
        block_segment(ep, j * 8, block, mask, channels);
    }

    ep_quant_dequant(qep, ep, mode, channels);

    return block_quant(qblock, block, bits, ep, pattern, channels);
}

void bc7_enc_mode01237(inout State state, inout float block[64], uint mode, int part_list[64], uint part_count) {
    int best_qep[24];
    uint2 best_qblock;
    int qep[24];
    uint2 qblock;
    float ep[24];
    if (part_count == 0u) {
        return;
    }

    const uint bits = ((mode == 0u || mode == 1u) ? (3u) : (2u));
    const uint pairs = ((mode == 0u || mode == 2u) ? (3u) : (2u));
    const uint channels = ((mode == 7u) ? (4u) : (3u));

    best_qblock = (uint2)0;
    int best_part_id = -1;
    float best_err = 3.40282347e38;

    for (uint part = 0u; part < part_count; part++) {
        int part_id = part_list[part] & 63;
        part_id = ((pairs == 3) ? (part_id + 64) : (part_id));

        qblock = (uint2)0;
        const float err = bc7_enc_mode01237_part_fast(qep, qblock, block, part_id, mode);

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

    const uint refine_iterations = settings.refine_iterations[mode];
    for (uint i = 0u; i < refine_iterations; i++) {
        for (uint j = 0u; j < pairs; j++) {
            const uint mask = get_pattern_mask(best_part_id, j);
            opt_endpoints(ep, j * 8, block, bits, best_qblock, mask, channels);
        }

        qblock = (uint2)0;

        ep_quant_dequant(qep, ep, mode, channels);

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

    if (mode != 7u) {
        best_err += state.opaque_err;
    }

    if (best_err < state.best_err) {
        state.best_err = best_err;
        bc7_code_mode01237(state, best_qep, best_qblock, best_part_id, mode);
    }
}

void bc7_enc_mode02(inout State state, inout float block[64]) {
    int part_list[64];
    for (int part = 0; part < 64; part++) {
        part_list[part] = part;
    }

    bc7_enc_mode01237(state, block, 0u, part_list, 16u);

    if (settings.skip_mode2 == 0) {
        bc7_enc_mode01237(state, block, 2u, part_list, 64u);
    }
}

void bc7_enc_mode13(inout State state, inout float block[64]) {
    float full_stats[15];
    int part_list[64];
    if (settings.fast_skip_threshold_mode1 == 0u && settings.fast_skip_threshold_mode3 == 0u) {
        return;
    }

    ZERO_FILL(full_stats, 15u)
    compute_stats_masked(full_stats, block, 0xFFFFFFFFu, 3u);

    for (int part = 0; part < 64; part++) {
        const uint mask = get_pattern_mask(part, 0u);
        const float bound12 = block_pca_bound_split(block, mask, full_stats, 3u);
        const int bound = int(bound12);
        part_list[part] = part + bound * 64;
    }

    const uint partial_count = max(settings.fast_skip_threshold_mode1, settings.fast_skip_threshold_mode3);
    partial_sort_list(part_list, 64, int(partial_count));
    bc7_enc_mode01237(state, block, 1u, part_list, settings.fast_skip_threshold_mode1);
    bc7_enc_mode01237(state, block, 3u, part_list, settings.fast_skip_threshold_mode3);
}

void bc7_enc_mode45_candidate(inout Mode45Parameters best_candidate, inout float best_err, inout float block[64], uint mode, uint rotation, uint swap) {
    float candidate_block[64];
    float ep[24];
    int qep[24];
    uint2 qblock;
    float channel_data[16];
    int2 aqep;
    uint2 aqblock;
    uint bits = 2u;
    uint abits = 2u;
    uint aepbits = 8u;

    if (mode == 4u) {
        abits = 3u;
        aepbits = 6u;
    }

    if (swap == 1u) {
        bits = 3u;
        abits = 2u;
    }

    for (uint k = 0u; k < 16u; k++) {
        for (uint p = 0u; p < 3u; p++) {
            candidate_block[k + p * 16u] = block[k + p * 16u];
        }

        if (rotation < 3u) {

            if (settings.channels == 4u) {
                candidate_block[k + rotation * 16u] = block[k + 3u * 16u];
            }
            if (settings.channels == 3u) {
                candidate_block[k + rotation * 16u] = 255.0;
            }
        }
    }

    block_segment(ep, 0u, candidate_block, 0xFFFFFFFFu, 3u);

    ep_quant_dequant(qep, ep, mode, 3u);

    qblock = (uint2)0;
    float err = block_quant(qblock, candidate_block, bits, ep, 0u, 3u);

    const uint refine_iterations = settings.refine_iterations[mode];
    for (uint i = 0u; i < refine_iterations; i++) {
        opt_endpoints(ep, 0u, candidate_block, bits, qblock, 0xFFFFFFFFu, 3u);
        ep_quant_dequant(qep, ep, mode, 3u);
        err = block_quant(qblock, candidate_block, bits, ep, 0u, 3u);
    }

    for (uint k = 0u; k < 16u; k++) {
        channel_data[k] = block[k + rotation * 16u];
    }

    aqep = (int2)0;
    aqblock = (uint2)0;

    err += opt_channel(aqblock, aqep, channel_data, abits, aepbits);

    if (err < best_err) {
        for (uint i = 0u; i < 8u; i++) {
            best_candidate.qep[i] = qep[i];
        }
        for (uint i = 0u; i < 2u; i++) {
            best_candidate.qblock[i] = qblock[i];
            best_candidate.aqblock[i] = aqblock[i];
            best_candidate.aqep[i] = aqep[i];
        }
        best_candidate.rotation = rotation;
        best_candidate.swap = swap;
        best_err = err;
    }
}

void bc7_enc_mode45(inout State state, inout float block[64]) {
    Mode45Parameters best_candidate = (Mode45Parameters)0;
    float best_err = state.best_err;

    const uint channel0 = settings.mode45_channel0;
    for (uint p = channel0; p < settings.channels; p++) {
        bc7_enc_mode45_candidate(best_candidate, best_err, block, 4u, p, 0u);
        bc7_enc_mode45_candidate(best_candidate, best_err, block, 4u, p, 1u);
    }

    if (best_err < state.best_err) {
        state.best_err = best_err;
        bc7_code_mode45(state, best_candidate, 4u);
    }

    for (uint p = channel0; p < settings.channels; p++) {
        bc7_enc_mode45_candidate(best_candidate, best_err, block, 5u, p, 0u);
    }

    if (best_err < state.best_err) {
        state.best_err = best_err;
        bc7_code_mode45(state, best_candidate, 5u);
    }
}

void bc7_enc_mode6(inout State state, inout float block[64]) {
    float ep[24];
    int qep[24];
    uint2 qblock;
    const uint mode = 6u;
    const uint bits = 4u;

    block_segment(ep, 0u, block, 0xFFFFFFFFu, settings.channels);

    if (settings.channels == 3u) {
        ep[3] = 255.0;
        ep[7] = 255.0;
    }

    ep_quant_dequant(qep, ep, mode, settings.channels);

    qblock = (uint2)0;
    float err = block_quant(qblock, block, bits, ep, 0u, settings.channels);

    const uint refine_iterations = settings.refine_iterations[mode];
    for (uint i = 0u; i < refine_iterations; i++) {
        opt_endpoints(ep, 0u, block, bits, qblock, 0xFFFFFFFFu, settings.channels);
        ep_quant_dequant(qep, ep, mode, settings.channels);
        err = block_quant(qblock, block, bits, ep, 0u, settings.channels);
    }

    if (err < state.best_err) {
        state.best_err = err;
        bc7_code_mode6(state, qep, qblock);
    }
}

void bc7_enc_mode7(inout State state, inout float block[64]) {
    float full_stats[15];
    int part_list[64];
    if (settings.fast_skip_threshold_mode7 == 0u) {
        return;
    }

    ZERO_FILL(full_stats, 15u)
    compute_stats_masked(full_stats, block, 0xFFFFFFFFu, settings.channels);

    for (int part = 0; part < 64; part++) {
        const uint mask = get_pattern_mask(part, 0u);
        const float bound12 = block_pca_bound_split(block, mask, full_stats, settings.channels);
        const int bound = int(bound12);
        part_list[part] = part + bound * 64;
    }

    partial_sort_list(part_list, 64, int(settings.fast_skip_threshold_mode7));
    bc7_enc_mode01237(state, block, 7u, part_list, settings.fast_skip_threshold_mode7);
}

void compress_block_bc7_core(inout State state, inout float block[64]) {
    if (settings.mode_selection[0] != 0u) {
        bc7_enc_mode02(state, block);
    }
    if (settings.mode_selection[1] != 0u) {
        bc7_enc_mode13(state,block);
        bc7_enc_mode7(state, block);
    }
    if (settings.mode_selection[2] != 0u) {
        bc7_enc_mode45(state, block);
    }
    if (settings.mode_selection[3] != 0u) {
        bc7_enc_mode6(state, block);
    }
}

float compute_opaque_err(inout float block[64]) {
    if (settings.channels == 3u) {
        return 0.0;
    } else {
        float err = 0.0;
        for (uint k = 0u; k < 16u; k++) {
            err += sq(block[48u + k] - 255.0);
        }
        return err;
    }
}

