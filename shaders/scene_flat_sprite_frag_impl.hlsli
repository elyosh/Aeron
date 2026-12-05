/*
 * Flat sprites (src/scene/sprites.c), drawn in one list with the six-way
 * sprites into the effects' shared colour target, from the farthest to the
 * nearest, each over what's drawn ("over", premultiplied). A second target is
 * the sprites' opacity target (scene_effects_opacity.hlsli), as for the
 * six-way sprites.
 *
 * Three shaders are built from this file: scene_flat_sprite.frag, which shows
 * frame A alone, for a sprite whose moment is a stored frame, as an image
 * group's always is; scene_flat_sprite_blend.frag (FLAT_SPRITE_BLEND), which
 * blends frames A and B; and scene_flat_sprite_loop.frag (FLAT_SPRITE_LOOP)
 * for a looping sprite that also fades toward a second moment, frames C and
 * D. Only the sprites that blend pay for the flows and the other frames'
 * reads, and only the blending shaders have the flows' array.
 *
 * Per pixel:
 *   - the two stored frames around the moment shown, from the pool's flat
 *     array, each moved along the flow toward it (frame A read back along
 *     the motion, frame B forward), blended. Without a flow, they're
 *     cross-faded. With FLAT_SPRITE_LOOP, frames C and D are read and
 *     blended that way too, then the two moments are blended. Each frame is
 *     read at the mip level of its texels' size on screen, and is empty
 *     outside its crop. The picture is premultiplied, times the sprite's
 *     colour. It isn't lit. A texel without opacity or colour is left out
 *     (scene_picture.hlsli);
 *   - the sprite is a card: the scene in front of its plane hides it, as it
 *     hides a billboard, with a short soft edge centred on the plane, over a
 *     twentieth of its width. Its colour and opacity are multiplied by the
 *     share of that edge behind the scene's depth and past the near plane;
 *   - the fog in front of it fades it, light and opacity. When the view also
 *     draws volume effects, the volumes' smoke in front of it fades it too.
 */
#ifdef FLAT_SPRITE_LOOP
#define FLAT_SPRITE_BLEND 1
#endif

#include "scene_flat_sprite.hlsli"
#include "scene_effects_opacity.hlsli"
#include "scene_flat_frame.hlsli"
#include "scene_flipbook_flow.hlsli"
#include "scene_picture.hlsli"

Texture2DArray<float4> g_flat : register(t0, space2);
/* the scene's depth (reverse-Z: 1 at the near plane, 0 for the sky), read with Load */
Texture2D<float> g_scene_depth : register(t1, space2);
SamplerState s_flat : register(s0, space2);
SamplerState s_scene_depth : register(s1, space2);
/* the fog volume, storage texture 0 (AeronSceneFogVolume_Bind), and the effects' opacity targets, storage textures
 * 1 to 3 (AeronSceneEffects_BindOpacity): while the sprites draw, only the volume effects'. In the blending shaders,
 * the flat flows' array comes before them, at t2. */
#ifdef FLAT_SPRITE_BLEND
Texture2DArray<float4> g_flows : register(t2, space2);
SamplerState s_flows : register(s2, space2);
Texture3D<float4> g_fog_volume : register(t3, space2);
Texture2D<float4> g_opacity_volumes : register(t4, space2);
Texture2D<float4> g_opacity_sprites : register(t5, space2);
Texture2D<float4> g_opacity_particles : register(t6, space2);
#else
Texture3D<float4> g_fog_volume : register(t2, space2);
Texture2D<float4> g_opacity_volumes : register(t3, space2);
Texture2D<float4> g_opacity_sprites : register(t4, space2);
Texture2D<float4> g_opacity_particles : register(t5, space2);
#endif

#ifdef FLAT_SPRITE_LOOP
/* FlatBlendFS in sprites.c: the second moment that the picture fades toward, laid out as frames A and B are in the
 * sprite's block: frames C and D, and C's flow to D */
cbuffer Blend : register(b1, space3)
{
	float4 frame_c;
	float4 frame_c_box;
	float4 frame_d;
	float4 frame_d_box;
	float4 flow_c;
	float4 flow_c_box;
	/* x how far from frame C toward frame D, y how much of the second moment shows */
	float4 blend;
};
#endif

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

#ifdef FLAT_SPRITE_BLEND
/* The picture at its point `q` (pixels), which moves by `q_dx` and `q_dy` from one screen pixel to the next, `s` of
 * the way from frame `fa` (crop `ba`) to frame `fb` (crop `bb`), along frame A's flow `fl` (crop `flb`). */
float4 flat_moment(float2 q, float2 q_dx, float2 q_dy, float4 fa, float4 ba, float4 fb, float4 bb, float4 fl,
                   float4 flb, float s)
{
	float2 motion = flipbook_flow_at(g_flows, s_flows, pages.z, q, fl, flb, timing.w);
	float4 a = flat_frame_read(g_flat, s_flat, pages.x, fa, ba, q - s * motion, flat_frame_level(fa, q_dx, q_dy));
	[branch] if (s > 0.0) {
		float4 b = flat_frame_read(g_flat, s_flat, pages.x, fb, bb, q + (1.0 - s) * motion,
		                           flat_frame_level(fb, q_dx, q_dy));
		a = lerp(a, b, s);
	}
	return a;
}
#endif

PSOut main(PSIn i)
{
	float2 q = i.picture * timing.yz;
	float2 q_dx = ddx(i.picture) * timing.yz, q_dy = ddy(i.picture) * timing.yz;
#ifdef FLAT_SPRITE_BLEND
	float4 picture = flat_moment(q, q_dx, q_dy, frame_a, frame_a_box, frame_b, frame_b_box, flow, flow_box, timing.x);
#else
	/* frame A alone. It has a crop (sprites.c draws nothing without one), and outside the crop the read shows the
	 * crop's empty border. */
	float4 picture = g_flat.SampleLevel(s_flat, float3(flat_frame_texel(frame_a, frame_a_box, q) * pages.x, frame_a.z),
	                                    flat_frame_level(frame_a, q_dx, q_dy));
#endif
#ifdef FLAT_SPRITE_LOOP
	picture = lerp(picture,
	               flat_moment(q, q_dx, q_dy, frame_c, frame_c_box, frame_d, frame_d_box, flow_c, flow_c_box, blend.x),
	               blend.y);
#endif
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
