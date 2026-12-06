# Intel Open Image Denoise lightmap weights

`rtlightmap_hdr.tza` holds the trained weights of the `RTLightmap` filter of
Intel Open Image Denoise, for HDR lightmaps. It is copied unmodified from the
`weights` folder of the Open Image Denoise 2.5.1 source release
(https://github.com/RenderKit/oidn/releases/tag/v2.5.1, which takes it from
https://github.com/OpenImageDenoise/oidn-weights).

- Size: 1,830,792 bytes
- SHA-256: `5f9757cb6a3d6c966cbd50dcd0cbffef88fe78f80cb7bf45ca99bcbd4ff1292d`
- Format: TZA version 2, 32 tensors in half floats: the weights (OIHW) and
  biases of the 16 convolutions of a U-Net.

The emissive light bake of the cooker denoises its lightmaps with this
network, in its own compute shaders
(`tools/gltf_cook/emissive_light_denoise.c`). It embeds the file at build
time (see `cmake/embed_file.cmake`), so the bake needs no extra file. The
network, its input and output transforms and its autoexposure follow Open
Image Denoise's source (`core/unet_filter.cpp`, `core/color.h` and the
devices' input, output and autoexposure kernels), which is under the same
license.

## Credit and license

Copyright 2018 Intel Corporation. Open Image Denoise and its weights are
under the Apache License 2.0, in `LICENSE.Apache-2.0.txt`.
