/*
 * The explosions' image (src/scene/explosions.c): six-way sprites and
 * particles, drawn nearest first, each under what's drawn ("under",
 * premultiplied), into an image that is then blended over the scene. A
 * second target is the explosion layer (scene_volume_layer.hlsli): 1 / the
 * nearest start (red, MAX), the farthest end in 256 scene units (green, MAX),
 * and the opacity (alpha, "under"). Their flipbooks are in the pool's
 * texture arrays.
 *
 * A six-way sprite, per pixel:
 *   - the two stored frames around the moment shown, each moved along the
 *     flow toward it (frame A read back along the motion, frame B forward),
 *     blended. Without flow (a loop's wrap), they're cross-faded. A sprite
 *     that fades toward a second moment reads frames C and D that way too,
 *     then blends the two moments;
 *   - the light on the smoke: for each response, the sun on it, the ambient
 *     light on it (from the vertex shader), and the sprite's point lights,
 *     read from its light grid (scene_sixway_light.comp) at the middle of
 *     the smoke along the pixel's ray. The lit grey times the pixel's colour,
 *     plus the fire, then the flipbook's colour treatment;
 *   - only the share of the smoke between the near plane and the scene's
 *     depth counts, the smoke being taken as even between its start and its
 *     end (the depth maps): a hull inside the smoke, or the camera, cuts it;
 *   - the sprite's look: smoke tint, fire colour ramp, fire tint and
 *     brightness, and opacity;
 *   - the fog in front of the smoke fades it, and the volume effects' smoke
 *     in front of it.
 * A particle, per pixel, the same without the depth maps or a light grid:
 * its light comes from the vertex shader, and its smoke is a slab as thick
 * as it is wide, centred on it. Its opacity and fire brightness, and its
 * look, change the result.
 *
 * Each version of the shader includes this file with the kinds it draws, so
 * that a draw doesn't pay for the registers of what it doesn't hold:
 * EXPLOSIONS_SIXWAY for six-way sprites, EXPLOSIONS_LOOP for the second
 * moment of the sprites that fade toward one, EXPLOSIONS_PARTICLES for
 * particles.
 */
#ifndef SCENE_EXPLOSIONS_FRAG_HLSLI
#define SCENE_EXPLOSIONS_FRAG_HLSLI

#include "scene_treatment_tables.hlsli"
#include "scene_sixway_maps.hlsli"
#include "scene_sixway_light.hlsli"
#include "scene_sixway.hlsli"
#include "scene_volume_layer.hlsli"
#include "scene_particles_data.hlsli"
#include "scene_particles_frag.hlsli"

/* the pool's pages */
Texture2DArray<float4> g_responses_a : register(t0, space2);
Texture2DArray<float4> g_responses_b : register(t1, space2);
Texture2DArray<float4> g_fire : register(t2, space2);
Texture2DArray<float4> g_colour : register(t3, space2);
Texture2DArray<float4> g_depth_maps : register(t4, space2);
Texture2DArray<float4> g_flow : register(t5, space2);
/* the scene's depth (reverse-Z: 1 at the near plane, 0 for the sky), read
 * with Load */
Texture2D<float> g_scene_depth : register(t6, space2);
SamplerState s_responses_a : register(s0, space2);
SamplerState s_responses_b : register(s1, space2);
SamplerState s_fire : register(s2, space2);
SamplerState s_colour : register(s3, space2);
SamplerState s_depth_maps : register(s4, space2);
SamplerState s_flow : register(s5, space2);
SamplerState s_scene_depth : register(s6, space2);
/* the flipbooks' colour treatments as tables, one layer each (scene_treatment_tables.hlsli) */
Texture2DArray<float> g_grade : register(t7, space2);
Texture2DArray<float> g_saturation : register(t8, space2);
SamplerState s_grade : register(s7, space2);
SamplerState s_saturation : register(s8, space2);
/* the six-way sprites' light grids (scene_sixway_light.hlsli) */
Texture3D<float4> g_light_grid : register(t9, space2);
SamplerState s_light_grid : register(s9, space2);
/* the fog volume, storage texture 0 (AeronSceneFogVolume_Bind), and the
 * volume effects' explosion layer, storage texture 1
 * (AeronSceneVolumeFx_BindLayer) */
Texture3D<float4> g_fog_volume : register(t10, space2);
Texture2D<float4> g_volume_layer : register(t11, space2);
/* the ring's looks, the pool's flipbooks and frames, and the view's six-way sprites */
StructuredBuffer<ParticleLook> g_looks : register(t12, space2);
StructuredBuffer<ParticleFlipbook> g_flipbooks : register(t13, space2);
StructuredBuffer<ParticleFrame> g_frames : register(t14, space2);
StructuredBuffer<SixwaySprite> g_sprites : register(t15, space2);
StructuredBuffer<SixwayBlend> g_blends : register(t16, space2);

struct PSIn
{
	float4 position : SV_Position;
	float2 picture : TEXCOORD0;
	float3 world : TEXCOORD1;
	nointerpolation float4 particle : TEXCOORD2;
	nointerpolation uint4 ids : TEXCOORD3;
	nointerpolation float3 light_px : TEXCOORD4;
	nointerpolation float3 light_nx : TEXCOORD5;
	nointerpolation float3 light_py : TEXCOORD6;
	nointerpolation float3 light_ny : TEXCOORD7;
	nointerpolation float3 light_pz : TEXCOORD8;
	nointerpolation float3 light_nz : TEXCOORD9;
};

struct PSOut
{
	float4 color : SV_Target0;
	float4 layer : SV_Target1;
};

/* Recolours the fire with a ramp of `stops` stops: the fire's brightness times `inverse_peak` gives a place from 0
 * to 1, which picks a colour between the stops. The fire keeps its brightness. */
float3 fire_ramped(float3 fire, int stops, float inverse_peak, float4 ramp[8])
{
	static const float3 luminance_weights = float3(0.2126, 0.7152, 0.0722);
	float luminance = dot(fire, luminance_weights);
	if (luminance <= 0.0)
		return fire;
	float place = saturate(luminance * inverse_peak);
	float3 colour = ramp[0].rgb;
	[loop] for (int k = 1; k < stops; ++k) {
		float4 below = ramp[k - 1], above = ramp[k];
		if (place >= below.a)
			colour = lerp(below.rgb, above.rgb, saturate((place - below.a) / max(above.a - below.a, 1e-6)));
	}
	return colour * (luminance / max(dot(colour, luminance_weights), 1e-6));
}

/* A frame's motion to the next frame at the picture's point `picture_px`, in its pixels: `flow` and `flow_box` are
 * its flow and the flow's crop, `scale` the motion a stored 1 is. */
float2 flow_at(float2 picture_px, float4 flow, float4 flow_box, float scale)
{
	if (flow.w < 0.5)
		return 0.0;
	float2 inside = clamp(picture_px * 0.25 - flow_box.xy, 0.5, flow_box.zw - 0.5);
	float2 stored = g_flow.SampleLevel(s_flow, float3((flow.xy + inside) * pages.y, flow.z), 0.0).rg;
	return (stored * 2.0 - 1.0) * scale;
}

/* A frame's colour map at `picture_px` (red and blue over the luminance, the opacity): read first, to skip the
 * other maps where nothing shows. None outside its crop. */
float4 read_colour(float4 frame, float4 box, float2 picture_px, float2 gradient_x, float2 gradient_y, bool inside)
{
	if (!inside)
		return float4(0.5, 0.5, 0.0, 0.0);
	return g_colour.SampleGrad(s_colour, sixway_page_uv(frame, box, picture_px, pages.x), gradient_x, gradient_y);
}

/* A frame's fire at `picture_px`, from its own crop: none outside it, or without one. */
float3 read_fire(float4 fire_frame, float4 fire_box, float2 picture_px, float2 gradient_x, float2 gradient_y)
{
	if (!sixway_in_frame(fire_frame, fire_box, picture_px))
		return 0.0;
	return g_fire.SampleGrad(s_fire, sixway_page_uv(fire_frame, fire_box, picture_px, pages.x), gradient_x, gradient_y)
	    .rgb;
}

/* The rest of a frame's maps at `picture_px`, with its colour map and its fire, already read; the depth maps only
 * `with_depth`. */
SixwayMaps read_frame(float4 frame, float4 box, float2 picture_px, float2 gradient_x, float2 gradient_y, bool inside,
                      float4 colour, float3 fire, bool with_depth)
{
	if (!inside)
		return sixway_zero();
	float3 uv = sixway_page_uv(frame, box, picture_px, pages.x);
	float3 a = g_responses_a.SampleGrad(s_responses_a, uv, gradient_x, gradient_y).rgb;
	float3 b = g_responses_b.SampleGrad(s_responses_b, uv, gradient_x, gradient_y).rgb;
	SixwayMaps maps;
	maps.plus = float3(a.x, a.z, b.y);
	maps.minus = float3(a.y, b.x, b.z);
	maps.fire = fire;
	maps.colour = colour.rg * 2.0;
	maps.opacity = colour.b;
	maps.depth = with_depth ? g_depth_maps.SampleGrad(s_depth_maps, uv, gradient_x, gradient_y).rg * 2.0 - 1.0 : 0.0;
	return maps;
}

/* Two frames' start and end (-1 to 1) blended, `s` of the way from the first, weighted by their opacities, so an
 * empty frame doesn't pull the smoke to the middle. */
float2 depth_between(float2 depth_a, float opacity_a, float2 depth_b, float opacity_b, float s)
{
	float weight_a = opacity_a * (1.0 - s), weight_b = opacity_b * s;
	return weight_a + weight_b > 0.0 ? (depth_a * weight_a + depth_b * weight_b) / (weight_a + weight_b)
	                                 : lerp(depth_a, depth_b, s);
}

/* The scene's view depth at the pixel. */
float scene_depth_at(float2 position)
{
	int2 pixel = (int2)position + (int2)viewport.xy;
	float scene_z = g_scene_depth.Load(int3(pixel, 0));
	return scene_z > 0.0 ? camera.w / scene_z : 1e30;
}

/* The layer's value for smoke from view depth `near_d` to `far_d` along the pixel's ray from `world`, cut at
 * `scene_d`, with opacity `alpha`: distances along the ray. */
float4 layer_of(float3 world, float near_d, float far_d, float scene_d, float alpha)
{
	if (alpha <= 1.0 / 255.0)
		return 0.0;
	float3 ray = normalize(world - camera.xyz);
	float along = max(dot(ray, forward.xyz), 1e-3);
	return float4(1.0 / max(max(near_d, camera.w) / along, 1e-3), min(far_d, scene_d) / along * (1.0 / 256.0), 0.0, alpha);
}

#ifdef EXPLOSIONS_SIXWAY
PSOut shade_sixway(PSIn i)
{
	uint sprite = i.ids.y;
#define SPRITE g_sprites[sprite]
	float2 picture_px = i.picture * SPRITE.timing.y;
	float2 gradient_x = ddx(picture_px) * pages.x, gradient_y = ddy(picture_px) * pages.x;
	float s = SPRITE.timing.x;
	float2 motion = flow_at(picture_px, SPRITE.flow, SPRITE.flow_box, SPRITE.scales.x);
	/* Where nothing shows, stop early: outside the frames' crops, then where none has smoke or fire. */
	SixwayAt at = sixway_at_of(picture_px, motion, s, SPRITE.frame_a, SPRITE.frame_a_box, SPRITE.frame_b, SPRITE.frame_b_box);
#ifdef EXPLOSIONS_LOOP
	const bool blending = SPRITE.treatment_on.z > 0.5;
#else
	const bool blending = false;
#endif
	SixwayAt at2 = (SixwayAt)0;
	float s2 = 0.0, weight = 0.0;
#ifdef EXPLOSIONS_LOOP
	if (blending) {
		s2 = g_blends[sprite].blend.x, weight = g_blends[sprite].blend.y;
		float2 motion2 = flow_at(picture_px, g_blends[sprite].flow_c, g_blends[sprite].flow_c_box, SPRITE.scales.x);
		at2 = sixway_at_of(picture_px, motion2, s2, g_blends[sprite].frame_c, g_blends[sprite].frame_c_box,
		                   g_blends[sprite].frame_d, g_blends[sprite].frame_d_box);
	}
#endif
	if (!at.in_a && !at.in_b && !at2.in_a && !at2.in_b)
		discard;
	float4 colour_a = read_colour(SPRITE.frame_a, SPRITE.frame_a_box, at.qa, gradient_x, gradient_y, at.in_a);
	float4 colour_b = read_colour(SPRITE.frame_b, SPRITE.frame_b_box, at.qb, gradient_x, gradient_y, at.in_b);
	float3 fire_a = read_fire(SPRITE.fire_a, SPRITE.fire_a_box, at.qa, gradient_x, gradient_y);
	float3 fire_b = s > 0.0 ? read_fire(SPRITE.fire_b, SPRITE.fire_b_box, at.qb, gradient_x, gradient_y) : 0.0;
	float3 fire = lerp(fire_a, fire_b, s);
	float shown = lerp(colour_a.b, colour_b.b, s);
#ifdef EXPLOSIONS_LOOP
	float4 colour_c = 0.0, colour_d = 0.0;
	float3 fire_c = 0.0, fire_d = 0.0;
	[branch] if (blending) {
		SixwayBlend second = g_blends[sprite];
		colour_c = read_colour(second.frame_c, second.frame_c_box, at2.qa, gradient_x, gradient_y, at2.in_a);
		colour_d = read_colour(second.frame_d, second.frame_d_box, at2.qb, gradient_x, gradient_y, at2.in_b);
		fire_c = read_fire(second.fire_c, second.fire_c_box, at2.qa, gradient_x, gradient_y);
		fire_d = s2 > 0.0 ? read_fire(second.fire_d, second.fire_d_box, at2.qb, gradient_x, gradient_y) : 0.0;
		shown = lerp(shown, lerp(colour_c.b, colour_d.b, s2), weight);
		fire = lerp(fire, lerp(fire_c, fire_d, s2), weight);
	}
#endif
	if (shown < 1.0 / 1024.0 && max(fire.r, max(fire.g, fire.b)) <= 0.0)
		discard;
	SixwayMaps maps_a = read_frame(SPRITE.frame_a, SPRITE.frame_a_box, at.qa, gradient_x, gradient_y, at.in_a, colour_a,
	                               fire_a, true);
	SixwayMaps maps = maps_a;
	[branch] if (s > 0.0) {
		SixwayMaps maps_b = read_frame(SPRITE.frame_b, SPRITE.frame_b_box, at.qb, gradient_x, gradient_y, at.in_b,
		                               colour_b, fire_b, true);
		maps = sixway_lerp(maps_a, maps_b, s);
		maps.depth = depth_between(maps_a.depth, maps_a.opacity, maps_b.depth, maps_b.opacity, s);
	}
#ifdef EXPLOSIONS_LOOP
	[branch] if (blending) {
		SixwayBlend second = g_blends[sprite];
		SixwayMaps maps_c = read_frame(second.frame_c, second.frame_c_box, at2.qa, gradient_x, gradient_y, at2.in_a,
		                               colour_c, fire_c, true);
		SixwayMaps maps2 = maps_c;
		[branch] if (s2 > 0.0) {
			SixwayMaps maps_d = read_frame(second.frame_d, second.frame_d_box, at2.qb, gradient_x, gradient_y, at2.in_b,
			                               colour_d, fire_d, true);
			maps2 = sixway_lerp(maps_c, maps_d, s2);
			maps2.depth = depth_between(maps_c.depth, maps_c.opacity, maps_d.depth, maps_d.opacity, s2);
		}
		/* the two moments, each weighted by its opacity for the depth */
		float2 depth = depth_between(maps.depth, maps.opacity, maps2.depth, maps2.opacity, weight);
		maps = sixway_lerp(maps, maps2, weight);
		maps.depth = depth;
	}
#endif

	/* the smoke along the ray, between its start and its end, cut by the near plane and the scene's depth */
	float3 start = i.world + SPRITE.axis_toward.xyz * (maps.depth.x * SPRITE.scales.y);
	float3 end = i.world + SPRITE.axis_toward.xyz * (maps.depth.y * SPRITE.scales.y);
	float3 middle = 0.5 * (start + end);
	float depth_start = dot(start - camera.xyz, forward.xyz), depth_end = dot(end - camera.xyz, forward.xyz);
	float near_d = min(depth_start, depth_end), far_d = max(depth_start, depth_end);
	float scene_d = scene_depth_at(i.position.xy);
	float slab = max(far_d - near_d, 1e-3 * max(abs(near_d), 1e-3));
	float share = saturate((scene_d - near_d) / slab) - saturate((camera.w - near_d) / slab);
	if (share <= 0.0)
		discard;
	float opacity = sixway_cut_opacity(maps.opacity, share);
	float keep = maps.opacity > 1e-4 ? opacity / maps.opacity : share;

	/* the light on the responses */
	float3 lit = i.light_px * maps.plus.x + i.light_nx * maps.minus.x + i.light_py * maps.plus.y +
	             i.light_ny * maps.minus.y + i.light_pz * maps.plus.z + i.light_nz * maps.minus.z;
	lit += SPRITE.sun[0].rgb * maps.plus.x + SPRITE.sun[1].rgb * maps.minus.x + SPRITE.sun[2].rgb * maps.plus.y +
	       SPRITE.sun[3].rgb * maps.minus.y + SPRITE.sun[4].rgb * maps.plus.z + SPRITE.sun[5].rgb * maps.minus.z;
	/* the point lights, from the sprite's light grid at the smoke's middle */
	float4 light_grid = SPRITE.light_grid;
	[branch] if (light_grid.x > 0.5) {
		float cells = light_grid.x;
		float4 grid_centre = SPRITE.grid_centre;
		float3 local = float3(dot(middle - grid_centre.xyz, SPRITE.axis_right.xyz),
		                      dot(middle - grid_centre.xyz, SPRITE.axis_up.xyz),
		                      dot(middle - grid_centre.xyz, SPRITE.axis_toward.xyz)) *
		               grid_centre.w;
		float3 cell = clamp((local * 0.5 + 0.5) * cells, 0.5, cells - 0.5) + light_grid.yzw;
		float3 grid_scale = SPRITE.grid_scale.xyz;
		float4 v[SIXWAY_GRID_TEXELS];
		[unroll] for (int k = 0; k < SIXWAY_GRID_TEXELS; ++k)
			v[k] = g_light_grid.SampleLevel(s_light_grid, (cell + float3(k * cells, 0.0, 0.0)) * grid_scale, 0.0);
		/* +X, -X, +Y, -Y, +Z, -Z, three values each */
		lit += (v[0].rgb * maps.plus.x + float3(v[0].a, v[1].rg) * maps.minus.x + float3(v[1].ba, v[2].r) * maps.plus.y +
		        v[2].gba * maps.minus.y + v[3].rgb * maps.plus.z + float3(v[3].a, v[4].rg) * maps.minus.z) *
		       SPRITE.lights.x;
	}
	float3 flame = maps.fire;
	float4 fire_ramp = SPRITE.fire_ramp;
	[branch] if (fire_ramp.x > 0.5)
		flame = fire_ramped(flame, (int)fire_ramp.x, fire_ramp.y, SPRITE.fire_ramp_stops);
	float4 smoke_tint = SPRITE.smoke_tint;
	float3 color = (flame * SPRITE.fire_tint.rgb + sixway_colour(maps.colour) * smoke_tint.rgb * lit) * keep;
	float4 treatment_on = SPRITE.treatment_on;
	color = treatment_from_table_arrays(color, g_grade, s_grade, g_saturation, s_saturation, treatment_on.y,
	                                    SPRITE.treatment_weights, SPRITE.treatment_range, treatment_on.x);
	float fade = scene_fog_effect_transmittance(g_fog_volume, fog, middle) * smoke_tint.a;
	fade *= scene_volume_layer_fade(g_volume_layer, fog, i.position.xy + viewport.xy, middle);
	PSOut o;
	o.color = float4(color, opacity) * fade;
	o.layer = layer_of(i.world, near_d, far_d, scene_d, o.color.a);
	return o;
#undef SPRITE
}
#endif

#ifdef EXPLOSIONS_PARTICLES
PSOut shade_particle(PSIn i)
{
	ParticleLook look = g_looks[i.ids.w];
	ParticleFlipbook flipbook = g_flipbooks[look.info.x];
	ParticleFrame frame_a = g_frames[i.ids.y], frame_b = g_frames[i.ids.z];
	float2 picture_px = i.picture * (float)flipbook.frames.z;
	float2 gradient_x = ddx(picture_px) * pages.x, gradient_y = ddy(picture_px) * pages.x;
	float toward_b = i.particle.x;
	/* frame A's motion to frame B, as the six-way sprites read it */
	float2 motion = (i.ids.x & 2u) != 0u ? flow_at(picture_px, frame_a.flow, frame_a.flow_box, flipbook.values.x) : 0.0;
	SixwayAt reads = sixway_at_of(picture_px, motion, toward_b, frame_a.crop, frame_a.box, frame_b.crop, frame_b.box);
	if (!reads.in_a && !reads.in_b)
		discard;
	float4 colour_a = read_colour(frame_a.crop, frame_a.box, reads.qa, gradient_x, gradient_y, reads.in_a);
	float4 colour_b = read_colour(frame_b.crop, frame_b.box, reads.qb, gradient_x, gradient_y, reads.in_b);
	float3 fire_a = read_fire(frame_a.fire, frame_a.fire_box, reads.qa, gradient_x, gradient_y);
	float3 fire_b = toward_b > 0.0 ? read_fire(frame_b.fire, frame_b.fire_box, reads.qb, gradient_x, gradient_y) : 0.0;
	float brightest_fire = max(max(fire_a.r, max(fire_a.g, fire_a.b)), max(fire_b.r, max(fire_b.g, fire_b.b)));
	if (lerp(colour_a.b, colour_b.b, toward_b) < 1.0 / 1024.0 && brightest_fire <= 0.0)
		discard;
	SixwayMaps maps = read_frame(frame_a.crop, frame_a.box, reads.qa, gradient_x, gradient_y, reads.in_a, colour_a,
	                             fire_a, false);
	[branch] if (toward_b > 0.0)
		maps = sixway_lerp(maps,
		                   read_frame(frame_b.crop, frame_b.box, reads.qb, gradient_x, gradient_y, reads.in_b, colour_b,
		                              fire_b, false),
		                   toward_b);

	/* the slab: as thick as the particle is wide, centred on it along the view */
	float depth = dot(i.world - camera.xyz, forward.xyz);
	float half_width = i.particle.w;
	float near_d = depth - half_width, far_d = depth + half_width, slab = max(2.0 * half_width, 1e-3);
	float scene_d = scene_depth_at(i.position.xy);
	float share = saturate((scene_d - near_d) / slab) - saturate((camera.w - near_d) / slab);
	if (share <= 0.0)
		discard;
	float opacity = sixway_cut_opacity(maps.opacity, share);
	float keep = maps.opacity > 1e-4 ? opacity / maps.opacity : share;

	float3 lit = i.light_px * maps.plus.x + i.light_nx * maps.minus.x + i.light_py * maps.plus.y +
	             i.light_ny * maps.minus.y + i.light_pz * maps.plus.z + i.light_nz * maps.minus.z;
	float3 flame = maps.fire;
	[branch] if (look.fire_tint.w > 0.5)
		flame = fire_ramped(flame, (int)look.fire_tint.w, look.loop.w, look.ramp);
	float3 color =
		(flame * look.fire_tint.rgb * i.particle.z + sixway_colour(maps.colour) * look.smoke_tint.rgb * lit) * keep;
	float4 weights = float4(flipbook.treatment_weights.xyz, flipbook.values.z * pages.z);
	color = treatment_from_table_arrays(color, g_grade, s_grade, g_saturation, s_saturation, (float)flipbook.frames.w,
	                                    weights, flipbook.treatment_range, flipbook.values.y);
	float fade = scene_effect_transmittance(g_fog_volume, g_volume_layer, fog, i.world, i.position.xy + viewport.xy) *
	             i.particle.y * look.smoke_tint.a;
	PSOut o;
	o.color = float4(color, opacity) * fade;
	o.layer = layer_of(i.world, near_d, far_d, scene_d, o.color.a);
	return o;
}

#endif

PSOut main(PSIn i)
{
#if defined(EXPLOSIONS_SIXWAY) && defined(EXPLOSIONS_PARTICLES)
	if ((i.ids.x & 1u) != 0u)
		return shade_sixway(i);
	return shade_particle(i);
#elif defined(EXPLOSIONS_SIXWAY)
	return shade_sixway(i);
#else
	return shade_particle(i);
#endif
}

#endif
