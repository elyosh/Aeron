// A convolution of the denoiser whose input is the previous level upsampled,
// then a skip connection (emissive_light_denoise_conv.hlsli).
#define CONCAT
#include "emissive_light_denoise_conv.hlsli"
