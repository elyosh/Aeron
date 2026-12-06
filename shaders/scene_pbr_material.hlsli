/* The PBR material layout (AeronPbrMaterialEntry), without resources, so
 * that shaders can declare the material buffer in their own registers. */

#ifndef SCENE_PBR_MATERIAL_HLSLI
#define SCENE_PBR_MATERIAL_HLSLI

static const uint GLTF_NO_MATERIAL = 0xFFFFFFFFu;
static const uint GLTF_MATERIAL_HAS_NORMAL = 0x1u;
static const uint GLTF_MATERIAL_HAS_METALLIC_ROUGHNESS = 0x2u;
static const uint GLTF_MATERIAL_HAS_EMISSIVE = 0x4u;
static const uint GLTF_MATERIAL_ALPHA_BLEND = 0x8u;
static const uint GLTF_MATERIAL_ALPHA_MASK = 0x20u;
static const uint GLTF_MATERIAL_TRANSMISSION = 0x40u;

static const uint GLTF_ATLAS_BASE = 0u;
static const uint GLTF_ATLAS_NORMAL = 1u;
static const uint GLTF_ATLAS_METALLIC_ROUGHNESS = 2u;
static const uint GLTF_ATLAS_EMISSIVE = 3u;

struct GltfMaterial
{
    float4 base_rect;
    float4 normal_rect;
    float4 mr_rect;
    float4 emissive_rect;
    float4 base_color_factor;
    float4 emissive_packed;
    float4 metal_rough; /* x=metallic, y=roughness, z=alpha cutoff, w=transmission */
    float4 specular;    /* KHR_materials_specular: rgb=color factor, a=factor */
    uint4  atlas;       /* per channel: bits 0-11 page, 12-15 max mip level */
    uint   flags;
    uint   screen_first; /* screen rectangles (scene_pbr_screen.hlsli) */
    uint   screen_count;
    uint   screen_flags;
    uint4  anim;         /* x: first detail record | detail count << 16,
                          * y: first flipbook record | flipbook count << 16
                          * (0: none; material_anim_layout.hlsli) */
};

#endif /* SCENE_PBR_MATERIAL_HLSLI */
