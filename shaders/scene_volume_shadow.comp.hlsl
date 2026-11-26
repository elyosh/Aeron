/*
 * How much of each point light gets through the smoke, for the frame's
 * volume effects (src/scene/volume_effect.c), on a grid half as fine as the
 * light grid, after the density pass and before the light pass.
 *
 * A job's shadow grid has cres = res / 2 cells per axis, laid out as its
 * light grid (on the density box's faces and between them, along the sun).
 * Each cell marches toward each of the job's shadowed lights (the first
 * shadows.x), through the density grid (scene_volume_density.comp), and
 * stores exp(-optical depth). Four lights per texel: light i in channel
 * i % 4 of the block i / 4, each block cres texels deep, from shadows.z on
 * along the atlas's depth.
 *
 * The light pass computes each light at its own cells, and reads how much
 * gets through from here, with trilinear filtering. The shadows are softer
 * than marching from every cell, for an eighth of the steps.
 */
/* the density at the light grids' cells, read at texel centres with a
 * point sampler (with Load, the compilers drop the sampler and the texture
 * no longer matches its binding) */
Texture3D<float> g_density_grid : register(t0, space0);
SamplerState g_density_grid_sampler : register(s0, space0);

cbuffer Shadow : register(b0, space2)
{
	/* x the first job of this dispatch, y how many, z their shadow grids'
	 * size in cells (a dispatch's jobs share a grid size) */
	float4 jobs;
	/* xyz 1 / g_density_grid's size in texels */
	float4 density_scale;
};

#include "scene_volume_light_job.hlsli"

StructuredBuffer<LightJob> g_jobs : register(t1, space0);
StructuredBuffer<PointLight> g_point_lights : register(t2, space0);
RWTexture3D<float4> g_shadow : register(u0, space1);

#define MAX_POINT_LIGHTS 16
#define MAX_SHADOW_STEPS 16

/* The optical depth from p to q (texture coordinates) through the smoke,
 * sampled at `steps` points, each at the nearest cell of the job's density
 * grid; nothing outside the grid. */
float optical_depth(float3 p, float3 q, uint steps, LightJob job, float res)
{
	float3 gp = grid_of(p, job, res);
	float3 step = (grid_of(q, job, res) - gp) / steps;
	int3 base = (int3)job.atlas_offset.xyz;
	float sum = 0.0;
	for (uint k = 0; k < steps; ++k) {
		int3 c = (int3)floor(gp + step * (k + 0.5) + 0.5);
		if (all(c >= 0) && all(c < (int)res))
			sum += g_density_grid.SampleLevel(g_density_grid_sampler, (float3(base + c) + 0.5) * density_scale.xyz, 0);
	}
	return sum * job.point_scale.w * length(q - p) / steps * job.point_lights.z;
}

/* Thread z is the job's cell along its shadow grid's third axis, jobs.z
 * per job; x and y the cells across. */
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	uint cells = max((uint)jobs.z, 1u);
	uint j = id.z / cells, z = id.z % cells;
	if (j >= (uint)jobs.y)
		return;
	LightJob job = g_jobs[(uint)jobs.x + j];
	uint res = min((uint)job.atlas_offset.w, (uint)MAX_CELLS);
	uint cres = (uint)job.shadows.y;
	uint n = min(min((uint)job.point_lights.y, (uint)job.shadows.x), (uint)MAX_POINT_LIGHTS);
	if (n == 0 || cres < 2 || id.x >= cres || id.y >= cres || z >= cres)
		return;
	uint steps = clamp((uint)job.point_lights.w, 1u, (uint)MAX_SHADOW_STEPS);
	/* this cell in the light grid's cells, and in texture coordinates */
	float3 c = float3(id.xy, z) * ((res - 1.0) / (cres - 1.0));
	float3 p = cell_position(c, job, (float)res);
	uint first = (uint)job.point_lights.x;
	float m = job.point_lights.z;
	for (uint g = 0; g * 4 < n; ++g) {
		float4 t = 1.0;
		[unroll] for (uint k = 0; k < 4; ++k) {
			uint i = g * 4 + k;
			if (i >= n)
				break;
			PointLight light = g_point_lights[first + i];
			float3 to_near = light_nearest(light, (light.position.xyz - p) * m);
			/* out of its range or too weak to count (the light pass skips it
			 * there too), nothing to dim */
			float d2 = dot(to_near, to_near);
			if (d2 * light.position.w >= 1.0 || d2 > light.spot.z)
				continue;
			t[k] = exp(-optical_depth(p, p + to_near / m, steps, job, (float)res));
		}
		g_shadow[uint3(id.xy, (uint)job.shadows.z + g * cres + z)] = t;
	}
}
