/*
 * The light grids of the frame's volume effects (src/scene/volume_effect.c),
 * one dispatch per asset. Per cell: rgb the light the smoke scatters toward the
 * camera, other than the sun's (the fire's glow, the point lights and the
 * ambient light), and a the optical depth toward the sun. The grids are
 * blocks of one 3D atlas, g_light, and each explosion's settings are a job
 * in g_jobs.
 *
 * A grid is laid out along the sun: its third axis is the light's direction
 * of travel, and each axis covers the box of the frame's density as seen
 * along it. Each thread does one cell. The density at the cells comes from
 * the density pass (scene_volume_density.comp), which reads it from the
 * level closest to the cell's size, and the optical depth toward the sun
 * from the same pass.
 *
 * Point lights and the ambient light are added where the march will see
 * smoke, times the smoke's albedo there. The smoke scatters them equally in
 * every direction, so the march doesn't change: it reads one texel per step
 * whatever the number of lights. With shadows, how much of each light gets
 * through the smoke comes from the shadow pass (scene_volume_shadow.comp),
 * on a grid half as fine.
 */
/* the temperature, from the BC5 atlas */
Texture3D<float2> g_density_temp : register(t0, space0);
Texture3D<float4> g_index : register(t1, space0);
/* every frame's glow, in tiles of glow.x texels across and glow.w tall */
Texture3D<float4> g_glow : register(t2, space0);
/* every frame's tables (the march's g_tables), for the albedo */
Texture2D<float4> g_tables : register(t3, space0);
/* the scene's diffuse environment: Lambert irradiance / pi */
TextureCube<float4> g_environment : register(t4, space0);
/* the density at the light grids' cells (scene_volume_density.comp), read
 * at texel centres with a point sampler: with Load, the compilers drop the
 * sampler and the texture no longer matches its binding */
Texture3D<float> g_density_grid : register(t5, space0);
SamplerState g_density_temp_sampler : register(s0, space0);
SamplerState g_index_sampler : register(s1, space0);
SamplerState g_glow_sampler : register(s2, space0);
SamplerState g_tables_sampler : register(s3, space0);
SamplerState g_environment_sampler : register(s4, space0);
SamplerState g_density_grid_sampler : register(s5, space0);
/* how much of each shadowed light gets through the smoke, on a grid half as
 * fine (scene_volume_shadow.comp) */
Texture3D<float4> g_shadow : register(t6, space0);
/* the optical depth toward the sun at the cells (scene_volume_density.comp),
 * read as g_density_grid */
Texture3D<float> g_tau : register(t7, space0);
SamplerState g_shadow_sampler : register(s6, space0);
SamplerState g_tau_sampler : register(s7, space0);


/* The most lights a job reads, and steps toward each. */
#define MAX_POINT_LIGHTS 16

cbuffer Light : register(b0, space2)
{
	/* xyz 1 / the index's size in texels. */
	float4 index_scale;
	/* x a glow tile's size in texels across, w its height in the texture
	 * (taller, for D3D12's copy rules); yz 1 / the glow texture's width and
	 * depth in texels. */
	float4 glow;
	/* x the first job of this dispatch, y how many, z their grids' size in
	 * cells (a dispatch's jobs share an asset and a grid size) */
	float4 jobs;
	/* xyz 1 / g_shadow's size in texels */
	float4 shadow_scale;
	/* xyz 1 / g_density_grid's size in texels */
	float4 density_scale;
};

#define SCENE_VOLUME_TEMPERATURE_AT
#include "scene_volume_light_job.hlsli"

StructuredBuffer<LightJob> g_jobs : register(t8, space0);
StructuredBuffer<PointLight> g_point_lights : register(t9, space0);
RWTexture3D<float4> g_light : register(u0, space1);

/* Point p of the frame's glow, in its tile; kept half a texel inside the
 * tile's 52 texels on every axis, so filtering never reads the next tile or
 * the tile's empty rows. */
float3 glow_uvw(float3 p, LightJob job)
{
	float size = glow.x;
	float3 q = clamp(p, 0.5 / size, 1.0 - 0.5 / size) * size;
	return float3((q.x + job.region.y * size) * glow.y, q.y / glow.w, (q.z + job.region.z * size) * glow.z);
}

/* The illuminance at p from the job's point lights, as on surfaces but
 * without a surface: color x window / d^2, with d widened by the light's
 * radius and the cell's half width, so a light inside a cell stays finite.
 * A tube's light is spread evenly along it, so its illuminance is the
 * integral of 1 / d^2 along the segment. A one-sided light is dimmed by
 * the cosine from its direction, at the tube's nearest point; a spot
 * light by its cone. The first shadows.x lights are dimmed by the smoke
 * between p and them, read from the shadow grid at p's cell `c` (in the
 * light grid's cells). */
float3 point_light_at(float3 p, float3 c, LightJob job, float res)
{
	float3 sum = 0.0;
	uint first = (uint)job.point_lights.x;
	uint n = min((uint)job.point_lights.y, (uint)MAX_POINT_LIGHTS);
	uint shadowed = (uint)job.shadows.x;
	float m = job.point_lights.z;
	/* the cell in the shadow grid, whose cells also sit on the box's faces */
	float cres = job.shadows.y;
	float3 shadow_texel = c * ((cres - 1.0) / (res - 1.0)) + 0.5;
	float4 through = 1.0;
	for (uint i = 0; i < n; ++i) {
		PointLight light = g_point_lights[first + i];
		/* four lights per texel: read the next one every fourth light */
		if (i < shadowed && i % 4 == 0) {
			float3 texel = shadow_texel + float3(0.0, 0.0, job.shadows.z + (i / 4) * cres);
			through = g_shadow.SampleLevel(g_shadow_sampler, texel * shadow_scale.xyz, 0);
		}
		/* from p to the light's centre, in metres */
		float3 to_centre = (light.position.xyz - p) * m;
		/* the light's point nearest p (its centre for a sphere), and its
		 * illuminance there without the window */
		float3 to_near = to_centre;
		float inv_d2 = 0.0;
		[branch] if (light.half_axis.w > 0.0) {
			/* a tube: s runs along its axis from the point of its line
			 * nearest p, at distance h, so |L|^2 = h^2 + s^2. Its light per
			 * metre is color / (2 * half_len), and the integral of
			 * 1 / (h^2 + s^2) is atan(s / h) / h. */
			float3 u = light.half_axis.xyz * light.half_axis.w;
			float half_len = 1.0 / light.half_axis.w;
			float t0 = -dot(to_centre, u);
			to_near = to_centre + u * clamp(t0, -half_len, half_len);
			float3 perp = to_centre + u * t0;
			float h = sqrt(dot(perp, perp) + light.color.w + job.ambient_scale.w);
			inv_d2 = (atan((half_len - t0) / h) - atan((-half_len - t0) / h)) / h * (0.5 * light.half_axis.w);
		}
		float d2 = dot(to_near, to_near);
		float q2 = d2 * light.position.w;
		if (q2 >= 1.0 || d2 > light.spot.z)
			continue;
		if (light.half_axis.w <= 0.0)
			inv_d2 = 1.0 / (d2 + light.color.w + job.ambient_scale.w);
		float e = (1.0 - q2 * q2) * inv_d2;
		if (light.direction.w > 0.5) {
			/* the cosine from the light's direction toward p */
			float c = -dot(light.direction.xyz, to_near) * rsqrt(max(d2, 1e-8));
			if (light.direction.w > 1.5) {
				float cone = saturate(c * light.spot.x + light.spot.y);
				e *= cone * cone;
			} else {
				e *= saturate(c);
			}
			if (e <= 0.0)
				continue;
		}
		float3 lit = light.color.rgb * e;
		if (i < shadowed)
			lit *= through[i % 4];
		sum += lit;
	}
	return sum;
}

/* The environment's mean radiance: its six axes averaged. */
float3 environment_mean()
{
	float3 sum = g_environment.SampleLevel(g_environment_sampler, float3(1.0, 0.0, 0.0), 0).rgb;
	sum += g_environment.SampleLevel(g_environment_sampler, float3(-1.0, 0.0, 0.0), 0).rgb;
	sum += g_environment.SampleLevel(g_environment_sampler, float3(0.0, 1.0, 0.0), 0).rgb;
	sum += g_environment.SampleLevel(g_environment_sampler, float3(0.0, -1.0, 0.0), 0).rgb;
	sum += g_environment.SampleLevel(g_environment_sampler, float3(0.0, 0.0, 1.0), 0).rgb;
	sum += g_environment.SampleLevel(g_environment_sampler, float3(0.0, 0.0, -1.0), 0).rgb;
	return sum * (1.0 / 6.0);
}

/* The environment's mean radiance, read once per thread group (environment_mean): the same for every cell. */
groupshared float3 g_environment_mean;

/* One thread per cell: thread z is the job's cell along its grid's third
 * axis, jobs.z per job; x and y the cells across. Walking a column
 * per thread, as the optical depth needs, left most of the GPU idle once
 * each cell added up several lights. */
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
	/* every thread reaches the barrier: the threads outside a grid stop after it */
	if (gi == 0)
		g_environment_mean = environment_mean();
	GroupMemoryBarrierWithGroupSync();
	uint cells = max((uint)jobs.z, 1u);
	uint j = id.z / cells, z = id.z % cells;
	if (j >= (uint)jobs.y)
		return;
	LightJob job = g_jobs[(uint)jobs.x + j];
	uint res = min((uint)job.atlas_offset.w, (uint)MAX_CELLS);
	if (id.x >= res || id.y >= res || z >= res || res < 2)
		return;
	uint3 cell = (uint3)job.atlas_offset.xyz + uint3(id.xy, z);
	float3 texel = (float3(cell) + 0.5) * density_scale.xyz;
	/* the optical depth from the face toward the sun (scene_volume_density.comp) */
	float tau = g_tau.SampleLevel(g_tau_sampler, texel, 0);
	float3 p = cell_position(float3(id.xy, z), job, (float)res);
	float3 g = 0.0;
	if (all(p >= job.density_min.xyz) && all(p <= job.density_max.xyz)) {
		float dens = g_density_grid.SampleLevel(g_density_grid_sampler, texel, 0);
		g = g_glow.SampleLevel(g_glow_sampler, glow_uvw(p, job), 0).rgb * job.params.w;
		/* the light added to the glow where there is smoke, times the albedo
		 * as the march reads it: over the temperature and the density (rows
		 * 16-23 of the frame's tables) */
		bool lights = job.point_lights.y > 0.5;
		bool ambient = any(job.ambient_scale.rgb > 0.0);
		[branch] if ((lights || ambient) && dens > 0.002) {
			float tu = (temperature_at(p, job) * 15.0 + 0.5) / 16.0;
			float tv = (16.5 + saturate(dens * job.tables.z) * 7.0 + job.tables.y) * job.tables.x;
			float albedo = g_tables.SampleLevel(g_tables_sampler, float2(tu, tv), 0).r;
			float3 light = ambient ? g_environment_mean * job.ambient_scale.rgb : 0.0;
			if (lights)
				light += point_light_at(p, float3(id.xy, z), job, (float)res) * job.point_scale.rgb;
			g += light * albedo;
		}
	}
	g_light[cell] = float4(g, tau);
}
