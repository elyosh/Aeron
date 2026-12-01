/*
 * Flat sprites (src/scene/sprites.c), drawn in one list with the six-way
 * sprites into the effects' shared colour target, from the farthest to the
 * nearest, each over what's drawn ("over", premultiplied). A second target is
 * the sprites' opacity target (scene_effects_opacity.hlsli), as for the
 * six-way sprites.
 *
 * Per pixel:
 *   - the picture, premultiplied, from the pool's flat array, at the mip level
 *     of its texels' size on screen, times the sprite's colour. It isn't lit.
 *     A texel without opacity or colour is left out (scene_picture.hlsli);
 *   - the sprite is a card: the scene in front of its plane hides it, as it
 *     hides a billboard, with a short soft edge centred on the plane, over a
 *     twentieth of its width. Its colour and opacity are multiplied by the
 *     share of that edge behind the scene's depth and past the near plane;
 *   - the fog in front of it fades it, light and opacity. When the view also
 *     draws volume effects, the volumes' smoke in front of it fades it too.
 */
#include "scene_flat_sprite.hlsli"
#include "scene_effects_opacity.hlsli"
#include "scene_picture.hlsli"

Texture2DArray<float4> g_flat : register(t0, space2);
/* the scene's depth (reverse-Z: 1 at the near plane, 0 for the sky), read with Load */
Texture2D<float> g_scene_depth : register(t1, space2);
SamplerState s_flat : register(s0, space2);
SamplerState s_scene_depth : register(s1, space2);
/* the fog volume, storage texture 0 (AeronSceneFogVolume_Bind), and the effects' opacity targets, storage textures
 * 1 to 3 (AeronSceneEffects_BindOpacity): while the sprites draw, only the volume effects' */
Texture3D<float4> g_fog_volume : register(t2, space2);
Texture2D<float4> g_opacity_volumes : register(t3, space2);
Texture2D<float4> g_opacity_sprites : register(t4, space2);
Texture2D<float4> g_opacity_particles : register(t5, space2);

struct PSIn
{
	float4 position : SV_Position;
	float2 picture : TEXCOORD0;
	float3 world : TEXCOORD1;
};

struct PSOut
{
	float4 color : SV_Target0;
	float4 opacity : SV_Target1;
};

PSOut main(PSIn i)
{
	float2 picture_dx = ddx(i.picture) * box.zw, picture_dy = ddy(i.picture) * box.zw;
	float footprint = max(length(picture_dx), length(picture_dy));
	float level = clamp(log2(max(footprint, 1e-6)), 0.0, crop.w - 1.0);
	float4 picture = g_flat.SampleLevel(s_flat, float3(flat_sprite_texel(i.picture) * pages.x, crop.z), level);
	if (scene_picture_empty(picture))
		discard;
	/* the soft edge around the plane, along the view */
	float depth = dot(i.world - camera.xyz, forward.xyz);
	float near_d = depth - pages.y, far_d = depth + pages.y;
	int2 pixel = (int2)i.position.xy + (int2)viewport.xy;
	float scene_z = g_scene_depth.Load(int3(pixel, 0));
	float scene_d = scene_z > 0.0 ? camera.w / scene_z : 1e30;
	float thick = max(2.0 * pages.y, 1e-3);
	float keep = saturate((scene_d - near_d) / thick) - saturate((camera.w - near_d) / thick);
	if (keep <= 0.0)
		discard;
	float opacity = picture.a * keep;
	float fade = scene_fog_effect_transmittance(g_fog_volume, fog, i.world) *
	             scene_effects_opacity_fade(g_opacity_volumes, g_opacity_sprites, g_opacity_particles, fog, i.position.xy + viewport.xy, i.world);
	PSOut o;
	o.color = float4(picture.rgb * color.rgb * keep, opacity * color.a) * fade;
	o.opacity = 0.0;
	if (o.color.a > 1.0 / 255.0) {
		/* distances along the ray, in scene units */
		float3 ray = normalize(i.world - camera.xyz);
		float along = max(dot(ray, forward.xyz), 1e-3);
		o.opacity = float4(1.0 / max(max(near_d, camera.w) / along, 1e-3), min(far_d, scene_d) / along * (1.0 / 256.0),
		                 0.0, o.color.a);
	}
	return o;
}
