/* Pass-specific vertex-to-fragment interfaces for the glTF mesh path. */

#ifndef SCENE_PBR_VSOUT_HLSLI
#define SCENE_PBR_VSOUT_HLSLI

/* AERON_PBR_ANIM 1: the material-animation variants, which also carry the
 * vertex's model-frame position and normal (before its articulation, so
 * effects stay on moving components). */
#ifndef AERON_PBR_ANIM
#define AERON_PBR_ANIM 0
#endif

/* The bits of PbrForwardVSOut.surface_flags:
 * - PBR_SHADOW_RECEIVE: the surface receives the key light's shadow.
 * - PBR_SHADOW_SCREEN: it reads that shadow from the screen-space pass.
 * - PBR_SURFACE_DARK: it gives out no light
 *   (AeronSceneMeshInstance.dark_tag_groups).
 * - PBR_SURFACE_EMISSIVE_LIGHT: it takes its mesh's animated emissive
 *   light.
 * - PBR_SURFACE_STATIC_LIGHTMAP: it takes a static lightmap.
 * - PBR_SURFACE_LIGHTMAP_REPLACES_PROBES: that lightmap replaces the diffuse
 *   light of its probe grid, and only the `lightmap` variants read it.
 *   Without this bit, the lightmap adds its light, and every variant reads
 *   it.
 * - PBR_SURFACE_LIGHTMAP_SKY: the lightmap that it takes, animated or
 *   static, holds the sky visibility.
 * - PBR_SURFACE_LIGHTMAP_DARK: a lightmap that adds its light gives none,
 *   and keeps its sky occlusion.
 * - PBR_SURFACE_LIGHTMAP_SKY_LOWER_HALF: the static lightmap's sky
 *   visibility is in the lower half of the light's texture, as in blocks
 *   from older bakes. Without this bit, it is in a texture of its own.
 * The last six are the bits of the draw's emissive_light
 * (AERON_SCENE_EMISSIVE_* in src/scene/internal.h), shifted left by 3.
 * They share one value because some variants never read some of them. On
 * its own, such a value would be dropped by the compiler from their inputs,
 * and Direct3D 12 rejects a pipeline whose fragment inputs sit in other
 * registers than the vertex outputs. */
#define PBR_SHADOW_RECEIVE 1u
#define PBR_SHADOW_SCREEN 2u
#define PBR_SURFACE_DARK 4u
#define PBR_SURFACE_EMISSIVE_LIGHT 8u
#define PBR_SURFACE_STATIC_LIGHTMAP 16u
#define PBR_SURFACE_LIGHTMAP_REPLACES_PROBES 32u
#define PBR_SURFACE_LIGHTMAP_SKY 64u
#define PBR_SURFACE_LIGHTMAP_DARK 128u
#define PBR_SURFACE_LIGHTMAP_SKY_LOWER_HALF 256u

struct PbrForwardVSOut {
	float4 position : SV_Position;
	float3 world_pos : TEXCOORD1;
	float3 world_normal : NORMAL0;
	float3 world_tangent : TANGENT0;
	/* Bitangent sign — propagates the handedness encoded in
	 * input tangent.w. FS recovers bitangent = cross(N, T) * sign. */
	float  tangent_sign : TEXCOORD2;
	float2 uv : TEXCOORD0;
	/* Where the surface samples the emissive light's lightmap, from 0 to 1;
	 * (-1, -1) where it doesn't. Every fragment variant reads it.
	 * Interpolated at the centroid: with MSAA, a pixel on the edge of a thin
	 * triangle is shaded when one of its samples is covered, and at its
	 * centre the UV would be extrapolated past the triangle, into another
	 * chart of the atlas. Far ships then showed flickering specks of the
	 * light of unrelated surfaces. The lightmap reads take no gradients, so
	 * the centroid costs them nothing. */
	centroid float2 lightmap_uv : TEXCOORD3;
	float  emissive_mul : COLOR0;
	/* Flat-interpolated material identity for the FS atlas-sample
	 * resolution. */
	nointerpolation uint  prim_id : COLOR2;
	nointerpolation uint  surface_flags : TEXCOORD5;
	nointerpolation uint  variant_row_base : TEXCOORD6;
	nointerpolation uint  variant_group_count : TEXCOORD7;
	nointerpolation uint  material_count : TEXCOORD8;
#if AERON_PBR_ANIM
	float3 model_pos : TEXCOORD9;
	float3 model_normal : TEXCOORD10;
#endif
};

struct PbrPrepassVSOut {
	float4 position : SV_Position;
	float3 world_pos : TEXCOORD0;
	float3 world_normal : TEXCOORD1;
	float4 clip_curr : TEXCOORD2;
	float4 clip_prev : TEXCOORD3;
	/* The prepass stores these flags with the normal
	 * (pbr_prepass_normal_flags). */
	nointerpolation uint normal_flags : TEXCOORD4;
};

struct PbrMaskPrepassVSOut {
	float4 position : SV_Position;
	float3 world_pos : TEXCOORD0;
	float3 world_normal : TEXCOORD1;
	float4 clip_curr : TEXCOORD2;
	float4 clip_prev : TEXCOORD3;
	float2 uv : TEXCOORD4;
	/* x=prim_id, y=variant_row_base, z=variant_group_count,
	 * w=material_count. */
	nointerpolation uint4 material_lookup : TEXCOORD5;
	nointerpolation uint normal_flags : TEXCOORD6;
};

/* The depth draws at the start of the MSAA colour pass output only what
 * their fragment shaders read. On D3D12 a fragment shader's inputs must sit
 * in the same registers as the vertex shader's outputs, and the shader
 * compiler leaves out the inputs a shader doesn't read. */
struct PbrMsaaDepthVSOut {
	float4 position : SV_Position;
};

struct PbrMsaaDepthMaskVSOut {
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
	/* x=prim_id, y=variant_row_base, z=variant_group_count,
	 * w=material_count. */
	nointerpolation uint4 material_lookup : TEXCOORD1;
};

struct PbrStampVSOut {
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
	/* x=prim_id, y=variant_row_base, z=variant_group_count,
	 * w=material_count. */
	nointerpolation uint4 material_lookup : TEXCOORD1;
	float4 clip_curr : TEXCOORD2;
	float4 clip_prev : TEXCOORD3;
};

/* Vertex outputs for the emission_only batches
 * (scene_pbr_emission_instanced.vert and scene_pbr_emission.frag). They
 * hold only what the emission needs. */
struct PbrEmissionVSOut {
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
	/* The emissive lane times the scene's emissive scale. */
	float  emissive_mul : COLOR0;
	/* x=prim_id, y=variant_row_base, z=variant_group_count,
	 * w=material_count. */
	nointerpolation uint4 material_lookup : TEXCOORD1;
	/* What the instance keeps of its light through the fog. */
	float  fog : TEXCOORD2;
	/* The world position, for the explosions' smoke in front of it. */
	float3 world : TEXCOORD3;
};

/* PbrEmissionVSOut, plus what the bloom draw needs for its depth test and
 * its weight across the width (scene_pbr_emission_bloom.frag). */
struct PbrEmissionBloomVSOut {
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
	float  emissive_mul : COLOR0;
	nointerpolation uint4 material_lookup : TEXCOORD1;
	nointerpolation float4 depth_map : TEXCOORD2;
	/* Where the pixel lies across the instance's width, from -1 to 1. */
	float across : TEXCOORD3;
	/* The world position, for the explosions' smoke in front of it. */
	float3 world : TEXCOORD4;
};

#endif /* SCENE_PBR_VSOUT_HLSLI */
