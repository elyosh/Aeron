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

// Encodes RGBA8 blocks in BC7, with the same profiles as bc7_codec.cpp at
// BC7_QUALITY_MED. The entry point comes from bc7.wgsl in block_compression
// 0.9.1.

StructuredBuffer<uint> g_src : register(t0, space0); /* has 16 RGBA8 pixels per block */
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
    uint refine_iterations[8];
    uint mode_selection[4];
    uint skip_mode2;
    uint fast_skip_threshold_mode1;
    uint fast_skip_threshold_mode3;
    uint fast_skip_threshold_mode7;
    uint mode45_channel0;
    uint refine_iterations_channel;
    uint channels;
};

struct State {
    uint data[5];
    float best_err;
    float opaque_err;
};

struct Mode45Parameters {
    int qep[8];
    uint2 qblock;
    int2 aqep;
    uint2 aqblock;
    uint rotation;
    uint swap;
};

/* These are the settings of GetProfile_fast in ispc_texcomp.cpp. */
namespace opaque {
static const Settings settings = { { 2, 2, 2, 1, 2, 2, 2, 2 }, { 0, 1, 0, 1 }, 1, 12, 4, 0, 0, 0, 3 };
#include "bcn_gpu_bc7_encode.hlsli"
}

/* These are the settings of GetProfile_alpha_fast in ispc_texcomp.cpp. */
namespace with_alpha {
static const Settings settings = { { 2, 1, 2, 1, 2, 2, 2, 2 }, { 0, 1, 1, 1 }, 1, 4, 4, 8, 3, 2, 4 };
#include "bcn_gpu_bc7_encode.hlsli"
}

void load_block(inout float block[64], uint index) {
    for (uint k = 0u; k < 16u; k++) {
        const uint rgba = g_src[index * 16u + k];
        block[k] = float(rgba & 0xFFu);
        block[16u + k] = float((rgba >> 8u) & 0xFFu);
        block[32u + k] = float((rgba >> 16u) & 0xFFu);
        block[48u + k] = float(rgba >> 24u);
    }
}

void store_data(State state, uint index) {
    for (uint i = 0u; i < 4u; i++) {
        block_buffer[index * 4u + i] = state.data[i];
    }
}

[numthreads(64, 1, 1)]
void main(uint3 global_id : SV_DispatchThreadID) {
    float block[64];
    const uint index = global_id.x;
    if (index >= block_count) {
        return;
    }

    load_block(block, index);
    bool opaque_block = true;
    for (uint k = 0u; k < 16u; k++) {
        if (block[48u + k] != 255.0) {
            opaque_block = false;
        }
    }

    State state = (State)0;
    state.best_err = 3.40282347e38;
    if (opaque_block) {
        state.opaque_err = opaque::compute_opaque_err(block);
        opaque::compress_block_bc7_core(state, block);
    } else {
        state.opaque_err = with_alpha::compute_opaque_err(block);
        with_alpha::compress_block_bc7_core(state, block);
    }

    store_data(state, index);
}

