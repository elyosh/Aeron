/*
 * The march of one volume effect (src/scene/volume_effect.c), at a reduced
 * resolution, inside the explosion's scissor. The output has premultiplied
 * alpha and is blended over the other explosions already drawn ("over").
 *
 * The march walks the bricks of one level, picked from the explosion's size
 * on screen (scene_volume_bricks.hlsli). An empty brick is crossed in one
 * jump, past every brick its distance guarantees empty. An occupied brick is
 * stepped through, every step reading the density and temperature, and in a
 * brick with flames, where there is smoke, the flames. Thin bricks take
 * longer steps (see thin). The steps keep an even spacing across bricks. The
 * march stops once nearly opaque, and at the scene's depth: the nearest
 * depth of the render pixels this pixel covers.
 *
 * At the finest level, the density is read from the BC4 atlas and the
 * temperature from the next level's brick around the current one.
 *
 * The explosion's colour then gets its asset's colour treatment
 * (scene_volume_treatment.hlsli), which puts it in the scene's values. The
 * fog in front of the explosion fades the result, as it fades the other
 * blended effects (scene_fog_effect_transmittance): what is behind it is
 * already in fog, so both its light and its opacity keep the fog's
 * transmittance, here at each ray's point nearest the explosion's centre.
 * The fade comes after the treatment, whose brightness curve would bend it.
 *
 * A second target, the explosion layer, tells what is drawn after the
 * explosions how much smoke is in front of it (scene_volume_layer.hlsli).
 * Each explosion's smoke along the ray is taken as a uniform slab with the
 * same mean depth and spread as its optical depth, from `start` to `end`.
 * The optical depth is added up per brick, at the brick's middle. The
 * tracking costs about 0.04 ms on a close explosion, whether it's done per
 * step, per brick, or as only a start and an end; the version with three
 * sums took the march from 72 to 81 registers.
 * The layer keeps, over all explosions, 1 / the nearest start (red, MAX
 * blending), the farthest end (green, MAX, in 256 scene units), and the
 * opacity (alpha, "over", as the march's own). 0 everywhere is no smoke, the
 * target's clear value.
 */
#include "scene_volume_bricks.hlsli"
#include "scene_fog.hlsli"
#include "scene_volume_treatment.hlsli"

Texture3D<float2> g_density_temp : register(t0, space2);
Texture3D<float> g_flames : register(t1, space2);
Texture3D<float4> g_index : register(t2, space2);
Texture3D<float4> g_flame_index : register(t3, space2);
Texture3D<float4> g_light : register(t4, space2);
Texture2D<float4> g_tables : register(t5, space2);
Texture2D<float4> g_light_lut : register(t6, space2);
Texture3D<float> g_density_fine : register(t7, space2);
/* the scene's nearest depth over the render pixels of each march pixel
 * (reverse-Z: 1 at the near plane, 0 for the sky; scene_volume_coarse_depth),
 * or of each coarse march pixel; read with Load */
Texture2D<float> g_depth : register(t8, space2);
/* the fog volume, storage texture 0, after the nine sampled textures
 * (AeronSceneFogVolume_Bind) */
Texture3D<float4> g_fog_volume : register(t9, space2);
/* storage texture 1: the march's image after the batches before this
 * explosion's (volume_effect.c, MAX_BATCHES); its opacity is what they hide,
 * read with Load when occlusion.x is 1 */
Texture2D<float4> g_occlusion : register(t10, space2);
SamplerState g_density_temp_sampler : register(s0, space2);
SamplerState g_flames_sampler : register(s1, space2);
SamplerState g_index_sampler : register(s2, space2);
SamplerState g_flame_index_sampler : register(s3, space2);
SamplerState g_light_sampler : register(s4, space2);
SamplerState g_tables_sampler : register(s5, space2);
SamplerState g_lut_sampler : register(s6, space2);
SamplerState g_density_fine_sampler : register(s7, space2);
SamplerState g_depth_sampler : register(s8, space2);

/* The most bricks (jumps and occupied bricks) and density steps per pixel. */
#define MAX_ITERATIONS 1024
#define MAX_STEPS 4096

/* VolumeMarchUniforms in volume_effect.c. */
cbuffer March : register(b0, space3)
{
	/* The camera in texture coordinates (the domain is 0..1). */
	float4 camera_tex;
	/* A pixel's ray, in the volume's axes (the simulation grid's x, y, z, in
	 * metres): forward + ndc.x * right + ndc.y * up, one unit of view depth
	 * long. */
	float4 ray_forward;
	float4 ray_right;
	float4 ray_up;
	/* x 2 / the march target's width, y 2 / its height, z g_depth's pixels
	 * per march pixel along each axis, w the depth's near plane over the
	 * explosion's scale (metres of the simulation per unit of view depth,
	 * times the depth value). */
	float4 viewport;
	/* xy g_depth's first pixel for this march, zw its size. */
	float4 depth_rect;
	/* The box of this frame's density, in texture coordinates. */
	float4 density_min;
	float4 density_max;
	/* x the step in metres, y the extinction per unit of stored density and
	 * metre, z texture units per metre, w the largest optical depth in
	 * g_light_lut. */
	float4 march;
	/* The level: x voxels per axis, y bricks per axis, z its first texel in
	 * g_index along u (the frame's region included), w a brick's size in
	 * metres. */
	float4 level;
	/* xyz 1 / the size in texels of the atlas this level's density and
	 * temperature are in (the BC5 one, or at the finest level the BC4 one). */
	float4 atlas;
	/* xyz 1 / the flames atlas's size in texels. */
	float4 flame_atlas;
	/* xyz 1 / the BC5 atlas's size, for the temperature at the finest level. */
	float4 temp_atlas;
	/* The direction toward the sun, in the volume's axes. */
	float4 to_light;
	/* The position in the light atlas of texture coordinates p:
	 * (dot(p, light_x), dot(p, light_y), dot(p, light_z)) + light_origin. It
	 * puts the faces of the density's box on the centres of the outer cells
	 * of this explosion's grid, so filtering never reads the next grid. */
	float4 light_origin;
	float4 light_x;
	float4 light_y;
	float4 light_z;
	/* xyz 1 / g_index's size in texels, w the frame's first texel in it
	 * along w. */
	float4 index_scale;
	/* x the optical depth a step may reach at a brick's densest point before
	 * steps get longer: a brick whose densest point stays under it with a
	 * step of 2 or 4 is marched with that step (0: always the base step). z
	 * the width of the sample offsets, in voxels (0: none, at most 1); see
	 * main. w the stored density times w is the albedo table's density
	 * coordinate. */
	float4 thin;
	/* The frame's rows in g_tables (24) and g_light_lut (32): x 1 / g_tables'
	 * height, y its first row; z 1 / g_light_lut's height, w its first row. */
	float4 tables;
	/* At the finest level, the next level, which holds the temperature: x its
	 * voxels per axis, y its bricks per axis, z its first texel in g_index
	 * along u minus this level's; w 1 when this is the finest level. A brick
	 * of this level lies inside one brick of the next, so one index read per
	 * brick finds it. */
	float4 temp_level;
	/* rgb the sunlight on the smoke, relative to the light it was fitted
	 * under (the sun's colour times smoke_lighting). */
	float4 light_scale;
	/* For the fog, in the scene's space: the camera, a pixel's ray as
	 * world_forward + ndc.x * world_right + ndc.y * world_up, and the
	 * explosion's centre. */
	float4 world_camera;
	float4 world_forward;
	float4 world_right;
	float4 world_up;
	float4 world_centre;
	/* x the scene units per metre of the simulation, for the layer's
	 * distances */
	float4 layer;
	/* x 1 when g_occlusion holds the explosions drawn before; y the share of
	 * the pixel under which a ray stops (OCCLUSION_CUT) */
	float4 occlusion;
	/* zero without fog */
	SceneFog fog;
};

struct MarchOut
{
	float4 color : SV_Target0;
	float4 layer : SV_Target1;
};

/* The nearest scene depth over the g_depth pixels this march pixel covers
 * (one: g_depth already has the nearest over its render pixels), as the ray's
 * length in metres of the simulation; a very large value where they all show
 * the sky. */
float scene_distance(float2 position, float ray_length)
{
	int block = (int)viewport.z;
	int2 first = (int2)depth_rect.xy + (int2)floor(position) * block;
	int2 last = (int2)depth_rect.zw - 1;
	float nearest = 0.0;
	for (int y = 0; y < block; ++y)
		for (int x = 0; x < block; ++x)
			nearest = max(nearest, g_depth.Load(int3(min(first + int2(x, y), last), 0)));
	return nearest > 0.0 ? viewport.w / nearest * ray_length : 1e30;
}

MarchOut main(float4 position : SV_Position)
{
	float2 ndc = float2(position.x * viewport.x - 1.0, 1.0 - position.y * viewport.y);
	float3 ray = ray_forward.xyz + ndc.x * ray_right.xyz + ndc.y * ray_up.xyz;
	float ray_length = length(ray);
	float3 dir = ray / ray_length;
	/* The ray in texture coordinates, with t in metres; the texture's axes
	 * are the volume's z, y, x. */
	float3 ro = camera_tex.xyz;
	float3 rd = dir.zyx * march.z;
	float3 inv_rd = 1.0 / rd;

	float3 ta = (density_min.xyz - ro) * inv_rd;
	float3 tb = (density_max.xyz - ro) * inv_rd;
	/* What the explosions in front let through: a ray stops when that, times
	 * what its own smoke lets through, is under occlusion.y. Smaller than the
	 * 2% a ray stops at in its own smoke: bright young fire behind another
	 * explosion's dark smoke still showed at 2%. */
	float in_front = 1.0;
	if (occlusion.x > 0.5) {
		in_front = 1.0 - g_occlusion.Load(int3((int2)position.xy, 0)).a;
		if (in_front < occlusion.y)
			discard;
	}
	float3 tmin = min(ta, tb);
	float3 tmax = max(ta, tb);
	float t_near = max(max(tmin.x, tmin.y), max(tmin.z, 0.0));
	float t_far = min(min(tmax.x, tmax.y), tmax.z);
	if (t_far <= t_near)
		discard;
	t_far = min(t_far, scene_distance(position.xy, ray_length));
	if (t_far <= t_near)
		discard;

	float dt = march.x;
	float k = march.y;
	float n = level.x;
	float nb = level.y;
	float brick_m = level.w;
	float lut_v = ((dot(dir, to_light.xyz) * 0.5 + 0.5) * 31.0 + 0.5 + tables.w) * tables.z;
	float inv_tau_max = 1.0 / march.w;
	float albedo_scale = thin.w > 0.0 ? thin.w : 1.0;

	float jitter = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715))));
	float t = t_near + jitter * dt;
	/* Trilinear filtering has a kink at every voxel layer, which shows as
	 * lines where a ray runs along the layers. Along those axes only
	 * (crossing a layer every 10 voxels or less), each step's sample moves by
	 * an offset within thin.z voxels, spread evenly over the steps from a
	 * start per pixel: along the ray they average the kinks out, as a
	 * smoother filter would. At most half a voxel each way, so the brick's
	 * one-voxel border is never passed. */
	float3 offset_width = min(thin.z, 1.0) * saturate(1.0 - abs(rd * n) * 10.0);
	float3 offset_start = frac(jitter * float3(7.0, 13.0, 29.0) + float3(0.0, 0.333, 0.667));
	float transmittance = 1.0;
	float3 color = 0.0;
	/* the optical depth's moments along the ray, from t_near, for the layer */
	float m0 = 0.0, m1 = 0.0, m2 = 0.0;
	bool finest = temp_level.w > 0.5;
	float to_coarse = temp_level.x / n;

	/* Hard limits on the loops, whatever the numbers: a shader that never
	 * ends hangs the GPU. */
	int iterations = 0;
	int steps_left = MAX_STEPS;
	[loop]
	while (t < t_far && iterations < MAX_ITERATIONS && steps_left > 0) {
		++iterations;
		/* The brick just ahead of t, so a point on a face belongs to the brick
		 * the ray enters. */
		float3 pv = (ro + (t + 0.001) * rd) * n;
		int3 b = volume_brick_of(pv, nb);
		float3 index_uvw = (float3(b.x + level.z, b.y, b.z + index_scale.w) + 0.5) * index_scale.xyz;
		float4 entry = g_index.SampleLevel(g_index_sampler, index_uvw, 0) * 255.0;
		/* where the ray leaves the brick */
		float3 face = (b + step(0.0, rd)) * BRICK / n;
		float3 tt = (face - ro) * inv_rd;
		float t_exit = max(min(tt.x, min(tt.y, tt.z)), t);
		if (entry.a > 0.5) {
			/* Empty: cross the bricks its distance guarantees empty, always
			 * moving forward. */
			t = t_exit + max(entry.a - 1.0, 0.0) * brick_m + 0.01 * brick_m;
			continue;
		}
		float t_end = min(t_exit, t_far);
		if (t_end <= t) {
			/* rounding: no step fits in this brick, move on */
			t += 0.01 * brick_m;
			continue;
		}
		/* the brick's flames, if it has any, and its densest point */
		float4 flame_entry = g_flame_index.SampleLevel(g_flame_index_sampler, index_uvw, 0) * 255.0;
		bool has_flames = flame_entry.r < 254.5;
		/* Thin bricks get longer steps: 2 or 4 times the base step, when even
		 * the densest point stays under the optical depth thin.x per step.
		 * Each step's light is integrated over its length, so only detail is
		 * lost. */
		float tau_base = flame_entry.a / 255.0 * k * dt;
		float mult = tau_base * 4.0 <= thin.x ? 4.0 : tau_base * 2.0 <= thin.x ? 2.0 : 1.0;
		float dt_b = dt * mult;
		/* at the finest level, the next level's brick around this one (its
		 * index entry; occupied whenever this one is, unless its density
		 * rounds to zero, in which case the temperature reads 0) */
		int3 b1 = 0;
		float4 entry1 = float4(0.0, 0.0, 0.0, 255.0);
		if (finest) {
			b1 = volume_brick_of(pv * to_coarse, temp_level.y);
			entry1 = g_index.SampleLevel(g_index_sampler,
			                             (float3(b1.x + level.z + temp_level.z, b1.y, b1.z + index_scale.w) + 0.5) * index_scale.xyz, 0) * 255.0;
		}
		bool coarse_temp = finest && entry1.a < 0.5;
		float brick_t = t, brick_transmittance = transmittance;
		[loop]
		while (t < t_end && steps_left > 0) {
			--steps_left;
			float3 p = (ro + t * rd) * n + (frac(offset_start + (float)steps_left * 0.6180339887) - 0.5) * offset_width;
			float dens;
			float temperature = 0.0;
			[branch] if (finest) {
				dens = g_density_fine.SampleLevel(g_density_fine_sampler, volume_atlas_texel(p, b, entry.rgb) * atlas.xyz, 0);
			} else {
				float2 dt2 = g_density_temp.SampleLevel(g_density_temp_sampler, volume_atlas_texel(p, b, entry.rgb) * atlas.xyz, 0);
				dens = dt2.x;
				temperature = dt2.y;
			}
			if (dens > 0.002) {
				float flames = has_flames ? g_flames.SampleLevel(g_flames_sampler, volume_atlas_texel(p, b, flame_entry.rgb) * flame_atlas.xyz, 0) : 0.0;
				if (coarse_temp)
					temperature = g_density_temp.SampleLevel(g_density_temp_sampler, volume_atlas_texel(p * to_coarse, b1, entry1.rgb) * temp_atlas.xyz, 0).y;
				float sig = dens * k;
				/* The step's smoke, over its length; the last one ends at t_far,
				 * so a step that starts just before a hull doesn't count the
				 * smoke behind it. */
				float a = 1.0 - exp(-sig * min(dt_b, t_far - t));
				float3 uvw = ro + t * rd;
				float3 la = float3(dot(uvw, light_x.xyz), dot(uvw, light_y.xyz), dot(uvw, light_z.xyz)) + light_origin.xyz;
				float4 light = g_light.SampleLevel(g_light_sampler, la, 0);
				float tu = (temperature * 15.0 + 0.5) / 16.0;
				/* the rows: 0-7 the fire per metre, 8-15 per unit of extinction,
				 * 16-23 the albedo */
				float fr = flames * 7.0 + 0.5 + tables.y;
				float3 e_len = g_tables.SampleLevel(g_tables_sampler, float2(tu, fr * tables.x), 0).rgb;
				float3 e_den = g_tables.SampleLevel(g_tables_sampler, float2(tu, (fr + 8.0) * tables.x), 0).rgb;
				float albedo = g_tables.SampleLevel(g_tables_sampler, float2(tu, (16.5 + saturate(dens * albedo_scale) * 7.0 + tables.y) * tables.x), 0).r;
				float lut_u = (sqrt(saturate(light.a * inv_tau_max)) * 63.0 + 0.5) / 64.0;
				float3 lit = g_light_lut.SampleLevel(g_lut_sampler, float2(lut_u, lut_v), 0).rgb * light_scale.rgb;
				color += transmittance * (e_len * (a / max(sig, 1e-6)) + a * (e_den + light.rgb + albedo * lit));
				transmittance *= 1.0 - a;
			}
			t += dt_b;
		}
		/* the optical depth this brick added, at its middle, for the layer's
		 * mean and spread; the bricks are small next to an explosion */
		if (transmittance < brick_transmittance) {
			float dtau = log(brick_transmittance / transmittance);
			float tm = 0.5 * (brick_t + min(t, t_end)) - t_near;
			m0 += dtau;
			m1 += dtau * tm;
			m2 += dtau * tm * tm;
		}
		if (transmittance < 0.02 || transmittance * in_front < occlusion.y)
			break;
	}
	/* the fog in front of the explosion, at the ray's point nearest its centre */
	float3 world_dir = normalize(world_forward.xyz + ndc.x * world_right.xyz + ndc.y * world_up.xyz);
	float3 nearest = world_camera.xyz + world_dir * max(dot(world_centre.xyz - world_camera.xyz, world_dir), 0.0);
	float fade = scene_fog_effect_transmittance(g_fog_volume, fog, nearest);
	MarchOut o;
	o.color = float4(volume_treated(color), 1.0 - transmittance) * fade;
	/* the slab with the optical depth's mean and spread: a uniform slab from
	 * a to b has the mean (a + b) / 2 and the variance (b - a)^2 / 12 */
	o.layer = 0.0;
	if (m0 > 1e-4) {
		float mean = m1 / m0;
		float spread = sqrt(max(m2 / m0 - mean * mean, 0.0)) * 1.7320508;
		float start = (t_near + max(mean - spread, 0.0)) * layer.x;
		float end = (t_near + mean + spread) * layer.x;
		o.layer = float4(1.0 / max(start, 1e-3), end * (1.0 / 256.0), 0.0, o.color.a);
	}
	return o;
}
