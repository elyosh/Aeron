/*
 * Scene batched-billboard fragment shader.
 *
 * Straight atlas sample × interpolated vertex color. Colors are
 * linear RGBA and may exceed 1.0 (HDR emissive boost — TIE explosion
 * / lightning sprites). Per-vertex color also carries the XWA glow
 * fan's core→rim gradient.
 *
 * Tested then blended: a texel without opacity or colour is left out
 * (scene_picture.hlsli), so it doesn't pay the blend, as for the flat
 * sprites and the particles. A texel with colour but no opacity is kept: in
 * a premultiplied or additive picture it adds light. Only SV_Target0 is
 * written — the scene's aux attachment (normal G-buffer) is write-masked by
 * the pipeline.
 *
 * Drawn after the explosions, a billboard fades by their smoke in front of
 * it, per pixel (scene_effects_opacity.hlsli): its alpha, and its colour too
 * when the vertex shader says so (additive and premultiplied blending), as
 * for the fog.
 */
#include "scene_effects_opacity.hlsli"
#include "scene_picture.hlsli"

Texture2D<float4> g_atlas : register(t0, space2);
SamplerState      s_atlas : register(s0, space2);
/* The effects' opacity targets, storage textures 0 to 2, after the sampled
 * texture (AeronSceneEffects_BindOpacity). */
Texture2D<float4> g_opacity_volumes : register(t1, space2);
Texture2D<float4> g_opacity_sprites : register(t2, space2);
Texture2D<float4> g_opacity_particles : register(t3, space2);

/* The fog's block, for the layer's values (the fog itself fades the
 * billboards per vertex). */
cbuffer Billboard3DFS : register(b0, space3)
{
    SceneFog fog;
};

struct VSOut
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
    float4 color    : COLOR0;
    float3 world    : TEXCOORD1;
    float  fade_rgb : TEXCOORD2;
};

float4 main(VSOut i) : SV_Target
{
    float4 c = g_atlas.Sample(s_atlas, i.uv) * i.color;
    if (scene_picture_empty(c))
        discard;
    float fade = scene_effects_opacity_fade(g_opacity_volumes, g_opacity_sprites, g_opacity_particles, fog, i.position.xy, i.world);
    c.a   *= fade;
    c.rgb *= lerp(1.0f, fade, i.fade_rgb);
    return c;
}
