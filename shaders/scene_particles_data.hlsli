/*
 * Particles (src/scene/particles.c): the layouts of a particle's birth
 * record, of the pool's frames and flipbooks and of the ring's looks, and
 * where a particle is at an age. For the vertex shaders, the fragment
 * shaders and the sort; declares no resources.
 */
#ifndef SCENE_PARTICLES_DATA_HLSLI
#define SCENE_PARTICLES_DATA_HLSLI

/* PartRecordGPU in particles.c. The halves are half floats, the first in
 * the low 16 bits. */
struct ParticleRecord
{
	/* xyz where it's born, relative to the ring's origin; w when */
	float4 born;
	/* xyz its velocity at birth; w its lifetime */
	float4 velocity;
	/* xyz its acceleration; w its drag */
	float4 motion;
	/* halves: size start | end, size power | roll, roll rate | stretch,
	 * opacity start | end */
	uint4 look_a;
	/* halves: fire start | end, flipbook time | speed; z 1 when mirrored
	 * + 2 when it has an up; w its look */
	uint4 look_b;
	/* halves, a flat look's colour: start red | green, start blue | end
	 * red, end green | blue; w its up, in the octahedral encoding */
	uint4 look_c;
};

/* FlipbookFrameGPU in flipbook_pool_internal.h: a stored frame's crops in
 * the pool's pages, as the six-way sprites' shaders take them
 * (scene_sixway.hlsli), and its time (x). A flat flipbook's frame has no
 * fire: its crop is in the flat array (scene_flat_frame.hlsli), its flow in
 * the flat flows' array, and time.yz is its picture's width and height. */
struct ParticleFrame
{
	float4 crop;
	float4 box;
	float4 fire;
	float4 fire_box;
	float4 flow;
	float4 flow_box;
	float4 time;
};

/* PartLookGPU in particles.c */
struct ParticleLook
{
	/* x its flipbook, y 1 to move the frames along their flow + 2 to mirror
	 * + 4 for a flat flipbook + 8 to hold each frame until the next (a flat
	 * flipbook without flows) + 16 for a flat flipbook without times, whose
	 * frame i shows from time i, z the loop's last stored frame before `to`,
	 * w the stored frame at `from` (in the pool's frames) */
	uint4 info;
	/* x the loop's from, y its to (it loops when y > x), z the smoke
	 * lighting, w 1 / the flipbook's brightest fire, for the ramp */
	float4 loop;
	/* rgb the smoke's tint, a the opacity */
	float4 smoke_tint;
	/* rgb the fire's tint times its brightness, w the ramp's stops; for a
	 * flat look, x its flipbook's brightness and y its flows' scale (the
	 * motion of a stored 1, in the picture's pixels) */
	float4 fire_tint;
	/* rgb each stop's colour, a its place */
	float4 ramp[8];
	/* the flipbook's (ParticleFlipbook): x its first frame in the pool's
	 * frames, y how many (0: nothing to show), z the pictures' width in
	 * pixels (0 for a flat flipbook, whose frames have their pictures' size) */
	uint4 frames;
};

/* Whether a look draws a flat flipbook. */
bool particle_look_flat(ParticleLook look)
{
	return (look.info.y & 4u) != 0u;
}

/* PartFlipbookGPU in particles.c */
struct ParticleFlipbook
{
	/* x its first frame in the pool's frames, y how many, z the pictures'
	 * width in pixels, w its layer of the colour treatment's tables */
	uint4 frames;
	/* x the flows' scale (the motion of a stored 1, in the picture's
	 * pixels); y 1 when the colour treatment applies; z its exposure; w a
	 * flat flipbook's brightness, which multiplies its colour */
	float4 values;
	float4 treatment_weights;
	float4 treatment_range;
};

/* The two half floats packed in `packed`, the first in the low 16 bits. */
float2 particle_halves(uint packed)
{
	return float2(f16tof32(packed & 0xffffu), f16tof32(packed >> 16));
}

/* Returns the unit vector stored in `packed`: two signed 16-bit values, x
 * in the low 16 bits, in the octahedral encoding. */
float3 particle_direction(uint packed)
{
	float2 e = float2(asint(packed << 16) >> 16, asint(packed) >> 16) / 32767.0;
	float3 v = float3(e, 1.0 - abs(e.x) - abs(e.y));
	if (v.z < 0.0) {
		float2 folded = 1.0 - abs(v.yx);
		v.x = v.x >= 0.0 ? folded.x : -folded.x;
		v.y = v.y >= 0.0 ? folded.y : -folded.y;
	}
	return normalize(v);
}

/* Where the particle is at `age`, relative to the ring's origin: the closed
 * form for its acceleration and drag. */
float3 particle_position(ParticleRecord record, float age)
{
	float3 start_velocity = record.velocity.xyz, acceleration = record.motion.xyz;
	float drag = record.motion.w;
	if (drag > 1e-4) {
		float3 terminal_velocity = acceleration / drag;
		return record.born.xyz + terminal_velocity * age +
		       (start_velocity - terminal_velocity) * (1.0 - exp(-drag * age)) / drag;
	}
	return record.born.xyz + start_velocity * age + 0.5 * acceleration * age * age;
}

/* Whether the particle is alive at `age`. */
bool particle_alive(ParticleRecord record, float age)
{
	return age >= 0.0 && age < record.velocity.w;
}

#endif
