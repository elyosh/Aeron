/*
 * The particles (src/scene/particles.c): a ring's particles, sorted farthest
 * first, each drawn over what's drawn ("over", premultiplied), into the
 * effects' shared colour target, over the sprites. A second target is the
 * particles' opacity target (scene_effects_opacity.hlsli):
 * 1 / the nearest start (red, MAX), the farthest end in 256 scene units
 * (green, MAX), and the opacity (alpha, "under"). Their flipbooks are in the
 * pool's texture arrays.
 *
 * Per pixel of a six-way look:
 *   - the two stored frames around the moment shown, each moved along the
 *     flow toward it (frame A read back along the motion, frame B forward)
 *     when the look asks for it, blended;
 *   - the light on the smoke, from the vertex shader: for each side, the
 *     light from it, weighted by its share. That times the light map, plus
 *     the fire, then the flipbook's colour treatment;
 *   - the look: smoke tint, fire colour ramp, fire tint, opacity; and the
 *     particle's own opacity and fire brightness.
 * A flat look's particle shows its picture, premultiplied, times its colour
 * and opacity, as bright as the scene's other unlit images. It isn't lit, and
 * has no fire, flow or colour treatment.
 *
 * For both, the smoke is a slab as thick as the particle is wide, centred on
 * it, taken as even between its start and its end: only its share between
 * the near plane and the scene's depth counts. The fog in front of it fades
 * it, and the effects in front of it: the volume effects' and the sprites'
 * opacity targets.
 *
 * Define PARTICLE_KINDS before including it: the kinds of look that the
 * pool has. Only a pool with both kinds needs the branch on the kind, which
 * costs a little even where it isn't taken.
 */
#define PARTICLE_KINDS_SIXWAY 1
#define PARTICLE_KINDS_FLAT 2
#define PARTICLE_KINDS_BOTH 3

#include "scene_treatment_tables.hlsli"
#include "scene_sixway_maps.hlsli"
#include "scene_effects_opacity.hlsli"
#include "scene_particles_data.hlsli"
#include "scene_particles_frag.hlsli"

/* the pool's arrays */
Texture2DArray<float4> g_light : register(t0, space2);
Texture2DArray<float4> g_shares : register(t1, space2);
Texture2DArray<float4> g_fire : register(t2, space2);
Texture2DArray<float4> g_shape : register(t3, space2);
Texture2DArray<float4> g_flow : register(t4, space2);
/* the scene's depth */
Texture2D<float> g_scene_depth : register(t5, space2);
SamplerState s_light : register(s0, space2);
SamplerState s_shares : register(s1, space2);
SamplerState s_fire : register(s2, space2);
SamplerState s_shape : register(s3, space2);
SamplerState s_flow : register(s4, space2);
SamplerState s_scene_depth : register(s5, space2);
/* the colour treatments' tables, a layer for each flipbook */
Texture2DArray<float> g_grade : register(t6, space2);
Texture2DArray<float> g_saturation : register(t7, space2);
SamplerState s_grade : register(s6, space2);
SamplerState s_saturation : register(s7, space2);
/* the flat flipbooks' pages */
Texture2DArray<float4> g_flat : register(t8, space2);
SamplerState s_flat : register(s8, space2);
/* storage textures: the fog volume, and the effects' opacity targets (AeronSceneEffects_BindOpacity): while the
 * particles draw, the volume effects' and the sprites' */
Texture3D<float4> g_fog_volume : register(t9, space2);
Texture2D<float4> g_opacity_volumes : register(t10, space2);
Texture2D<float4> g_opacity_sprites : register(t11, space2);
Texture2D<float4> g_opacity_particles : register(t12, space2);
/* storage buffers */
StructuredBuffer<ParticleLook> g_looks : register(t13, space2);
StructuredBuffer<ParticleFlipbook> g_flipbooks : register(t14, space2);
StructuredBuffer<ParticleFrame> g_frames : register(t15, space2);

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
	float4 opacity : SV_Target1;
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

/* A frame's shape map at `picture_px` (the share from +Z, the opacity, the smoke's start and end): read first, to
 * skip the other maps where nothing shows. No opacity outside its crop. */
float4 read_shape(float4 frame, float4 box, float2 picture_px, float2 gradient_x, float2 gradient_y, bool inside)
{
	if (!inside)
		return SIXWAY_EMPTY_SHAPE;
	return g_shape.SampleGrad(s_shape, sixway_page_uv(frame, box, picture_px, pages.x), gradient_x, gradient_y);
}

/* A frame's fire at `picture_px`, from its own crop: none outside it, or without one. */
float3 read_fire(float4 fire_frame, float4 fire_box, float2 picture_px, float2 gradient_x, float2 gradient_y)
{
	if (!sixway_in_frame(fire_frame, fire_box, picture_px))
		return 0.0;
	return g_fire.SampleGrad(s_fire, sixway_page_uv(fire_frame, fire_box, picture_px, pages.x), gradient_x, gradient_y)
	    .rgb;
}

/* The rest of a frame's maps at `picture_px`, with its shape map and its fire, already read. */
SixwayMaps read_frame(float4 frame, float4 box, float2 picture_px, float2 gradient_x, float2 gradient_y, bool inside,
                      float4 shape, float3 fire)
{
	if (!inside)
		return sixway_zero();
	float3 uv = sixway_page_uv(frame, box, picture_px, pages.x);
	float3 light = g_light.SampleGrad(s_light, uv, gradient_x, gradient_y).rgb;
	float4 shares = g_shares.SampleGrad(s_shares, uv, gradient_x, gradient_y);
	return sixway_maps_of(shares, shape, light, fire);
}

/* The scene's view depth at the pixel. */
float scene_depth_at(float2 position)
{
	int2 pixel = (int2)position + (int2)viewport.xy;
	float scene_z = g_scene_depth.Load(int3(pixel, 0));
	return scene_z > 0.0 ? camera.w / scene_z : 1e30;
}

/* The opacity target's value for smoke from view depth `near_d` to `far_d` along the pixel's ray from `world`, cut at
 * `scene_d`, with opacity `alpha`: distances along the ray. */
float4 opacity_of(float3 world, float near_d, float far_d, float scene_d, float alpha)
{
	if (alpha <= 1.0 / 255.0)
		return 0.0;
	float3 ray = normalize(world - camera.xyz);
	float along = max(dot(ray, forward.xyz), 1e-3);
	return float4(1.0 / max(max(near_d, camera.w) / along, 1e-3), min(far_d, scene_d) / along * (1.0 / 256.0), 0.0, alpha);
}

/* A flat picture at `picture` (0 to 1 from its top left): frame `frame`'s crop in the flat array, at the mip level
 * of its texels' size on screen, no lower than its page's last level. `picture_dx` and `picture_dy` are the
 * picture's derivatives across the screen. */
float4 read_flat(ParticleFrame frame, float2 picture, float2 picture_dx, float2 picture_dy)
{
	float2 texel = frame.crop.xy + clamp(picture * frame.box.zw, 0.5, frame.box.zw - 0.5);
	float footprint = max(length(picture_dx * frame.box.zw), length(picture_dy * frame.box.zw));
	float level = clamp(log2(max(footprint, 1e-6)), 0.0, frame.crop.w - 1.0);
	return g_flat.SampleLevel(s_flat, float3(texel * pages.w, frame.crop.z), level);
}

/* The view depths of the slab of a particle as wide as `half_width` around `world`, and the share of it between the
 * near plane and the scene's depth at the pixel. */
struct ParticleSlab
{
	float near_d, far_d, scene_d, share;
};

ParticleSlab slab_at(float3 world, float half_width, float2 position)
{
	ParticleSlab slab;
	float depth = dot(world - camera.xyz, forward.xyz);
	slab.near_d = depth - half_width;
	slab.far_d = depth + half_width;
	float thick = max(2.0 * half_width, 1e-3);
	slab.scene_d = scene_depth_at(position);
	slab.share = saturate((slab.scene_d - slab.near_d) / thick) - saturate((camera.w - slab.near_d) / thick);
	return slab;
}

/* What a particle's picture gives at the pixel, before the fog and the explosion smoke in front of it: its colour,
 * premultiplied, and its opacity, both cut to the share of its slab. */
struct ParticleShade
{
	float3 color;
	float opacity;
	ParticleSlab slab;
};

/* The pixel's slab, after the picture's own tests: none in front of the scene discards the pixel. */
ParticleSlab slab_or_discard(PSIn i)
{
	ParticleSlab slab = slab_at(i.world, i.particle.w, i.position.xy);
	if (slab.share <= 0.0)
		discard;
	return slab;
}

/* A flat look's particle: its picture, premultiplied, times its colour. */
ParticleShade flat_shade(PSIn i, float2 picture_dx, float2 picture_dy)
{
	float4 picture = read_flat(g_frames[i.ids.y], i.picture, picture_dx, picture_dy);
	if (picture.a < 1.0 / 1024.0 && max(picture.r, max(picture.g, picture.b)) <= 0.0)
		discard;
	ParticleShade shade;
	shade.slab = slab_or_discard(i);
	shade.opacity = sixway_cut_opacity(picture.a, shade.slab.share);
	float keep = picture.a > 1e-4 ? shade.opacity / picture.a : shade.slab.share;
	shade.color = picture.rgb * i.light_px * (keep * viewport.z);
	return shade;
}

/* A six-way look's particle: its frames, lit, with its fire, its look and its flipbook's colour treatment. */
ParticleShade sixway_shade(PSIn i, ParticleLook look, float2 picture_dx, float2 picture_dy)
{
	ParticleFlipbook flipbook = g_flipbooks[look.info.x];
	ParticleFrame frame_a = g_frames[i.ids.y], frame_b = g_frames[i.ids.z];
	float2 picture_px = i.picture * (float)flipbook.frames.z;
	float2 gradient_x = picture_dx * ((float)flipbook.frames.z * pages.x);
	float2 gradient_y = picture_dy * ((float)flipbook.frames.z * pages.x);
	float toward_b = i.particle.x;
	/* frame A's motion to frame B, as the six-way sprites read it */
	float2 motion = (i.ids.x & 2u) != 0u ? flow_at(picture_px, frame_a.flow, frame_a.flow_box, flipbook.values.x) : 0.0;
	SixwayAt reads = sixway_at_of(picture_px, motion, toward_b, frame_a.crop, frame_a.box, frame_b.crop, frame_b.box);
	if (!reads.in_a && !reads.in_b)
		discard;
	float4 shape_a = read_shape(frame_a.crop, frame_a.box, reads.qa, gradient_x, gradient_y, reads.in_a);
	float4 shape_b = read_shape(frame_b.crop, frame_b.box, reads.qb, gradient_x, gradient_y, reads.in_b);
	float3 fire_a = read_fire(frame_a.fire, frame_a.fire_box, reads.qa, gradient_x, gradient_y);
	float3 fire_b = toward_b > 0.0 ? read_fire(frame_b.fire, frame_b.fire_box, reads.qb, gradient_x, gradient_y) : 0.0;
	float brightest_fire = max(max(fire_a.r, max(fire_a.g, fire_a.b)), max(fire_b.r, max(fire_b.g, fire_b.b)));
	if (lerp(shape_a.y, shape_b.y, toward_b) < 1.0 / 1024.0 && brightest_fire <= 0.0)
		discard;
	SixwayMaps maps = read_frame(frame_a.crop, frame_a.box, reads.qa, gradient_x, gradient_y, reads.in_a, shape_a,
	                             fire_a);
	[branch] if (toward_b > 0.0)
		maps = sixway_lerp(maps,
		                   read_frame(frame_b.crop, frame_b.box, reads.qb, gradient_x, gradient_y, reads.in_b, shape_b,
		                              fire_b),
		                   toward_b);
	ParticleShade shade;
	shade.slab = slab_or_discard(i);
	shade.opacity = sixway_cut_opacity(maps.opacity, shade.slab.share);
	float keep = maps.opacity > 1e-4 ? shade.opacity / maps.opacity : shade.slab.share;
	float3 lit = i.light_px * maps.plus.x + i.light_nx * maps.minus.x + i.light_py * maps.plus.y +
	             i.light_ny * maps.minus.y + i.light_pz * maps.plus.z + i.light_nz * maps.minus.z;
	float3 flame = maps.fire;
	[branch] if (look.fire_tint.w > 0.5)
		flame = fire_ramped(flame, (int)look.fire_tint.w, look.loop.w, look.ramp);
	float3 color =
		(flame * look.fire_tint.rgb * i.particle.z + maps.light * look.smoke_tint.rgb * lit) * keep;
	float4 weights = float4(flipbook.treatment_weights.xyz, flipbook.values.z * pages.z);
	shade.color = treatment_from_table_arrays(color, g_grade, s_grade, g_saturation, s_saturation,
	                                          (float)flipbook.frames.w, weights, flipbook.treatment_range,
	                                          flipbook.values.y);
	return shade;
}

PSOut main(PSIn i)
{
	/* the derivatives first, which both kinds of look use, so that none is taken inside the branch on the kind */
	float2 picture_dx = ddx(i.picture), picture_dy = ddy(i.picture);
	ParticleLook look = g_looks[i.ids.w];
	ParticleShade shade;
#if PARTICLE_KINDS == PARTICLE_KINDS_BOTH
	[branch] if (particle_look_flat(look))
		shade = flat_shade(i, picture_dx, picture_dy);
	else
		shade = sixway_shade(i, look, picture_dx, picture_dy);
#elif PARTICLE_KINDS == PARTICLE_KINDS_FLAT
	shade = flat_shade(i, picture_dx, picture_dy);
#else
	shade = sixway_shade(i, look, picture_dx, picture_dy);
#endif
	float fade = scene_effect_transmittance(g_fog_volume, g_opacity_volumes, g_opacity_sprites, g_opacity_particles, fog, i.world, i.position.xy + viewport.xy) *
	             i.particle.y * look.smoke_tint.a;
	PSOut o;
	o.color = float4(shade.color, shade.opacity) * fade;
	o.opacity = opacity_of(i.world, shade.slab.near_d, shade.slab.far_d, shade.slab.scene_d, o.color.a);
	return o;
}
