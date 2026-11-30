/*
 * Particles (src/scene/particles.c): what both vertex shaders share. A
 * particle's record, where it is at an age, which stored frames of its
 * flipbook it shows, and its quad.
 *
 * Define PARTICLE_RECORDS_REGISTER and PARTICLE_FRAMES_REGISTER, the
 * registers of the ring's records and the flipbook's frames, before
 * including it.
 */
#ifndef SCENE_PARTICLES_HLSLI
#define SCENE_PARTICLES_HLSLI

/* PartVS in particles.c: the ring's values for this view */
cbuffer ParticlesVS : register(b0, space1)
{
	row_major float4x4 view_proj;
	row_major float4x4 unjittered_view_proj;
	row_major float4x4 prev_view_proj;
	/* x 1 when the motion vectors include the camera's (camera_mb), y the
	 * previous frame's time, from the ring's epoch */
	float4 params;
	/* xyz the camera, w its near plane */
	float4 camera;
	/* the camera's axes in the scene */
	float4 camera_right;
	float4 camera_up;
	float4 camera_forward;
	/* xyz where the ring's origin is in the scene, w now, from the ring's
	 * epoch */
	float4 origin;
	/* x the first slot drawn, y the ring's capacity, z the flipbook's
	 * frames, w the pictures' width in pixels */
	float4 ring;
	/* the flipbook's loop, when y > x: x from, y to, z the last stored frame
	 * before `to`, w the stored frame at `from` */
	float4 loop;
	/* x 1 to move the frames along their flow, y 1 to mirror every
	 * particle */
	float4 flags;
	/* xyz toward the sun; rgb its light on a response facing it */
	float4 to_sun;
	float4 sun;
	/* rgb what turns the environment's radiance into light on a response,
	 * w what turns a point light's illuminance into the asset's units (0: no
	 * point lights) */
	float4 ambient;
	/* the rows that turn a world direction into the environment cube's */
	float4 environment_basis[3];
};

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
	/* halves: fire start | end, flipbook time | speed; z 1 when mirrored */
	uint4 look_b;
};

/* SixFrameGPU in sixway_internal.h: a stored frame's crops, as the six-way
 * sprites' shaders take them (scene_sixway.hlsli), and its time (x) */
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

StructuredBuffer<ParticleRecord> g_records : register(PARTICLE_RECORDS_REGISTER, space0);
StructuredBuffer<ParticleFrame> g_frames : register(PARTICLE_FRAMES_REGISTER, space0);

/* The two half floats packed in `packed`, the first in the low 16 bits. */
float2 particle_halves(uint packed)
{
	return float2(f16tof32(packed & 0xffffu), f16tof32(packed >> 16));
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

/* The last stored frame shown at or before `flipbook_time` (the first one
 * before it starts). */
uint particle_frame_at(float flipbook_time)
{
	uint lo = 0, hi = (uint)ring.z - 1u;
	while (lo < hi) {
		uint mid = (lo + hi + 1u) >> 1;
		if (g_frames[mid].time.x <= flipbook_time)
			lo = mid;
		else
			hi = mid - 1u;
	}
	return lo;
}

/* What the flipbook shows at a time: frame A blended toward frame B, `s` of
 * the way, along A's flow unless `flow` is false, as the six-way sprites
 * play it (sixway_effect.c picture_at, without a loop's blend). */
struct ParticleMoment
{
	uint a, b;
	float s;
	bool flow;
};

ParticleMoment particle_moment(float flipbook_time)
{
	ParticleMoment moment;
	if (loop.y > loop.x) {
		if (flipbook_time >= loop.y)
			flipbook_time = loop.x + fmod(flipbook_time - loop.x, loop.y - loop.x);
		uint last_frame = (uint)loop.z, from_frame = (uint)loop.w;
		float last_time = g_frames[last_frame].time.x;
		if (flipbook_time >= last_time) {
			/* the loop's end cross-fades from its last stored frame to the one at its start */
			moment.a = last_frame;
			moment.b = from_frame;
			moment.flow = false;
			moment.s = last_frame == from_frame ? 0.0 : saturate((flipbook_time - last_time) / (loop.y - last_time));
			return moment;
		}
	}
	moment.a = particle_frame_at(flipbook_time);
	moment.b = min(moment.a + 1u, (uint)ring.z - 1u);
	moment.flow = true;
	moment.s = 0.0;
	if (moment.b != moment.a) {
		float time_a = g_frames[moment.a].time.x, time_b = g_frames[moment.b].time.x;
		moment.s = flipbook_time > time_a ? saturate((flipbook_time - time_a) / (time_b - time_a)) : 0.0;
	}
	return moment;
}

/* A corner of a particle's quad. The quad covers the part of the picture
 * where the moment's frames have smoke or fire, on the particle's axes. */
struct ParticleQuad
{
	ParticleRecord record;
	ParticleMoment moment;
	float age;
	/* the corner, the particle's centre and its axes, in the scene */
	float3 world;
	float3 centre;
	float3 right, up, toward;
	/* the corner's place in the picture, 0 to 1 from its top left */
	float2 picture;
	/* its width, opacity and fire brightness */
	float width, opacity, fire;
};

/* Grows the rectangle from picture_min to picture_max (in the picture's
 * pixels) to hold crop `box`, when the frame has that crop. */
void particle_grow(float4 crop, float4 box, inout float2 picture_min, inout float2 picture_max)
{
	if (crop.w > 0.5) {
		picture_min = min(picture_min, box.xy);
		picture_max = max(picture_max, box.xy + box.zw);
	}
}

/* Corner `vertex_id` (0 top left, 1 top right, 2 bottom left, 3 bottom
 * right) of the quad of the particle drawn as instance `instance_id`, at
 * `now`. Returns false when the particle isn't alive, or shows nothing. */
bool particle_quad(uint vertex_id, uint instance_id, float now, out ParticleQuad quad)
{
	quad = (ParticleQuad)0;
	ParticleRecord record = g_records[((uint)ring.x + instance_id) % (uint)ring.y];
	quad.record = record;
	quad.age = now - record.born.w;
	float lifetime = record.velocity.w;
	if (!(quad.age >= 0.0 && quad.age < lifetime))
		return false;
	float life_fraction = quad.age / lifetime;
	float2 size = particle_halves(record.look_a.x), power_roll = particle_halves(record.look_a.y);
	float2 rate_stretch = particle_halves(record.look_a.z), opacity = particle_halves(record.look_a.w);
	float2 fire = particle_halves(record.look_b.x), flipbook = particle_halves(record.look_b.y);
	quad.width = size.x + (size.y - size.x) * pow(life_fraction, power_roll.x);
	quad.opacity = lerp(opacity.x, opacity.y, life_fraction);
	quad.fire = lerp(fire.x, fire.y, life_fraction);
	quad.moment = particle_moment(flipbook.x + flipbook.y * quad.age);
	/* the picture's part that shows: around both frames' crops and their fire's */
	ParticleFrame frame_a = g_frames[quad.moment.a], frame_b = g_frames[quad.moment.b];
	float2 picture_min = 1e9, picture_max = -1e9;
	particle_grow(frame_a.crop, frame_a.box, picture_min, picture_max);
	particle_grow(frame_a.fire, frame_a.fire_box, picture_min, picture_max);
	if (quad.moment.s > 0.0) {
		particle_grow(frame_b.crop, frame_b.box, picture_min, picture_max);
		particle_grow(frame_b.fire, frame_b.fire_box, picture_min, picture_max);
	}
	if (any(picture_max <= picture_min))
		return false;
	/* facing the camera, turned by its roll; stretched along its motion across the view */
	float roll = power_roll.y + rate_stretch.x * quad.age;
	float roll_cos = cos(roll), roll_sin = sin(roll);
	quad.toward = -camera_forward.xyz;
	quad.right = camera_right.xyz * roll_cos + camera_up.xyz * roll_sin;
	quad.up = camera_up.xyz * roll_cos - camera_right.xyz * roll_sin;
	quad.centre = origin.xyz + particle_position(record, quad.age);
	float3 middle = quad.centre;
	float half_width = 0.5 * quad.width, half_height = half_width;
	if (rate_stretch.y > 0.0) {
		float3 tail = origin.xyz + particle_position(record, max(quad.age - rate_stretch.y, 0.0));
		float3 along = quad.centre - tail;
		along -= camera_forward.xyz * dot(along, camera_forward.xyz);
		float length_along = length(along);
		if (length_along > 1e-4 * quad.width) {
			quad.up = along / length_along;
			quad.right = cross(quad.up, quad.toward);
			middle -= 0.5 * along;
			half_height += 0.5 * length_along;
		}
	}
	/* mirrored: the picture's right is on the particle's left, and so is the light that lights it */
	if (((record.look_b.z & 1u) != 0u) != (flags.y > 0.5))
		quad.right = -quad.right;
	float2 corner = float2(vertex_id & 1u, vertex_id >> 1);
	quad.picture = lerp(picture_min, picture_max, corner) / ring.w;
	quad.world = middle + quad.right * ((quad.picture.x - 0.5) * 2.0 * half_width) +
	             quad.up * ((0.5 - quad.picture.y) * 2.0 * half_height);
	return true;
}

#endif
