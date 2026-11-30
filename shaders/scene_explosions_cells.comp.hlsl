/*
 * The explosions' image (src/scene/explosions.c): after the sort, lists the
 * draw's instances in the sorted order, one quad each: one for each
 * particle, and one for each cell of a six-way sprite, or one for a sprite
 * drawn as one rectangle around its cells.
 *
 * One group. Each thread counts the instances of its stretch of the sorted
 * entries; the group adds up the counts before each thread in shared
 * memory; then each thread writes its stretch's instances from there.
 */
#include "scene_sixway.hlsli"

#define THREADS 1024u
#define SIXWAY_ENTRY 0x80000000u

/* the sorted entries: x the key, y a particle's slot, or SIXWAY_ENTRY + the sprite */
StructuredBuffer<uint2> g_entries : register(t0, space0);
StructuredBuffer<SixwaySpriteVS> g_sprites : register(t1, space0);
/* x the cell, for a six-way sprite; y the entry's id */
RWStructuredBuffer<uint2> g_instances : register(u0, space1);

/* CellsCS in explosions.c */
cbuffer Cells : register(b0, space2)
{
	/* x the entries: the particles that may be alive and the six-way sprites */
	uint4 counts;
};

groupshared uint s_sums[THREADS];

/* How many instances entry `id` draws. */
uint instances_of(uint id)
{
	if ((id & SIXWAY_ENTRY) == 0u)
		return 1u;
	float4 cells = g_sprites[id & ~SIXWAY_ENTRY].cells;
	return cells.z > 0.5 ? 1u : (uint)cells.w;
}

[numthreads(THREADS, 1, 1)] void main(uint3 thread : SV_GroupThreadID)
{
	uint t = thread.x;
	uint stretch = (counts.x + THREADS - 1u) / THREADS;
	uint first = t * stretch, end = min(first + stretch, counts.x);
	uint sum = 0u;
	for (uint i = first; i < end; ++i)
		sum += instances_of(g_entries[i].y);
	s_sums[t] = sum;
	GroupMemoryBarrierWithGroupSync();
	/* the sums up to each thread's, its own included */
	for (uint span = 1u; span < THREADS; span <<= 1) {
		uint before = t >= span ? s_sums[t - span] : 0u;
		GroupMemoryBarrierWithGroupSync();
		s_sums[t] += before;
		GroupMemoryBarrierWithGroupSync();
	}
	uint next = s_sums[t] - sum;
	for (uint i = first; i < end; ++i) {
		uint id = g_entries[i].y;
		uint count = instances_of(id);
		for (uint cell = 0u; cell < count; ++cell)
			g_instances[next + cell] = uint2(cell, id);
		next += count;
	}
}
