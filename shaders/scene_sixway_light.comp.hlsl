/*
 * Six-way sprites' light grids (src/scene/sixway_effect.c,
 * scene_sixway_light.hlsli): once per view, before the sprites are drawn,
 * each cell of each sprite's grid adds up the sprite's light list there:
 * its near point lights (indices into the view's point lights) and its far
 * ones combined into lights from one direction. Each light's illuminance
 * goes to the responses on its side, by the squares of its direction's
 * components. The sprites read the grid at the middle of their smoke, so
 * each pixel no longer loops over the lights.
 */
#include "scene_sixway_light.hlsli"

/* SixwayLightJob in sixway_effect.c */
struct SixwayLightJob
{
	/* xyz the grid's centre, w its half size */
	float4 centre;
	float4 right;
	float4 up;
	float4 toward;
	/* x the near lights, y the combined far lights, z the first spot light, w the first tube */
	float4 counts;
	uint4 indices[2];
	/* per combined light: xyz toward it; rgb its illuminance on a surface facing it; unused */
	float4 far_lights[6];
	/* x the grid's first texel along z */
	float4 slot;
};

StructuredBuffer<PbrPointLight> g_point_lights : register(t0, space0);
StructuredBuffer<SixwayLightJob> g_jobs : register(t1, space0);
RWTexture3D<float4> g_grid : register(u0, space1);

cbuffer Jobs : register(b0, space2)
{
	/* x the jobs */
	float4 jobs;
};

[numthreads(4, 4, 4)] void main(uint3 id : SV_DispatchThreadID)
{
	uint j = id.z / SIXWAY_GRID, z = id.z % SIXWAY_GRID;
	if (j >= (uint)jobs.x || id.x >= SIXWAY_GRID || id.y >= SIXWAY_GRID)
		return;
	SixwayLightJob job = g_jobs[j];
	float3 local = (float3(id.xy, z) + 0.5) / SIXWAY_GRID * 2.0 - 1.0;
	float3 p = job.centre.xyz + job.centre.w * (local.x * job.right.xyz + local.y * job.up.xyz + local.z * job.toward.xyz);
	float3 lp[3] = { 0.0.xxx, 0.0.xxx, 0.0.xxx }, lm[3] = { 0.0.xxx, 0.0.xxx, 0.0.xxx };
	uint n = min((uint)job.counts.x, 8u);
	uint spot_start = (uint)job.counts.z, tube_start = (uint)job.counts.w;
	for (uint k = 0; k < n; ++k) {
		uint index = job.indices[k >> 2][k & 3];
		uint kind = index >= tube_start ? AERON_LIGHT_KIND_TUBE : index >= spot_start ? AERON_LIGHT_KIND_SPOT : AERON_LIGHT_KIND_SPHERE;
		float3 L;
		float3 e = point_light_at(g_point_lights[index], kind, p, L);
		float3 wp, wm;
		sixway_weights(L, job.right.xyz, job.up.xyz, job.toward.xyz, wp, wm);
		[unroll] for (int a = 0; a < 3; ++a) {
			lp[a] += e * wp[a];
			lm[a] += e * wm[a];
		}
	}
	uint far_n = min((uint)job.counts.y, 2u);
	for (uint f = 0; f < far_n; ++f) {
		float3 wp, wm;
		sixway_weights(job.far_lights[f * 3].xyz, job.right.xyz, job.up.xyz, job.toward.xyz, wp, wm);
		float3 e = job.far_lights[f * 3 + 1].rgb;
		[unroll] for (int a = 0; a < 3; ++a) {
			lp[a] += e * wp[a];
			lm[a] += e * wm[a];
		}
	}
	/* +X, -X, +Y, -Y, +Z, -Z, three values each, in five texels */
	uint3 t = uint3(id.x, id.y, (uint)job.slot.x + z);
	g_grid[t] = float4(lp[0], lm[0].r);
	g_grid[t + uint3(SIXWAY_GRID, 0, 0)] = float4(lm[0].gb, lp[1].rg);
	g_grid[t + uint3(2 * SIXWAY_GRID, 0, 0)] = float4(lp[1].b, lm[1]);
	g_grid[t + uint3(3 * SIXWAY_GRID, 0, 0)] = float4(lp[2], lm[2].r);
	g_grid[t + uint3(4 * SIXWAY_GRID, 0, 0)] = float4(lm[2].gb, 0.0, 0.0);
}
