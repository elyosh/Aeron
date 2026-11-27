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
 *     ambient light on it (from the vertex shader), plus each point light,
 *     whose share goes to the responses on its side by the squares of its
 *     direction's components. Point lights are taken at the middle of the
 *     smoke along the pixel's ray, between its start and end. The lit grey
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
#define AERON_CLUSTER_DATA_REGISTER t9
#include "scene_clustered_lights.hlsli"
#include "scene_point_light.hlsli"
#include "scene_fog.hlsli"
#include "scene_volume_treatment.hlsli"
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
/* the fog volume, storage texture 0 (AeronSceneFogVolume_Bind) */
Texture3D<float4> g_fog_volume : register(t7, space2);
StructuredBuffer<PbrPointLight> g_point_lights : register(t8, space2);

/* SixwaySpriteFS in sixway_effect.c. */
cbuffer Sprite : register(b0, space3)
{
	/* the two frames: xy the crop's first texel in its page, z the page, w 1
	 * when the frame has smoke */
	float4 frame_a;
	/* xy where the crop starts in the picture, zw its size, in pixels */
	float4 frame_a_box;
	float4 frame_b;
	float4 frame_b_box;
	/* frame A's flow to frame B: xy its first texel in its page, z the page,
	 * w 1 when there is one */
	float4 flow;
	/* xy where it starts in the picture at a quarter of the size, zw its
	 * size */
	float4 flow_box;
	/* x how far between the frames (0 frame A, 1 frame B), y the pictures'
	 * width in pixels, z 1 / the pages' size, w 1 / the flow pages' size */
	float4 timing;
	/* x the motion a stored 1 is, in the picture's pixels; y half the
	 * picture's width in scene units */
	float4 scales;
	/* the sprite's axes in world space: toward the picture's right (+X), its
	 * top (+Y) and the camera (+Z) */
	float4 axis_right;
	float4 axis_up;
	float4 axis_toward;
	/* rgb the sunlight on the responses to +X, -X, +Y, -Y, +Z, -Z */
	float4 sun[6];
	/* x what turns a point light's illuminance into the asset's units (0: no
	 * point lights) */
	float4 lights;
	/* xyz the camera, w its near plane */
	float4 camera;
	/* xyz the camera's forward direction */
	float4 forward;
	/* xy the viewport's first render pixel */
	float4 viewport;
	/* zero without fog */
	SceneFog fog;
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

/* Frame `frame` (box `box`) at the picture's point q, its level picked from
 * the gradients of q. */
SixwayMaps read_frame(float4 frame, float4 box, float2 q, float2 dqx, float2 dqy)
{
	if (frame.w < 0.5)
		return sixway_zero();
	float3 uv = sixway_page_uv(frame, box, q, timing.z);
	float2 gx = dqx * timing.z, gy = dqy * timing.z;
	float3 a = g_responses_a.SampleGrad(s_responses_a, uv, gx, gy).rgb;
	float3 b = g_responses_b.SampleGrad(s_responses_b, uv, gx, gy).rgb;
	float4 c = g_colour.SampleGrad(s_colour, uv, gx, gy);
	SixwayMaps m;
	m.plus = float3(a.x, a.z, b.y);
	m.minus = float3(a.y, b.x, b.z);
	m.fire = g_fire.SampleGrad(s_fire, uv, gx, gy).rgb;
	m.colour = c.rg * 2.0;
	m.opacity = c.b;
	m.depth = g_depth_maps.SampleGrad(s_depth_maps, uv, gx, gy).rg * 2.0 - 1.0;
	return m;
}

/* Frame A's motion to frame B at the picture's point q, in its pixels. */
float2 read_flow(float2 q)
{
	if (flow.w < 0.5)
		return 0.0;
	float2 quarter = q * 0.25;
	float2 inside = clamp(quarter - flow_box.xy, 0.5, flow_box.zw - 0.5);
	float2 v = g_flow.SampleLevel(s_flow, float3((flow.xy + inside) * timing.w, flow.z), 0.0).rg;
	return (v * 2.0 - 1.0) * scales.x;
}

#define AERON_LIGHT_KIND_SPHERE 0u
#define AERON_LIGHT_KIND_SPOT 1u
#define AERON_LIGHT_KIND_TUBE 2u

/* A point light's illuminance at p, and the direction toward it. As the
 * mesh shaders light a surface facing the light (scene_pbr_lighting.hlsli),
 * without the surface: spheres and spot lights from their centre, tubes
 * with their light spread evenly along them, toward their nearest point. */
float3 point_light_at(uint index, uint kind, float3 p, out float3 L)
{
	PbrPointLight light = g_point_lights[index];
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

/* The point lights of one kind in the pixel's range, on the responses m. */
float3 light_range(uint range, uint mask_base, uint kind, float3 p, SixwayMaps m)
{
	float3 sum = 0.0;
	uint first = range & 0xffffu;
	uint last = range >> 16u;
	if (first > last)
		return sum;
	for (uint word = first >> 5u; word <= (last >> 5u); ++word) {
		uint mask = fs_cluster_data[mask_base + word] & clustered_light_range_bits(word, first, last);
		while (mask != 0u) {
			uint index = (word << 5u) + firstbitlow(mask);
			mask &= mask - 1u;
			float3 L;
			float3 e = point_light_at(index, kind, p, L);
			float3 d = float3(dot(L, axis_right.xyz), dot(L, axis_up.xyz), dot(L, axis_toward.xyz));
			float3 response = lerp(m.minus, m.plus, step(0.0, d));
			sum += e * dot(d * d, response);
		}
	}
	return sum;
}

PSOut main(PSIn i)
{
	float2 q = i.picture * timing.y;
	float2 dqx = ddx(q), dqy = ddy(q);
	float s = timing.x;
	float2 motion = read_flow(q);
	SixwayMaps m = read_frame(frame_a, frame_a_box, q - s * motion, dqx, dqy);
	[branch] if (s > 0.0)
		m = sixway_lerp(m, read_frame(frame_b, frame_b_box, q + (1.0 - s) * motion, dqx, dqy), s);
	if (m.opacity < 1.0 / 1024.0 && max(m.fire.r, max(m.fire.g, m.fire.b)) <= 0.0)
		discard;

	/* the smoke's start, middle and end along the pixel's ray (start toward
	 * the camera), and their view depths */
	float3 start = i.world + axis_toward.xyz * (m.depth.x * scales.y);
	float3 end = i.world + axis_toward.xyz * (m.depth.y * scales.y);
	float3 middle = 0.5 * (start + end);
	float depth_a = dot(start - camera.xyz, forward.xyz);
	float depth_b = dot(end - camera.xyz, forward.xyz);
	float near_d = min(depth_a, depth_b), far_d = max(depth_a, depth_b);
	/* the scene's depth: the share of the smoke in front of it */
	int2 pixel = (int2)i.position.xy + (int2)viewport.xy;
	float scene_z = g_scene_depth.Load(int3(pixel, 0));
	float scene_d = scene_z > 0.0 ? camera.w / scene_z : 1e30;
	/* the share of the smoke between the near plane and the scene's depth: with the camera inside the smoke, what
	 * is behind it doesn't count */
	float slab = max(far_d - near_d, 1e-3 * max(abs(near_d), 1e-3));
	float share = saturate((scene_d - near_d) / slab) - saturate((camera.w - near_d) / slab);
	if (share <= 0.0)
		discard;
	float opacity = 1.0 - exp2(share * log2(max(1.0 - m.opacity, 1e-6)));
	float keep = m.opacity > 1e-4 ? opacity / m.opacity : share;

	/* the light on the responses */
	float3 lit = i.ambient_px * m.plus.x + i.ambient_nx * m.minus.x + i.ambient_py * m.plus.y + i.ambient_ny * m.minus.y +
	             i.ambient_pz * m.plus.z + i.ambient_nz * m.minus.z;
	lit += sun[0].rgb * m.plus.x + sun[1].rgb * m.minus.x + sun[2].rgb * m.plus.y + sun[3].rgb * m.minus.y +
	       sun[4].rgb * m.plus.z + sun[5].rgb * m.minus.z;
	[branch] if (lights.x > 0.0 && fs_cluster_point_count > 0u) {
		uint3 ranges;
		uint mask_base = clustered_light_fragment((float2)pixel + 0.5, middle, ranges);
		float3 points = light_range(ranges.x, mask_base, AERON_LIGHT_KIND_SPHERE, middle, m);
		points += light_range(ranges.y, mask_base, AERON_LIGHT_KIND_SPOT, middle, m);
		points += light_range(ranges.z, mask_base, AERON_LIGHT_KIND_TUBE, middle, m);
		lit += points * lights.x;
	}
	float3 color = (m.fire + sixway_colour(m.colour) * lit) * keep;

	float fade = scene_fog_effect_transmittance(g_fog_volume, fog, middle);
	PSOut o;
	o.color = float4(volume_treated(color), opacity) * fade;
	o.layer = 0.0;
	if (o.color.a > 1.0 / 255.0) {
		/* distances along the ray, in scene units */
		float3 ray = normalize(i.world - camera.xyz);
		float along = max(dot(ray, forward.xyz), 1e-3);
		o.layer = float4(1.0 / max(max(near_d, camera.w) / along, 1e-3), min(far_d, scene_d) / along * (1.0 / 256.0), 0.0, o.color.a);
	}
	return o;
}
