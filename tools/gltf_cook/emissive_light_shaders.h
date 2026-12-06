#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_SHADERS_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_SHADERS_H

/* The compiled compute shaders of the emissive light bake on the GPU, built
 * into the library by CMakeLists.txt: one per shader and shader format. */

typedef struct EmissiveShaderCode {
	const char* name;   /* the HLSL file's name without .comp.hlsl */
	const char* format; /* msl, spv or dxil */
	const unsigned char* code;
	const unsigned long* size;
} EmissiveShaderCode;

extern const EmissiveShaderCode emissive_shader_codes[];
extern const unsigned emissive_shader_code_count;

/* The weights of the denoiser: rtlightmap_hdr.tza of Open Image Denoise
 * (third_party/oidn-weights). */
extern const unsigned char emissive_denoise_weights[];
extern const unsigned long emissive_denoise_weights_size;

#endif
