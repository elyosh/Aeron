/*
 * The march of one volume effect along one pixel's ray (src/scene/volume_effect.c), at a reduced resolution, shared
 * by the fragment march (scene_volume_march.frag, one explosion per draw) and the compute march
 * (scene_volume_march.comp, every explosion of a pixel, the nearest first). The result has premultiplied alpha and
 * goes under the explosions already drawn.
 *
 * The march walks the bricks of one level, picked from the explosion's size
 * on screen (scene_volume_bricks.hlsli). An empty brick is crossed in one
 * jump, as far past it as the index says no sample can read smoke. An
 * occupied brick is stepped through within its smoke box, every step reading
 * the density and temperature, and in a brick with flames, where there is
 * smoke, the flames. Thin bricks take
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
#ifndef SCENE_VOLUME_MARCH_HLSLI
#define SCENE_VOLUME_MARCH_HLSLI

/* The includer declares g_light, g_tables, g_light_lut and g_depth with their samplers, and defines VM_U, the
 * explosion's settings (a VolumeMarchParams, scene_volume_march_params.hlsli), the reads of the explosion's level, whose textures can differ between
 * explosions: VM_INDEX, VM_FLAME_INDEX, VM_DENSITY_FINE, VM_DENSITY_TEMP and VM_FLAMES (uvw, lod), and
 * VM_FOG_FADE(world_position), the fog's transmittance there. The settings are read where they are used, through
 * VM_U: passed as a struct, the march copied all of them, and both shaders got slower. */
#include "scene_volume_bricks.hlsli"
#include "scene_volume_march_params.hlsli"
#include "scene_volume_treatment.hlsli"

/* The most bricks (jumps and occupied bricks) and density steps per pixel. */
#define MAX_ITERATIONS 1024
#define MAX_STEPS 4096


/* The nearest scene depth over the g_depth pixels this march pixel covers
 * (one: g_depth already has the nearest over its render pixels), as the ray's
 * length in metres of the simulation; a very large value where they all show
 * the sky. */
float scene_distance(float2 position, float ray_length)
{
	int block = (int)VM_U.viewport.z;
	int2 first = (int2)VM_U.depth_rect.xy + (int2)floor(position) * block;
	int2 last = (int2)VM_U.depth_rect.zw - 1;
	float nearest = 0.0;
	for (int y = 0; y < block; ++y)
		for (int x = 0; x < block; ++x)
			nearest = max(nearest, g_depth.Load(int3(min(first + int2(x, y), last), 0)));
	return nearest > 0.0 ? VM_U.viewport.w / nearest * ray_length : 1e30;
}

/* Marches explosion VM_U along the ray of march pixel `position` (its centre), behind what lets `in_front` through.
 * Returns false when the ray misses its smoke box or the scene is in front of it; else `out_color` gets its colour
 * (premultiplied, with the colour treatment and the fog) and `out_layer` its explosion layer. */
bool volume_march(float2 position, float in_front, out float4 out_color, out float4 out_layer)
{
	out_color = 0.0;
	out_layer = 0.0;
	float2 ndc = float2(position.x * VM_U.viewport.x - 1.0, 1.0 - position.y * VM_U.viewport.y);
	float3 ray = VM_U.ray_forward.xyz + ndc.x * VM_U.ray_right.xyz + ndc.y * VM_U.ray_up.xyz;
	float ray_length = length(ray);
	float3 dir = ray / ray_length;
	/* The ray in texture coordinates, with t in metres; the texture's axes
	 * are the volume's z, y, x. */
	float3 ro = VM_U.camera_tex.xyz;
	float3 rd = dir.zyx * VM_U.march.z;
	float3 inv_rd = 1.0 / rd;

	float3 ta = (VM_U.density_min.xyz - ro) * inv_rd;
	float3 tb = (VM_U.density_max.xyz - ro) * inv_rd;
	float3 tmin = min(ta, tb);
	float3 tmax = max(ta, tb);
	float t_near = max(max(tmin.x, tmin.y), max(tmin.z, 0.0));
	float t_far = min(min(tmax.x, tmax.y), tmax.z);
	if (t_far <= t_near)
		return false;
	t_far = min(t_far, scene_distance(position.xy, ray_length));
	if (t_far <= t_near)
		return false;

	float dt = VM_U.march.x;
	float k = VM_U.march.y;
	float n = VM_U.level.x;
	float nb = VM_U.level.y;
	float lut_v = ((dot(dir, VM_U.to_light.xyz) * 0.5 + 0.5) * 31.0 + 0.5 + VM_U.tables.w) * VM_U.tables.z;
	float inv_tau_max = 1.0 / VM_U.march.w;
	float albedo_scale = VM_U.thin.w > 0.0 ? VM_U.thin.w : 1.0;

	float jitter = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715))));
	/* The ray's steps are t0 plus whole steps (dt, a voxel of this level),
	 * from a start that differs from pixel to pixel. A jump over empty space
	 * lands back on them: landing at the jump's end instead lined every
	 * ray's steps up with the bricks, and the layers of samples showed as
	 * stripes on close explosions. */
	float t0 = t_near + jitter * dt;
	float t = t0;
	/* Trilinear filtering has a kink at every voxel layer, which shows as
	 * lines where a ray runs along the layers. Along those axes only
	 * (crossing a layer every 10 voxels or less), each step's sample moves by
	 * an offset within thin.z voxels, spread evenly over the steps from a
	 * start per pixel: along the ray they average the kinks out, as a
	 * smoother filter would. At most half a voxel each way, so the brick's
	 * one-voxel border is never passed. */
	float3 offset_width = min(VM_U.thin.z, 1.0) * saturate(1.0 - abs(rd * n) * 10.0);
	float3 offset_start = frac(jitter * float3(7.0, 13.0, 29.0) + float3(0.0, 0.333, 0.667));
	float transmittance = 1.0;
	float3 color = 0.0;
	/* the optical depth's moments along the ray, from t0, for the layer */
	float m0 = 0.0, m1 = 0.0, m2 = 0.0;
	bool finest = VM_U.temp_level.w > 0.5;
	float to_coarse = VM_U.temp_level.x / n;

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
		float3 index_uvw = (float3(b.x + VM_U.level.z, b.y, b.z + VM_U.index_scale.w) + 0.5) * VM_U.index_scale.xyz;
		uint4 entry = volume_index(VM_INDEX(index_uvw, 0));
		/* where the ray leaves the brick */
		float3 face = (b + step(0.0, rd)) * BRICK / n;
		float3 tt = (face - ro) * inv_rd;
		float t_exit = max(min(tt.x, min(tt.y, tt.z)), t);
		if (!volume_index_occupied(entry)) {
			/* Empty: jump past it as many voxels as the index gives, always
			 * moving forward: from the ray's first step a tenth of a voxel
			 * past the brick, as many steps as voxels. */
			t = t0 + (ceil((t_exit - t0) / dt + 0.1) + max((float)entry.a - 1.0, 0.0)) * dt;
			continue;
		}
		float t_end = min(t_exit, t_far);
		if (t_end <= t) {
			/* rounding: no step fits in this brick, move on to the ray's next
			 * step */
			t = t0 + ceil((t - t0) / dt + 0.1) * dt;
			continue;
		}
		/* the brick's slot, its flames' slot if it has flames, and its densest
		 * point */
		float3 slot = volume_index_slot(entry);
		bool has_flames = (entry.a & 256u) != 0u;
		float3 flame_slot = 0.0;
		if (has_flames)
			flame_slot = VM_FLAME_INDEX(index_uvw, 0).rgb * 255.0;
		/* Thin bricks get longer steps: 2 or 4 times the base step, when even
		 * the densest point stays under the optical depth thin.x per step.
		 * Each step's light is integrated over its length, so only detail is
		 * lost. Behind smoke, that loss shows only as much as the smoke lets
		 * through: the other explosions' in front (in_front) and this one's
		 * so far (transmittance). So the limit is thin.x over that share, and
		 * where it is less than half, steps can be 8 times the base step. */
		float tau_base = (float)(entry.a & 255u) / 255.0 * k * dt;
		float seen = in_front * transmittance;
		float tau_seen = tau_base * seen;
		float mult = seen < 0.5 && tau_seen * 8.0 <= VM_U.thin.x ? 8.0
		           : tau_seen * 4.0 <= VM_U.thin.x                   ? 4.0
		           : tau_seen * 2.0 <= VM_U.thin.x                   ? 2.0
		                                                             : 1.0;
		float dt_b = dt * mult;
		/* The brick's smoke box: no step outside it reads smoke. The steps
		 * before and after it are skipped, whole and counted, so every step
		 * left and every step after the brick falls where it would have. */
		uint3 box_lo = (entry.rgb >> 8) & 15u, box_hi = entry.rgb >> 12;
		float3 ta = (((float3)b * BRICK + (float3)box_lo) / n - ro) * inv_rd;
		float3 tb = (((float3)b * BRICK + (float3)box_hi) / n - ro) * inv_rd;
		bool box_empty = any(box_lo >= box_hi);
		float box_in = box_empty ? t_end : max(max(min(ta.x, tb.x), min(ta.y, tb.y)), min(ta.z, tb.z));
		float box_out = box_empty ? t_end : min(min(max(ta.x, tb.x), max(ta.y, tb.y)), max(ta.z, tb.z));
		float t_smoke = min(t_end, box_out);
		/* at the finest level, the next level's brick around this one (its
		 * index entry; occupied whenever this one is, unless its density
		 * rounds to zero, in which case the temperature reads 0) */
		int3 b1 = 0;
		float3 slot1 = 0.0;
		bool coarse_temp = false;
		if (finest) {
			b1 = volume_brick_of(pv * to_coarse, VM_U.temp_level.y);
			uint4 entry1 = volume_index(VM_INDEX((float3(b1.x + VM_U.level.z + VM_U.temp_level.z, b1.y, b1.z + VM_U.index_scale.w) + 0.5) * VM_U.index_scale.xyz, 0));
			coarse_temp = volume_index_occupied(entry1);
			slot1 = volume_index_slot(entry1);
		}
		float brick_t = t, brick_transmittance = transmittance;
		if (box_in > t) {
			float skip = min(ceil((min(box_in, t_end) - t) / dt_b), (float)steps_left);
			t += skip * dt_b;
			steps_left -= (int)skip;
		}
		[loop]
		while (t < t_smoke && steps_left > 0) {
			--steps_left;
			float3 p = (ro + t * rd) * n + (frac(offset_start + (float)steps_left * 0.6180339887) - 0.5) * offset_width;
			float dens;
			float temperature = 0.0;
			[branch] if (finest) {
				dens = VM_DENSITY_FINE(volume_atlas_texel(p, b, slot) * VM_U.atlas.xyz, 0);
			} else {
				float2 dt2 = VM_DENSITY_TEMP(volume_atlas_texel(p, b, slot) * VM_U.atlas.xyz, 0);
				dens = dt2.x;
				temperature = dt2.y;
			}
			if (dens > 0.002) {
				float flames = has_flames ? VM_FLAMES(volume_atlas_texel(p, b, flame_slot) * VM_U.flame_atlas.xyz, 0) : 0.0;
				if (coarse_temp)
					temperature = VM_DENSITY_TEMP(volume_atlas_texel(p * to_coarse, b1, slot1) * VM_U.temp_atlas.xyz, 0).y;
				float sig = dens * k;
				/* The step's smoke, over its length; the last one ends at t_far,
				 * so a step that starts just before a hull doesn't count the
				 * smoke behind it. */
				float a = 1.0 - exp(-sig * min(dt_b, t_far - t));
				float3 uvw = ro + t * rd;
				float3 la = float3(dot(uvw, VM_U.light_x.xyz), dot(uvw, VM_U.light_y.xyz), dot(uvw, VM_U.light_z.xyz)) + VM_U.light_origin.xyz;
				float4 light = g_light.SampleLevel(g_light_sampler, la, 0);
				float tu = (temperature * 15.0 + 0.5) / 16.0;
				/* the rows: 0-7 the fire per metre, 8-15 per unit of extinction,
				 * 16-23 the albedo */
				float fr = flames * 7.0 + 0.5 + VM_U.tables.y;
				float3 e_len = g_tables.SampleLevel(g_tables_sampler, float2(tu, fr * VM_U.tables.x), 0).rgb;
				float3 e_den = g_tables.SampleLevel(g_tables_sampler, float2(tu, (fr + 8.0) * VM_U.tables.x), 0).rgb;
				float albedo = g_tables.SampleLevel(g_tables_sampler, float2(tu, (16.5 + saturate(dens * albedo_scale) * 7.0 + VM_U.tables.y) * VM_U.tables.x), 0).r;
				float lut_u = (sqrt(saturate(light.a * inv_tau_max)) * 63.0 + 0.5) / 64.0;
				float3 lit = g_light_lut.SampleLevel(g_lut_sampler, float2(lut_u, lut_v), 0).rgb * VM_U.light_scale.rgb;
				color += transmittance * (e_len * (a / max(sig, 1e-6)) + a * (e_den + light.rgb + albedo * lit));
				transmittance *= 1.0 - a;
			}
			t += dt_b;
		}
		if (t < t_end) {
			float skip = min(ceil((t_end - t) / dt_b), (float)steps_left);
			t += skip * dt_b;
			steps_left -= (int)skip;
		}
		/* the optical depth this brick added, at its middle, for the layer's
		 * mean and spread; the bricks are small next to an explosion */
		if (transmittance < brick_transmittance) {
			float dtau = log(brick_transmittance / transmittance);
			float tm = 0.5 * (brick_t + min(t, t_end)) - t0;
			m0 += dtau;
			m1 += dtau * tm;
			m2 += dtau * tm * tm;
		}
		if (transmittance < 0.02 || transmittance * in_front < VM_U.occlusion.y)
			break;
	}
	/* the fog in front of the explosion, at the ray's point nearest its centre */
	float3 world_dir = normalize(VM_U.world_forward.xyz + ndc.x * VM_U.world_right.xyz + ndc.y * VM_U.world_up.xyz);
	float3 nearest = VM_U.world_camera.xyz + world_dir * max(dot(VM_U.world_centre.xyz - VM_U.world_camera.xyz, world_dir), 0.0);
	float fade = VM_FOG_FADE(nearest);
	out_color = float4(volume_treated(color), 1.0 - transmittance) * fade;
	/* the slab with the optical depth's mean and spread: a uniform slab from
	 * a to b has the mean (a + b) / 2 and the variance (b - a)^2 / 12 */
	if (m0 > 1e-4) {
		float mean = m1 / m0;
		float spread = sqrt(max(m2 / m0 - mean * mean, 0.0)) * 1.7320508;
		float start = (t0 + max(mean - spread, 0.0)) * VM_U.layer.x;
		float end = (t0 + mean + spread) * VM_U.layer.x;
		out_layer = float4(1.0 / max(start, 1e-3), end * (1.0 / 256.0), 0.0, out_color.a);
	}
	return true;
}

#endif
