/*
 * Six-way sprites (src/scene/sprites.c), drawn from the farthest to the
 * nearest into the effects' shared colour target, each over what's drawn
 * ("over", premultiplied), which is then blended over the scene. A second
 * target is the sprites' opacity target (scene_effects_opacity.hlsli).
 *
 * Two shaders are built from this file: scene_sixway.frag, and
 * scene_sixway_loop.frag (SIXWAY_LOOP) for a looping sprite that fades
 * toward a second moment, frames C and D. Only looping sprites pay for the
 * second moment's reads.
 *
 * Per pixel:
 *   - the two stored frames around the moment shown, each moved along the
 *     flow toward it (frame A read back along the motion, frame B forward),
 *     blended. Without flow (a loop's wrap), they're cross-faded. With
 *     SIXWAY_LOOP, frames C and D are read and blended that way too, then
 *     the two moments are blended;
 *   - the light on the smoke: for each side, the sun from it, the ambient
 *     light from it (from the vertex shader), and the sprite's point lights
 *     from it, read from its light grid (scene_sixway_light.comp) at the
 *     middle of the smoke along the pixel's ray, between its start and end,
 *     weighted by the side's share. That times the light map, plus the
 *     fire, then the asset's colour treatment
 *     (scene_volume_treatment.hlsli), as the volume effects do;
 *   - only the share of the smoke between the near plane and the scene's
 *     depth counts, the smoke being taken as even between its start and its
 *     end: a hull inside the smoke, or the camera, cuts it;
 *   - the sprite's look changes the result: smoke tint, fire colour ramp,
 *     fire tint and brightness, and opacity;
 *   - the fog in front of the smoke fades the result, light and opacity, as
 *     for the volume effects. When the view also draws volume effects, the
 *     volumes' smoke in front of the sprite fades it too.
 * The opacity target keeps 1 / the nearest start (red, MAX), the farthest end in 256
 * scene units (green, MAX), and the opacity (alpha, "under").
 */
#include "scene_sixway_light.hlsli"
#include "scene_treatment_tables.hlsli"
#include "scene_sixway.hlsli"
#include "scene_effects_opacity.hlsli"

/* the flipbook's maps (scene_sixway_maps.hlsli), in the order of MAP_LIGHT to MAP_FLOW in sixway_flipbook_internal.h */
Texture2DArray<float4> g_light : register(t0, space2);
Texture2DArray<float4> g_shares : register(t1, space2);
Texture2DArray<float4> g_fire : register(t2, space2);
Texture2DArray<float4> g_shape : register(t3, space2);
Texture2DArray<float4> g_flow : register(t4, space2);
/* the scene's depth (reverse-Z: 1 at the near plane, 0 for the sky), read
 * with Load */
Texture2D<float> g_scene_depth : register(t5, space2);
SamplerState s_light : register(s0, space2);
SamplerState s_shares : register(s1, space2);
SamplerState s_fire : register(s2, space2);
SamplerState s_shape : register(s3, space2);
SamplerState s_flow : register(s4, space2);
SamplerState s_scene_depth : register(s5, space2);
/* the asset's colour treatment as tables (scene_treatment_tables.hlsli) */
Texture2D<float> g_grade : register(t6, space2);
Texture2D<float> g_saturation : register(t7, space2);
SamplerState s_grade : register(s6, space2);
SamplerState s_saturation : register(s7, space2);
/* the frame's light grids (scene_sixway_light.hlsli) */
Texture3D<float4> g_light_grid : register(t8, space2);
SamplerState s_light_grid : register(s8, space2);
/* the fog volume, storage texture 0 (AeronSceneFogVolume_Bind), and the effects' opacity targets, storage textures
 * 1 to 3 (AeronSceneEffects_BindOpacity): while the sprites draw, only the volume effects' */
Texture3D<float4> g_fog_volume : register(t9, space2);
Texture2D<float4> g_opacity_volumes : register(t10, space2);
Texture2D<float4> g_opacity_sprites : register(t11, space2);
Texture2D<float4> g_opacity_particles : register(t12, space2);

#ifdef SIXWAY_LOOP
/* SixwayBlendFS in sprites.c: the second moment that the picture fades toward, laid out as frames A and B
 * are in the sprite's block: frames C and D, their fire, and C's flow to D */
cbuffer Blend : register(b1, space3)
{
	float4 frame_c;
	float4 frame_c_box;
	float4 frame_d;
	float4 frame_d_box;
	float4 fire_c;
	float4 fire_c_box;
	float4 fire_d;
	float4 fire_d_box;
	float4 flow_c;
	float4 flow_c_box;
	/* x how far from frame C toward frame D, y how much of the second moment shows */
	float4 blend;
};
#endif

/* Recolours the fire with the ramp. The fire's brightness divided by the brightest fire gives a place from 0 to 1,
 * which picks a colour between the stops. The fire keeps its brightness. */
float3 sixway_fire_ramp(float3 fire)
{
	static const float3 lum = float3(0.2126, 0.7152, 0.0722);
	float l = dot(fire, lum);
	if (l <= 0.0)
		return fire;
	float x = saturate(l * fire_ramp.y);
	int stops = (int)fire_ramp.x;
	float3 c = fire_ramp_stops[0].rgb;
	[loop] for (int k = 1; k < stops; ++k) {
		float4 a = fire_ramp_stops[k - 1], b = fire_ramp_stops[k];
		if (x >= a.a)
			c = lerp(a.rgb, b.rgb, saturate((x - a.a) / max(b.a - a.a, 1e-6)));
	}
	return c * (l / max(dot(c, lum), 1e-6));
}

struct PSIn
{
	float4 position : SV_Position;
	float2 picture : TEXCOORD0;
	float3 world : TEXCOORD1;
	nointerpolation float3 ambient_px : TEXCOORD2;
	nointerpolation float3 ambient_nx : TEXCOORD3;
	nointerpolation float3 ambient_py : TEXCOORD4;
	nointerpolation float3 ambient_ny : TEXCOORD5;
	nointerpolation float3 ambient_pz : TEXCOORD6;
	nointerpolation float3 ambient_nz : TEXCOORD7;
};

struct PSOut
{
	float4 color : SV_Target0;
	float4 opacity : SV_Target1;
};

/* A frame's shape map at q (the share from +Z, the opacity, the smoke's start and end): read first, to skip the other
 * maps where nothing shows. No opacity outside its crop. */
float4 read_shape(float4 frame, float4 box, float2 q, float2 gx, float2 gy, bool inside)
{
	if (!inside)
		return SIXWAY_EMPTY_SHAPE;
	return g_shape.SampleGrad(s_shape, sixway_page_uv(frame, box, q, timing.z), gx, gy);
}

/* A frame's fire at q, from its own crop: none outside it, or without one. */
float3 read_fire(float4 fire_frame, float4 fire_box, float2 q, float2 gx, float2 gy)
{
	if (!sixway_in_frame(fire_frame, fire_box, q))
		return 0.0;
	return g_fire.SampleGrad(s_fire, sixway_page_uv(fire_frame, fire_box, q, timing.z), gx, gy).rgb;
}
/* The rest of a frame's maps at q, with its shape map and its fire, already read. */
SixwayMaps read_frame(float4 frame, float4 box, float2 q, float2 gx, float2 gy, bool inside, float4 shape, float3 fire)
{
	if (!inside)
		return sixway_zero();
	float3 uv = sixway_page_uv(frame, box, q, timing.z);
	float3 light = g_light.SampleGrad(s_light, uv, gx, gy).rgb;
	float4 shares = g_shares.SampleGrad(s_shares, uv, gx, gy);
	return sixway_maps_of(shares, shape, light, fire);
}

PSOut main(PSIn i)
{
	float2 q = i.picture * timing.y;
	float2 dqx = ddx(q), dqy = ddy(q);
	float s = timing.x;
	float2 motion = sixway_flow(g_flow, s_flow, q);
	float2 gx = dqx * timing.z, gy = dqy * timing.z;
	/* Where nothing shows, stop early: outside the frames' crops, then where none has smoke or fire. */
	SixwayAt at = sixway_at(q, motion);
#ifdef SIXWAY_LOOP
	float s2 = blend.x, w = blend.y;
	SixwayAt at2 = sixway_at_of(q, sixway_flow_of(g_flow, s_flow, q, flow_c, flow_c_box), s2, frame_c, frame_c_box,
	                            frame_d, frame_d_box);
	if (!at.in_a && !at.in_b && !at2.in_a && !at2.in_b)
		discard;
#else
	if (!at.in_a && !at.in_b)
		discard;
#endif
	float4 ca = read_shape(frame_a, frame_a_box, at.qa, gx, gy, at.in_a);
	float4 cb = read_shape(frame_b, frame_b_box, at.qb, gx, gy, at.in_b);
	float3 fa = read_fire(fire_a, fire_a_box, at.qa, gx, gy);
	float3 fb = s > 0.0 ? read_fire(fire_b, fire_b_box, at.qb, gx, gy) : 0.0;
	float3 fire = lerp(fa, fb, s);
	float shown = lerp(ca.y, cb.y, s);
#ifdef SIXWAY_LOOP
	float4 cc = read_shape(frame_c, frame_c_box, at2.qa, gx, gy, at2.in_a);
	float4 cd = read_shape(frame_d, frame_d_box, at2.qb, gx, gy, at2.in_b);
	float3 fc = read_fire(fire_c, fire_c_box, at2.qa, gx, gy);
	float3 fd = s2 > 0.0 ? read_fire(fire_d, fire_d_box, at2.qb, gx, gy) : 0.0;
	shown = lerp(shown, lerp(cc.y, cd.y, s2), w);
	fire = lerp(fire, lerp(fc, fd, s2), w);
#endif
	if (shown < 1.0 / 1024.0 && max(fire.r, max(fire.g, fire.b)) <= 0.0)
		discard;
	SixwayMaps ma = read_frame(frame_a, frame_a_box, at.qa, gx, gy, at.in_a, ca, fa);
	SixwayMaps m = ma;
	[branch] if (s > 0.0) {
		SixwayMaps mb = read_frame(frame_b, frame_b_box, at.qb, gx, gy, at.in_b, cb, fb);
		m = sixway_lerp(ma, mb, s);
		m.depth = sixway_depth(ma.depth, ma.opacity, mb.depth, mb.opacity);
	}
#ifdef SIXWAY_LOOP
	SixwayMaps mc = read_frame(frame_c, frame_c_box, at2.qa, gx, gy, at2.in_a, cc, fc);
	SixwayMaps m2 = mc;
	[branch] if (s2 > 0.0) {
		SixwayMaps md = read_frame(frame_d, frame_d_box, at2.qb, gx, gy, at2.in_b, cd, fd);
		m2 = sixway_lerp(mc, md, s2);
		m2.depth = sixway_depth_of(mc.depth, mc.opacity, md.depth, md.opacity, s2);
	}
	/* the two moments, each weighted by its opacity for the depth */
	float2 depth = sixway_depth_of(m.depth, m.opacity, m2.depth, m2.opacity, w);
	m = sixway_lerp(m, m2, w);
	m.depth = depth;
#endif
	SixwayCut cut = sixway_cut(i.world, m.depth, i.position.xy, g_scene_depth);
	if (cut.share <= 0.0)
		discard;
	float3 middle = cut.middle;
	float opacity = sixway_cut_opacity(m.opacity, cut.share);
	float keep = m.opacity > 1e-4 ? opacity / m.opacity : cut.share;

	/* the light on the responses */
	float3 lit = i.ambient_px * m.plus.x + i.ambient_nx * m.minus.x + i.ambient_py * m.plus.y + i.ambient_ny * m.minus.y +
	             i.ambient_pz * m.plus.z + i.ambient_nz * m.minus.z;
	lit += sun[0].rgb * m.plus.x + sun[1].rgb * m.minus.x + sun[2].rgb * m.plus.y + sun[3].rgb * m.minus.y +
	       sun[4].rgb * m.plus.z + sun[5].rgb * m.minus.z;
	/* the point lights, from the sprite's light grid at the smoke's middle */
	[branch] if (light_grid.x > 0.5) {
		float cells = light_grid.x;
		float3 local = float3(dot(middle - grid_centre.xyz, axis_right.xyz), dot(middle - grid_centre.xyz, axis_up.xyz),
		                      dot(middle - grid_centre.xyz, axis_toward.xyz)) * grid_centre.w;
		float3 c = clamp((local * 0.5 + 0.5) * cells, 0.5, cells - 0.5) + light_grid.yzw;
		float4 v[SIXWAY_GRID_TEXELS];
		[unroll] for (int k = 0; k < SIXWAY_GRID_TEXELS; ++k)
			v[k] = g_light_grid.SampleLevel(s_light_grid, (c + float3(k * cells, 0.0, 0.0)) * grid_scale.xyz, 0.0);
		/* +X, -X, +Y, -Y, +Z, -Z, three values each */
		lit += (v[0].rgb * m.plus.x + float3(v[0].a, v[1].rg) * m.minus.x + float3(v[1].ba, v[2].r) * m.plus.y +
		        v[2].gba * m.minus.y + v[3].rgb * m.plus.z + float3(v[3].a, v[4].rg) * m.minus.z) * lights.x;
	}
	float3 flame = m.fire;
	[branch] if (fire_ramp.x > 0.5)
		flame = sixway_fire_ramp(flame);
	float3 color = (flame * fire_tint.rgb + m.light * smoke_tint.rgb * lit) * keep;

	float fade = scene_fog_effect_transmittance(g_fog_volume, fog, middle) * smoke_tint.a;
	fade *= scene_effects_opacity_fade(g_opacity_volumes, g_opacity_sprites, g_opacity_particles, fog, i.position.xy * viewport.zw + viewport.xy, middle);
	PSOut o;
	o.color = float4(treatment_from_tables(color, g_grade, s_grade, g_saturation, s_saturation, treatment_weights, treatment_range,
	                                       treatment_on.x),
	                 opacity) * fade;
	o.opacity = 0.0;
	if (o.color.a > 1.0 / 255.0) {
		/* distances along the ray, in scene units */
		float3 ray = normalize(i.world - camera.xyz);
		float along = max(dot(ray, forward.xyz), 1e-3);
		o.opacity = float4(1.0 / max(max(cut.near_d, camera.w) / along, 1e-3), min(cut.far_d, cut.scene_d) / along * (1.0 / 256.0), 0.0,
		                 o.color.a);
	}
	return o;
}
