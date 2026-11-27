/*
 * Six-way sprites (src/scene/sixway_effect.c), drawn from the farthest to
 * the nearest into an image of the render's size, which is then blended over
 * the scene ("over", premultiplied). A second target is the explosion layer
 * (scene_volume_layer.hlsli).
 *
 * Per pixel:
 *   - the two stored frames around the moment shown, each moved along the
 *     flow toward it (frame A read back along the motion, frame B forward),
 *     blended;
 *   - the light on the smoke: for each response, the sun on it and the
 *     ambient light on it (from the vertex shader), plus each light of the
 *     sprite's light list (picked on the CPU: its near point lights and the
 *     far ones combined), whose share goes to the responses on its side by
 *     the squares of its direction's components.
 *     Point lights are taken at the middle of the smoke along the pixel's
 *     ray, between its start and end. The lit grey
 *     times the pixel's colour, plus the fire, then the asset's colour
 *     treatment (scene_volume_treatment.hlsli), as the volume effects do;
 *   - only the share of the smoke between the near plane and the scene's
 *     depth counts, the smoke being taken as even between its start and its
 *     end: a hull inside the smoke, or the camera, cuts it;
 *   - the fog in front of the smoke fades the result, light and opacity, as
 *     for the volume effects.
 * The layer keeps 1 / the nearest start (red, MAX), the farthest end in 256
 * scene units (green, MAX), and the opacity (alpha, "over").
 */
#include "scene_point_light.hlsli"
#include "scene_treatment_tables.hlsli"
#include "scene_sixway.hlsli"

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
/* the asset's colour treatment as tables (scene_treatment_tables.hlsli) */
Texture2D<float> g_grade : register(t7, space2);
Texture2D<float> g_saturation : register(t8, space2);
SamplerState s_grade : register(s7, space2);
SamplerState s_saturation : register(s8, space2);
/* the fog volume, storage texture 0 (AeronSceneFogVolume_Bind) */
Texture3D<float4> g_fog_volume : register(t9, space2);

/* the view's point lights, storage buffer 0 */
StructuredBuffer<PbrPointLight> g_point_lights : register(t10, space2);

/* The sprite's light list (sixway_effect.c, light_list.h): its near lights as indices into g_point_lights, the
 * brightest at it, and the far ones combined into lights from one direction. */
cbuffer SpriteLights : register(b1, space3)
{
	/* x the near lights, y the combined far lights, z the first spot light, w the first tube */
	float4 light_counts;
	uint4 light_indices[2];
	/* per combined light: xyz toward it; rgb its illuminance on a surface facing it; unused */
	float4 far_lights[6];
};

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
	float4 layer : SV_Target1;
};

/* A frame's colour map at q (red and blue over the luminance, the opacity): read first, to skip the other maps
 * where nothing shows. 1 and no opacity outside its crop. */
float4 read_colour(float4 frame, float4 box, float2 q, float2 gx, float2 gy, bool inside)
{
	if (!inside)
		return float4(0.5, 0.5, 0.0, 0.0);
	return g_colour.SampleGrad(s_colour, sixway_page_uv(frame, box, q, timing.z), gx, gy);
}

/* A frame's fire at q, from its own crop: none outside it, or without one. */
float3 read_fire(float4 fire_frame, float4 fire_box, float2 q, float2 gx, float2 gy)
{
	if (!sixway_in_frame(fire_frame, fire_box, q))
		return 0.0;
	return g_fire.SampleGrad(s_fire, sixway_page_uv(fire_frame, fire_box, q, timing.z), gx, gy).rgb;
}
/* The rest of a frame's maps at q, with its colour map `c` and its fire, already read. */
SixwayMaps read_frame(float4 frame, float4 box, float2 q, float2 gx, float2 gy, bool inside, float4 c, float3 fire)
{
	if (!inside)
		return sixway_zero();
	float3 uv = sixway_page_uv(frame, box, q, timing.z);
	float3 a = g_responses_a.SampleGrad(s_responses_a, uv, gx, gy).rgb;
	float3 b = g_responses_b.SampleGrad(s_responses_b, uv, gx, gy).rgb;
	SixwayMaps m;
	m.plus = float3(a.x, a.z, b.y);
	m.minus = float3(a.y, b.x, b.z);
	m.fire = fire;
	m.colour = c.rg * 2.0;
	m.opacity = c.b;
	m.depth = g_depth_maps.SampleGrad(s_depth_maps, uv, gx, gy).rg * 2.0 - 1.0;
	return m;
}

#define AERON_LIGHT_KIND_SPHERE 0u
#define AERON_LIGHT_KIND_SPOT 1u
#define AERON_LIGHT_KIND_TUBE 2u

/* A point light's illuminance at p, and the direction toward it. As the
 * mesh shaders light a surface facing the light (scene_pbr_lighting.hlsli),
 * without the surface: spheres and spot lights from their centre, tubes
 * with their light spread evenly along them, toward their nearest point. */
float3 point_light_at(PbrPointLight light, uint kind, float3 p, out float3 L)
{
	float3 to_centre = light.position_range.xyz - p;
	float source_r = abs(light.color.w);
	float3 to_near = to_centre;
	float inv_d2 = 0.0;
	if (kind == AERON_LIGHT_KIND_TUBE) {
		/* s runs along the axis from the point of its line nearest p, at
		 * distance h: the integral of 1 / (h^2 + s^2) is atan(s / h) / h */
		float half_len = light.half_axis.w;
		float3 u = light.half_axis.xyz * light.direction.w;
		float t0 = -dot(to_centre, u);
		to_near = to_centre + u * clamp(t0, -half_len, half_len);
		float3 perp = to_centre + u * t0;
		float h = sqrt(dot(perp, perp) + source_r * source_r);
		inv_d2 = (atan((half_len - t0) / h) - atan((-half_len - t0) / h)) / h * (0.5 * light.direction.w);
	}
	float d2 = dot(to_near, to_near);
	float q2 = d2 * light.position_range.w;
	L = to_near * rsqrt(max(d2, 1e-6));
	if (!(q2 < 1.0))
		return 0.0;
	if (kind != AERON_LIGHT_KIND_TUBE) {
		float near_d = max(sqrt(d2), source_r);
		inv_d2 = 1.0 / (near_d * near_d);
	}
	float e = (1.0 - q2 * q2) * inv_d2;
	if (kind == AERON_LIGHT_KIND_SPOT) {
		float cone = saturate(-dot(light.direction.xyz, L) * light.direction.w + light.half_axis.x);
		e *= cone * cone;
	} else if (light.color.w < 0.0) {
		e *= saturate(-dot(light.direction.xyz, L));
	}
	return light.color.rgb * e;
}

/* Light of illuminance e from direction L (toward it, world space) on the responses m: its share goes to the
 * responses on its side, by the squares of its direction's components. */
float3 light_on(float3 e, float3 L, SixwayMaps m)
{
	float3 d = float3(dot(L, axis_right.xyz), dot(L, axis_up.xyz), dot(L, axis_toward.xyz));
	return e * dot(d * d, lerp(m.minus, m.plus, step(0.0, d)));
}

/* The sprite's point lights at p, on the responses m. */
float3 point_lights_on(float3 p, SixwayMaps m)
{
	float3 sum = 0.0;
	uint n = min((uint)light_counts.x, 8u);
	uint spot_start = (uint)light_counts.z, tube_start = (uint)light_counts.w;
	for (uint k = 0; k < n; ++k) {
		uint index = light_indices[k >> 2][k & 3];
		uint kind = index >= tube_start ? AERON_LIGHT_KIND_TUBE : index >= spot_start ? AERON_LIGHT_KIND_SPOT : AERON_LIGHT_KIND_SPHERE;
		float3 L;
		float3 e = point_light_at(g_point_lights[index], kind, p, L);
		sum += light_on(e, L, m);
	}
	uint far_n = min((uint)light_counts.y, 2u);
	for (uint f = 0; f < far_n; ++f)
		sum += light_on(far_lights[f * 3 + 1].rgb, far_lights[f * 3].xyz, m);
	return sum;
}

PSOut main(PSIn i)
{
	float2 q = i.picture * timing.y;
	float2 dqx = ddx(q), dqy = ddy(q);
	float s = timing.x;
	float2 motion = sixway_flow(g_flow, s_flow, q);
	float2 gx = dqx * timing.z, gy = dqy * timing.z;
	/* Where nothing shows, stop early: outside both frames' crops, then where neither has smoke nor fire. */
	SixwayAt at = sixway_at(q, motion);
	if (!at.in_a && !at.in_b)
		discard;
	float4 ca = read_colour(frame_a, frame_a_box, at.qa, gx, gy, at.in_a);
	float4 cb = read_colour(frame_b, frame_b_box, at.qb, gx, gy, at.in_b);
	float3 fa = read_fire(fire_a, fire_a_box, at.qa, gx, gy);
	float3 fb = s > 0.0 ? read_fire(fire_b, fire_b_box, at.qb, gx, gy) : 0.0;
	float3 fire = lerp(fa, fb, s);
	if (lerp(ca.b, cb.b, s) < 1.0 / 1024.0 && max(fire.r, max(fire.g, fire.b)) <= 0.0)
		discard;
	SixwayMaps ma = read_frame(frame_a, frame_a_box, at.qa, gx, gy, at.in_a, ca, fa);
	SixwayMaps m = ma;
	[branch] if (s > 0.0) {
		SixwayMaps mb = read_frame(frame_b, frame_b_box, at.qb, gx, gy, at.in_b, cb, fb);
		m = sixway_lerp(ma, mb, s);
		m.depth = sixway_depth(ma.depth, ma.opacity, mb.depth, mb.opacity);
	}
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
	[branch] if (light_counts.x + light_counts.y > 0.5)
		lit += point_lights_on(middle, m) * lights.x;
	float3 color = (m.fire + sixway_colour(m.colour) * lit) * keep;

	float fade = scene_fog_effect_transmittance(g_fog_volume, fog, middle);
	PSOut o;
	o.color = float4(treatment_from_tables(color, g_grade, s_grade, g_saturation, s_saturation, treatment_weights, treatment_range,
	                                       treatment_on.x),
	                 opacity) * fade;
	o.layer = 0.0;
	if (o.color.a > 1.0 / 255.0) {
		/* distances along the ray, in scene units */
		float3 ray = normalize(i.world - camera.xyz);
		float along = max(dot(ray, forward.xyz), 1e-3);
		o.layer = float4(1.0 / max(max(cut.near_d, camera.w) / along, 1e-3), min(cut.far_d, cut.scene_d) / along * (1.0 / 256.0), 0.0,
		                 o.color.a);
	}
	return o;
}
