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

The cooker's emissive light bake uses this network to denoise its
lightmaps. It runs in compute shaders (`tools/gltf_cook/emissive_light_denoise.c`,
built on `tools/cnn/cnn.h`). The build copies the file to `networks/`
beside the programs, which look for it there (`tools/cnn/CMakeLists.txt`).
The tools package ships it in the same place, and OpenXWA ships it in
`resources/aeron/networks/`. The network, its input and output transforms
and its autoexposure follow Open Image Denoise's source
(`core/unet_filter.cpp`, `core/color.h` and the devices' input, output and
autoexposure kernels), which is under the same license.

## Credit and license

Copyright 2018 Intel Corporation. Open Image Denoise and its weights are
under the Apache License 2.0, in `LICENSE.Apache-2.0.txt`.
