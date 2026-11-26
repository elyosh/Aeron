/*
 * The density of the frame's volume effects at their light grids' cells,
 * and the optical depth toward the sun there (src/scene/volume_effect.c),
 * before the light pass. Each cell gets the stored density at its centre, 0
 * outside the density's box, in g_density, and the optical depth from the
 * grid's face toward the sun to it in g_tau: two atlases with the light
 * grids' layout.
 *
 * A grid is laid out along the sun, its third axis the light's direction of
 * travel. A thread group is one column of a grid, one thread per cell, and
 * adds up the column by the trapezoid rule with a prefix sum in shared
 * memory. A thread walking the whole column did the same sum one cell
 * after another, which left most of the GPU idle.
 *
 * The light pass reads the density for the albedo, and the shadow pass for
 * the smoke between a cell and each point light (one read per step, where a
 * lookup through the brick index took two dependent ones).
 */
Texture3D<float2> g_density_temp : register(t0, space0);
Texture3D<float> g_density_fine : register(t1, space0);
Texture3D<float4> g_index : register(t2, space0);
SamplerState g_density_temp_sampler : register(s0, space0);
SamplerState g_density_fine_sampler : register(s1, space0);
SamplerState g_index_sampler : register(s2, space0);

cbuffer Density : register(b0, space2)
{
	/* xyz 1 / the index's size in texels. */
	float4 index_scale;
	/* x the first job of this dispatch, y how many (a dispatch's jobs share
	 * an asset and a grid size, and it has that many groups across) */
	float4 jobs;
};

#define SCENE_VOLUME_DENSITY_AT
#include "scene_volume_light_job.hlsli"

StructuredBuffer<LightJob> g_jobs : register(t3, space0);
RWTexture3D<float> g_density : register(u0, space1);
RWTexture3D<float> g_tau : register(u1, space1);

/* the column's optical depth per cell, then its running sum */
groupshared float g_sum[MAX_CELLS];

/* Thread group (x, y, j) is column (x, y) of job j; thread z its cell z. */
[numthreads(1, 1, MAX_CELLS)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
	uint j = group.z, z = thread.z;
	/* whole groups leave together; within a group every thread reaches the
	 * barriers, the cells past the grid's size with nothing */
	if (j >= (uint)jobs.y)
		return;
	LightJob job = g_jobs[(uint)jobs.x + j];
	uint res = min((uint)job.atlas_offset.w, (uint)MAX_CELLS);
	if (group.x >= res || group.y >= res || res < 2)
		return;
	bool cell_in = z < res;
	float dens = 0.0;
	if (cell_in) {
		float3 p = cell_position(float3(group.xy, z), job, (float)res);
		if (all(p >= job.density_min.xyz) && all(p <= job.density_max.xyz))
			dens = density_at(p, job);
	}
	/* the optical depth per unit of stored density between two cells */
	float s = dens * job.params.x;
	g_sum[z] = s;
	GroupMemoryBarrierWithGroupSync();
	/* inclusive prefix sum, doubling the reach at each step */
	[unroll] for (uint reach = 1; reach < MAX_CELLS; reach *= 2) {
		float add = z >= reach ? g_sum[z - reach] : 0.0;
		GroupMemoryBarrierWithGroupSync();
		g_sum[z] += add;
		GroupMemoryBarrierWithGroupSync();
	}
	if (!cell_in)
		return;
	/* the trapezoid rule from cell 0 to cell z: the sum of s over the cells,
	 * the two ends counted half */
	float first = g_sum[0];
	float tau = g_sum[z] - 0.5 * (first + s);
	uint3 cell = (uint3)job.atlas_offset.xyz + uint3(group.xy, z);
	g_density[cell] = dens;
	g_tau[cell] = tau;
}
