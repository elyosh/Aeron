/*
 * Six-way sprites (src/scene/sixway_effect.c), drawn from the nearest to the
 * farthest into an image of the render's size, each under what's drawn
 * ("under", premultiplied), which is then blended over the scene. A second
 * target is the explosion layer (scene_volume_layer.hlsli). The nearest,
 * when much magnified, are drawn at a fraction of the resolution first, then
 * again here only along the edges of what's in front of them.
 *
 * Per pixel:
 *   - the two stored frames around the moment shown, each moved along the
 *     flow toward it (frame A read back along the motion, frame B forward),
 *     blended;
 *   - the light on the smoke: for each response, the sun on it, the
 *     ambient light on it (from the vertex shader), and the sprite's point
 *     lights on it, read from its light grid (scene_sixway_light.comp) at
 *     the middle of the smoke along the pixel's ray, between its start and
 *     end. The lit grey
 *     times the pixel's colour, plus the fire, then the asset's colour
 *     treatment (scene_volume_treatment.hlsli), as the volume effects do;
 *   - only the share of the smoke between the near plane and the scene's
 *     depth counts, the smoke being taken as even between its start and its
 *     end: a hull inside the smoke, or the camera, cuts it;
 *   - the fog in front of the smoke fades the result, light and opacity, as
 *     for the volume effects.
 * The layer keeps 1 / the nearest start (red, MAX), the farthest end in 256
 * scene units (green, MAX), and the opacity (alpha, "under").
 */
#include "scene_sixway_light.hlsli"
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
/* the frame's light grids (scene_sixway_light.hlsli) */
Texture3D<float4> g_light_grid : register(t9, space2);
SamplerState s_light_grid : register(s9, space2);
/* the fog volume, storage texture 0 (AeronSceneFogVolume_Bind) */
Texture3D<float4> g_fog_volume : register(t10, space2);
/* the coarse drawing's edges, storage texture 1 (scene_volume_upsample.frag): alpha 0 where the sprites drawn coarse
 * are drawn again at full resolution */
Texture2D<float4> g_edges : register(t11, space2);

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

PSOut main(PSIn i)
{
	float2 q = i.picture * timing.y;
	float2 dqx = ddx(q), dqy = ddy(q);
	/* a sprite drawn coarse, again at full resolution: only on the marked edges */
	if (viewport.z > 0.5 && g_edges.Load(int3((int2)i.position.xy, 0)).a > 0.5)
		discard;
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
	/* the point lights, from the sprite's light grid at the smoke's middle */
	[branch] if (light_grid.x > 0.5) {
		float3 local = float3(dot(middle - grid_centre.xyz, axis_right.xyz), dot(middle - grid_centre.xyz, axis_up.xyz),
		                      dot(middle - grid_centre.xyz, axis_toward.xyz)) * grid_centre.w;
		float3 c = clamp((local * 0.5 + 0.5) * SIXWAY_GRID, 0.5, SIXWAY_GRID - 0.5);
		float3 scale = 1.0 / float3(SIXWAY_GRID * SIXWAY_GRID_TEXELS, SIXWAY_GRID, light_grid.z);
		float4 v[SIXWAY_GRID_TEXELS];
		[unroll] for (int k = 0; k < SIXWAY_GRID_TEXELS; ++k)
			v[k] = g_light_grid.SampleLevel(s_light_grid, (c + float3(k * SIXWAY_GRID, 0.0, light_grid.y)) * scale, 0.0);
		/* +X, -X, +Y, -Y, +Z, -Z, three values each */
		lit += (v[0].rgb * m.plus.x + float3(v[0].a, v[1].rg) * m.minus.x + float3(v[1].ba, v[2].r) * m.plus.y +
		        v[2].gba * m.minus.y + v[3].rgb * m.plus.z + float3(v[3].a, v[4].rg) * m.minus.z) * lights.x;
	}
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
