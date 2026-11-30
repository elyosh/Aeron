/*
 * Particles (src/scene/particles.c), drawn in any order with weighted
 * blended order-independent transparency, into two images that
 * scene_particles_composite.frag blends over the scene:
 *   - the sum of each particle's colour (premultiplied) and opacity, times
 *     its weight: the nearer, the more it counts, between 1/8 and 8;
 *   - the share of the light behind that the particles hide:
 *     1 − the product of (1 − opacity).
 * The composite's colour is the weighted mean colour times that share.
 *
 * Per pixel, as the six-way sprites (scene_sixway_frag_impl.hlsli), but
 * without the depth maps:
 *   - the two stored frames around the moment shown, each moved along A's
 *     flow toward it, or cross-faded without it, blended;
 *   - the light on each response, from the vertex shader, times the
 *     pixel's colour, plus the fire, then the flipbook's colour treatment;
 *   - the smoke is a slab as thick as the particle is wide, centred on it:
 *     only the share in front of the scene's depth, and past the near
 *     plane, counts;
 *   - the particle's opacity and fire brightness, and the look's tints,
 *     fire ramp and opacity;
 *   - faded by the fog and the explosions' smoke in front of it (the
 *     explosion layer).
 * Fire with no smoke counts as a 1/256 opacity, so that its colour keeps
 * its weight in the mean.
 */
#include "scene_treatment_tables.hlsli"
#include "scene_sixway_maps.hlsli"
#include "scene_volume_layer.hlsli"
#include "scene_particles_frag.hlsli"

Texture2DArray<float4> g_responses_a : register(t0, space2);
Texture2DArray<float4> g_responses_b : register(t1, space2);
Texture2DArray<float4> g_fire : register(t2, space2);
Texture2DArray<float4> g_colour : register(t3, space2);
Texture2DArray<float4> g_flow : register(t4, space2);
/* the scene's depth (reverse-Z: 1 at the near plane, 0 for the sky), read
 * with Load */
Texture2D<float> g_scene_depth : register(t5, space2);
SamplerState s_responses_a : register(s0, space2);
SamplerState s_responses_b : register(s1, space2);
SamplerState s_fire : register(s2, space2);
SamplerState s_colour : register(s3, space2);
SamplerState s_flow : register(s4, space2);
SamplerState s_scene_depth : register(s5, space2);
/* the flipbook's colour treatment as tables (scene_treatment_tables.hlsli) */
Texture2D<float> g_grade : register(t6, space2);
Texture2D<float> g_saturation : register(t7, space2);
SamplerState s_grade : register(s6, space2);
SamplerState s_saturation : register(s7, space2);
/* the fog volume, storage texture 0 (AeronSceneFogVolume_Bind), and the
 * explosion layer, storage texture 1 (AeronSceneVolumeFx_BindLayer) */
Texture3D<float4> g_fog_volume : register(t8, space2);
Texture2D<float4> g_volume_layer : register(t9, space2);

struct PSIn
{
	float4 position : SV_Position;
	float2 picture : TEXCOORD0;
	float3 world : TEXCOORD1;
	nointerpolation float4 particle : TEXCOORD2;
	nointerpolation float4 frame_a : TEXCOORD3;
	nointerpolation float4 frame_a_box : TEXCOORD4;
	nointerpolation float4 frame_b : TEXCOORD5;
	nointerpolation float4 frame_b_box : TEXCOORD6;
	nointerpolation float4 fire_a : TEXCOORD7;
	nointerpolation float4 fire_a_box : TEXCOORD8;
	nointerpolation float4 fire_b : TEXCOORD9;
	nointerpolation float4 fire_b_box : TEXCOORD10;
	nointerpolation float4 flow : TEXCOORD11;
	nointerpolation float4 flow_box : TEXCOORD12;
	nointerpolation float3 light_px : TEXCOORD13;
	nointerpolation float3 light_nx : TEXCOORD14;
	nointerpolation float3 light_py : TEXCOORD15;
	nointerpolation float3 light_ny : TEXCOORD16;
	nointerpolation float3 light_pz : TEXCOORD17;
	nointerpolation float3 light_nz : TEXCOORD18;
};

struct PSOut
{
	float4 sums : SV_Target0;
	float hidden : SV_Target1;
};

/* Recolours the fire with the look's ramp, as scene_sixway_frag_impl.hlsli does. */
float3 fire_ramped(float3 fire)
{
	static const float3 luminance_weights = float3(0.2126, 0.7152, 0.0722);
	float luminance = dot(fire, luminance_weights);
	if (luminance <= 0.0)
		return fire;
	float place = saturate(luminance * fire_ramp.y);
	int stops = (int)fire_ramp.x;
	float3 colour = fire_ramp_stops[0].rgb;
	[loop] for (int k = 1; k < stops; ++k) {
		float4 below = fire_ramp_stops[k - 1], above = fire_ramp_stops[k];
		if (place >= below.a)
			colour = lerp(below.rgb, above.rgb, saturate((place - below.a) / max(above.a - below.a, 1e-6)));
	}
	return colour * (luminance / max(dot(colour, luminance_weights), 1e-6));
}

/* A frame's colour map at `picture_px` (red and blue over the luminance, the opacity); none outside its crop. */
float4 read_colour(float4 frame, float4 box, float2 picture_px, float2 gradient_x, float2 gradient_y, bool inside)
{
	if (!inside)
		return float4(0.5, 0.5, 0.0, 0.0);
	return g_colour.SampleGrad(s_colour, sixway_page_uv(frame, box, picture_px, timing.y), gradient_x, gradient_y);
}

/* A frame's fire at `picture_px`, from its own crop: none outside it, or without one. */
float3 read_fire(float4 fire_frame, float4 fire_box, float2 picture_px, float2 gradient_x, float2 gradient_y)
{
	if (!sixway_in_frame(fire_frame, fire_box, picture_px))
		return 0.0;
	return g_fire.SampleGrad(s_fire, sixway_page_uv(fire_frame, fire_box, picture_px, timing.y), gradient_x, gradient_y)
	    .rgb;
}

/* A frame's responses at `picture_px`, with its colour map and its fire, already read. */
SixwayMaps read_frame(float4 frame, float4 box, float2 picture_px, float2 gradient_x, float2 gradient_y, bool inside,
                      float4 colour, float3 fire)
{
	if (!inside)
		return sixway_zero();
	float3 uv = sixway_page_uv(frame, box, picture_px, timing.y);
	float3 a = g_responses_a.SampleGrad(s_responses_a, uv, gradient_x, gradient_y).rgb;
	float3 b = g_responses_b.SampleGrad(s_responses_b, uv, gradient_x, gradient_y).rgb;
	SixwayMaps maps;
	maps.plus = float3(a.x, a.z, b.y);
	maps.minus = float3(a.y, b.x, b.z);
	maps.fire = fire;
	maps.colour = colour.rg * 2.0;
	maps.opacity = colour.b;
	maps.depth = 0.0;
	return maps;
}

PSOut main(PSIn i)
{
	float2 picture_px = i.picture * timing.x;
	float2 gradient_x = ddx(picture_px) * timing.y, gradient_y = ddy(picture_px) * timing.y;
	float toward_b = i.particle.x;
	/* frame A's motion to frame B, as the six-way sprites read it */
	float2 motion = 0.0;
	if (i.flow.w > 0.5) {
		float2 inside = clamp(picture_px * 0.25 - i.flow_box.xy, 0.5, i.flow_box.zw - 0.5);
		float2 stored = g_flow.SampleLevel(s_flow, float3((i.flow.xy + inside) * timing.z, i.flow.z), 0.0).rg;
		motion = (stored * 2.0 - 1.0) * timing.w;
	}
	SixwayAt reads = sixway_at_of(picture_px, motion, toward_b, i.frame_a, i.frame_a_box, i.frame_b, i.frame_b_box);
	if (!reads.in_a && !reads.in_b)
		discard;
	float4 colour_a = read_colour(i.frame_a, i.frame_a_box, reads.qa, gradient_x, gradient_y, reads.in_a);
	float4 colour_b = read_colour(i.frame_b, i.frame_b_box, reads.qb, gradient_x, gradient_y, reads.in_b);
	float3 fire_a = read_fire(i.fire_a, i.fire_a_box, reads.qa, gradient_x, gradient_y);
	float3 fire_b = toward_b > 0.0 ? read_fire(i.fire_b, i.fire_b_box, reads.qb, gradient_x, gradient_y) : 0.0;
	float brightest_fire = max(max(fire_a.r, max(fire_a.g, fire_a.b)), max(fire_b.r, max(fire_b.g, fire_b.b)));
	if (lerp(colour_a.b, colour_b.b, toward_b) < 1.0 / 1024.0 && brightest_fire <= 0.0)
		discard;
	SixwayMaps maps = read_frame(i.frame_a, i.frame_a_box, reads.qa, gradient_x, gradient_y, reads.in_a, colour_a, fire_a);
	[branch] if (toward_b > 0.0)
		maps = sixway_lerp(maps, read_frame(i.frame_b, i.frame_b_box, reads.qb, gradient_x, gradient_y, reads.in_b,
		                                    colour_b, fire_b),
		                   toward_b);

	/* the slab: as thick as the particle is wide, centred on it along the view */
	float depth = dot(i.world - camera.xyz, forward.xyz);
	float half_width = i.particle.w;
	float slab_start = depth - half_width, slab = max(2.0 * half_width, 1e-3);
	int2 pixel = (int2)i.position.xy + (int2)viewport.xy;
	float scene_z = g_scene_depth.Load(int3(pixel, 0));
	float scene_depth = scene_z > 0.0 ? camera.w / scene_z : 1e30;
	float share = saturate((scene_depth - slab_start) / slab) - saturate((camera.w - slab_start) / slab);
	if (share <= 0.0)
		discard;
	float opacity = sixway_cut_opacity(maps.opacity, share);
	float keep = maps.opacity > 1e-4 ? opacity / maps.opacity : share;

	float3 lit = i.light_px * maps.plus.x + i.light_nx * maps.minus.x + i.light_py * maps.plus.y +
	             i.light_ny * maps.minus.y + i.light_pz * maps.plus.z + i.light_nz * maps.minus.z;
	float3 flame = maps.fire;
	[branch] if (fire_ramp.x > 0.5)
		flame = fire_ramped(flame);
	float3 color = (flame * fire_tint.rgb * i.particle.z + sixway_colour(maps.colour) * smoke_tint.rgb * lit) * keep;
	color = treatment_from_tables(color, g_grade, s_grade, g_saturation, s_saturation, treatment_weights, treatment_range,
	                              treatment_on.x);
	float fade = scene_effect_transmittance(g_fog_volume, g_volume_layer, fog, i.world, i.position.xy + viewport.xy) *
	             i.particle.y * smoke_tint.a;
	color *= fade;
	float alpha = max(opacity * fade, min(max(color.r, max(color.g, color.b)), 1.0) / 256.0);
	if (alpha <= 0.0)
		discard;
	float weight = clamp(forward.w / max(depth, 1e-3), 0.125, 8.0);
	PSOut o;
	o.sums = float4(color, alpha) * weight;
	o.hidden = alpha;
	return o;
}
