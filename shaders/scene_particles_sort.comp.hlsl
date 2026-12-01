/*
 * The particles (src/scene/particles.c): sorts a ring's particles that may
 * be alive by their distance along the view, farthest first, for the "over"
 * blend. A bitonic sort over a power of two of entries, each its key and the
 * particle's slot. The key is 0xfffffffd minus the view depth's bits, which
 * sort as the float does since it's never negative, so the farthest has the
 * smallest key. Dead particles sort after the rest, and the padding after
 * them.
 *
 * Blocks of BLOCK entries are sorted in shared memory, one thread for each
 * pair. A sort over more entries merges them with steps over the whole
 * buffer, one dispatch each, for the distances of BLOCK and more, and the
 * shorter distances in shared memory again. `work.x` says which:
 *   0: makes the entries of a block and sorts it whole;
 *   1: merges a block for bitonic stage work.y, distances below BLOCK;
 *   2: one step of stage work.y at distance work.z, over the whole buffer.
 */
#include "scene_particles_data.hlsli"

#define BLOCK 2048u
#define THREADS 1024u

StructuredBuffer<ParticleRecord> g_records : register(t0, space0);
RWStructuredBuffer<uint2> g_entries : register(u0, space1);

/* SortCS in particles.c */
cbuffer Sort : register(b0, space2)
{
	/* xyz the camera, w now (from the ring's epoch) */
	float4 camera;
	/* xyz the camera's forward direction */
	float4 forward;
	/* xyz where the ring's origin is in the scene */
	float4 origin;
	/* the ring's axes in the scene */
	float4 axes[3];
	/* x the first slot that may be alive, y the ring's capacity, z the particles that may be alive */
	uint4 counts;
	/* x what this dispatch does, y the bitonic stage, z the distance between the entries it orders */
	uint4 work;
};

groupshared uint2 s_entries[BLOCK];

/* Entry `index` of the sort: a live particle's key from its view depth, then dead particles, then padding. */
uint2 entry_of(uint index)
{
	if (index < counts.z) {
		uint slot = (counts.x + index) % counts.y;
		ParticleRecord record = g_records[slot];
		float age = camera.w - record.born.w;
		if (!particle_alive(record, age))
			return uint2(0xfffffffeu, slot);
		float3 local = particle_position(record, age);
		float3 scene = origin.xyz + local.x * axes[0].xyz + local.y * axes[1].xyz + local.z * axes[2].xyz;
		float depth = dot(scene - camera.xyz, forward.xyz);
		return uint2(0xfffffffdu - asuint(max(depth, 0.0)), slot);
	}
	return uint2(0xffffffffu, 0u);
}

/* Puts entries a (index i) and b in order for stage `stage`: ascending where entry i's bit `stage` is 0. */
void order_pair(inout uint2 a, inout uint2 b, uint i, uint stage)
{
	bool ascending = (i & stage) == 0u;
	if ((a.x > b.x) == ascending) {
		uint2 t = a;
		a = b;
		b = t;
	}
}

[numthreads(THREADS, 1, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
	uint t = thread.x;
	if (work.x == 2u) {
		uint pair = group.x * THREADS + t, span = work.z;
		uint i = 2u * span * (pair / span) + pair % span;
		uint2 a = g_entries[i], b = g_entries[i + span];
		order_pair(a, b, i, work.y);
		g_entries[i] = a;
		g_entries[i + span] = b;
		return;
	}
	uint base = group.x * BLOCK;
	if (work.x == 0u) {
		s_entries[t] = entry_of(base + t);
		s_entries[t + THREADS] = entry_of(base + t + THREADS);
	} else {
		s_entries[t] = g_entries[base + t];
		s_entries[t + THREADS] = g_entries[base + t + THREADS];
	}
	GroupMemoryBarrierWithGroupSync();
	uint first_stage = work.x == 0u ? 2u : work.y, last_stage = work.x == 0u ? BLOCK : work.y;
	for (uint stage = first_stage; stage <= last_stage; stage <<= 1) {
		for (uint span = min(stage >> 1, THREADS); span > 0u; span >>= 1) {
			uint i = 2u * span * (t / span) + t % span;
			uint2 a = s_entries[i], b = s_entries[i + span];
			order_pair(a, b, base + i, stage);
			s_entries[i] = a;
			s_entries[i + span] = b;
			GroupMemoryBarrierWithGroupSync();
		}
	}
	g_entries[base + t] = s_entries[t];
	g_entries[base + t + THREADS] = s_entries[t + THREADS];
}
