#ifndef AERON_TOOLS_CNN_H
#define AERON_TOOLS_CNN_H

/* Runs convolutional networks on the GPU for the tools: the emissive light
 * bake's denoiser (gltf_cook/emissive_light_denoise.c) and the texture
 * restoration (texture_restore/texture_restore.c). A network has its own
 * input and output shaders, and a series of 3x3 convolutions between them,
 * which cnn_conv records. Its weights are in a TZA file (tza.h) that ships
 * beside the programs (cnn_network_path).
 *
 * Tensors hold half floats, two channels in each uint: channel 2k in the
 * low 16 bits and channel 2k + 1 in the high 16 bits. A tensor of h x w
 * texels has one plane of h x w uints for each pair of channels. If it has
 * an odd number of channels, the unused half of its last pair is zero. A
 * convolution can also read and write a band of a tensor's rows
 * (CnnTensor), so a network on a large image only needs one band of its
 * largest tensors in memory. */

#include "compute_gpu.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Each kind sets how a convolution reads its input and writes its
 * output. */
typedef enum CnnConvKind {
	CNN_CONV,        /* reads one input of the output's size */
	CNN_CONV_POOL,   /* reads like CNN_CONV, then max-pools the output 2x2 to half size */
	CNN_CONV_DOWN,   /* uses a stride of 2: the input is twice the output's size */
	CNN_CONV_UP,     /* upsamples the input 2x (nearest): the input is half the output's size */
	CNN_CONV_CAT,    /* reads two inputs of the output's size: src0's channels, then src1's */
	CNN_CONV_UP_CAT, /* reads src0 upsampled 2x, then src1 of the output's size */
	CNN_CONV_KINDS
} CnnConvKind;

/* Sets the precision of the convolutions when the GPU has 16-bit shader
 * types. Without them, the convolutions use floats. */
typedef enum CnnPrecision {
	CNN_FLOAT,       /* uses floats everywhere */
	CNN_HALF_VALUES, /* keeps the input texels and the weights in halves, and the sums in floats */
	CNN_HALF,        /* uses halves for the sums too */
} CnnPrecision;

/* Holds the convolution pipelines of a network. */
typedef struct Cnn {
	ComputeGpu* gpu;
	SDL_GPUComputePipeline* pipelines[CNN_CONV_KINDS];
	bool half; /* is true when some pipelines use 16-bit values */
} Cnn;

/* Makes the pipelines of the kinds in `kinds`, a mask of (1u << kind), in
 * `precision`. If the GPU refuses a 16-bit pipeline, that kind uses floats.
 * Both precisions read and write the same tensors, so their pipelines can
 * work together. On failure, returns false with the reason in
 * SDL_GetError, and leaves *cnn closed. */
bool cnn_open(Cnn* cnn, ComputeGpu* gpu, uint32_t kinds, CnnPrecision precision);
/* Releases the pipelines. A closed or zeroed Cnn does nothing. */
void cnn_close(Cnn* cnn);

/* Holds a convolution's weights on the GPU. */
typedef struct CnnConv {
	SDL_GPUBuffer* weight; /* holds float4s of [ic][3][3][oc], with oc padded to a multiple of 8 */
	SDL_GPUBuffer* bias;   /* holds oc floats, padded to a multiple of 8 */
	uint32_t c0, c1;       /* count the input channels of src0 and src1, each rounded up to even */
	uint32_t oc;           /* counts the output channels */
	bool relu;             /* applies a ReLU after the bias */
	float leak;            /* sets the ReLU's slope below 0; 0 gives a plain ReLU */
} CnnConv;

/* Loads the convolution `name` from the TZA file at `file`, of `size`
 * bytes: its 3x3 kernel `<name>.weight` and its bias `<name>.bias`. The
 * input has c0 channels, or c0 channels from src0 followed by c1 from src1
 * (CNN_CONV_CAT and CNN_CONV_UP_CAT). `oc` is the number of output
 * channels, or 0 to accept any. The loaded layer has no ReLU: set `relu`
 * and `leak` afterwards. Returns false, with the
 * reason in SDL_GetError, when the file has no such convolution or the GPU
 * has no room. */
bool cnn_load_conv(ComputeGpu* gpu, const void* file, size_t size, const char* name, uint32_t c0, uint32_t c1,
				   uint32_t oc, CnnConv* out);
/* Releases a convolution's buffers. A zeroed CnnConv does nothing. */
void cnn_free_conv(ComputeGpu* gpu, CnnConv* conv);

/* Describes a tensor on the GPU, or a band of its rows: `rows` rows
 * starting at row `row0`, which can be negative. Each plane of the buffer
 * has `rows` rows. */
typedef struct CnnTensor {
	SDL_GPUBuffer* buffer;
	uint32_t channels;
	int32_t row0;
	uint32_t rows;
} CnnTensor;

/* Returns a whole tensor of h rows. */
CnnTensor cnn_tensor(SDL_GPUBuffer* buffer, uint32_t channels, uint32_t h);
/* Returns a band of `rows` rows starting at row `row0`. */
CnnTensor cnn_band(SDL_GPUBuffer* buffer, uint32_t channels, int64_t row0, uint32_t rows);
/* Returns the size in bytes of a tensor of h x w texels. */
uint64_t cnn_tensor_bytes(uint32_t channels, uint32_t h, uint32_t w);

/* Records the convolution `conv` of size h x w (the output size before
 * pooling) on rows [y0, y1) of its output, clipped to the tensor. Texels
 * outside the input tensors read as zero, and src0 and src1 must hold every
 * row around [y0, y1) that is inside them. The result goes to dst, pooled
 * with CNN_CONV_POOL. When add.buffer is set, the texels of `add` (of the
 * output's size) are added after the ReLU, as in a residual block. Only
 * CNN_CONV_CAT and CNN_CONV_UP_CAT read src1. */
void cnn_conv(const Cnn* cnn, SDL_GPUCommandBuffer* commands, CnnConvKind kind, const CnnConv* conv,
			  CnnTensor src0, CnnTensor src1, CnnTensor add, CnnTensor dst, uint32_t h, uint32_t w,
			  int64_t y0, int64_t y1);

/* Finds the weights file `name` of a network, such as rtlightmap_hdr.tza.
 * Looks in networks/ beside the program first, then in
 * resources/aeron/networks/ beside the program, where OpenXWA ships them.
 * Returns false when neither folder has it. */
bool cnn_network_path(const char* name, char* out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
