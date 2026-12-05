/*
 * Particles (src/scene/particles.c): what both vertex shaders share. The
 * ring's block, the pool's tables, which stored frames a particle shows,
 * and its quad. A particle of a flat look shows its whole picture and keeps
 * its shape. A flat flipbook without times, such as an image group, counts
 * its time in pictures.
 *
 * Define PARTICLE_RECORDS_REGISTER, PARTICLE_FRAMES_REGISTER and
 * PARTICLE_LOOKS_REGISTER, the registers of the ring's records, the pool's
 * frames and the ring's looks, before including it.
 */
#ifndef SCENE_PARTICLES_HLSLI
#define SCENE_PARTICLES_HLSLI

#include "scene_particles_data.hlsli"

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
	/* x the first slot that may be alive, y the ring's capacity */
	float4 ring;
	/* xyz toward the sun; rgb its light on a response facing it, before the
	 * look's smoke lighting */
	float4 to_sun;
	float4 sun;
	/* rgb what turns the environment's radiance into light on a response,
	 * w what turns a point light's illuminance into the asset's units (0: no
	 * point lights), both before the look's smoke lighting */
	float4 ambient;
	/* the rows that turn a world direction into the environment cube's */
	float4 environment_basis[3];
	/* the ring's axes in the scene, where a record's x, y and z go, and its
	 * origin and axes on the frame before */
	float4 ring_axes[3];
	float4 prev_origin;
	float4 prev_ring_axes[3];
};

/* A place relative to the ring's origin, in the ring's axes, turned into the
 * scene's axes. */
float3 ring_to_scene(float3 v)
{
	return v.x * ring_axes[0].xyz + v.y * ring_axes[1].xyz + v.z * ring_axes[2].xyz;
}

StructuredBuffer<ParticleRecord> g_records : register(PARTICLE_RECORDS_REGISTER, space0);
StructuredBuffer<ParticleFrame> g_frames : register(PARTICLE_FRAMES_REGISTER, space0);
StructuredBuffer<ParticleLook> g_looks : register(PARTICLE_LOOKS_REGISTER, space0);

/* The last stored frame of a flipbook shown at or before `flipbook_time`
 * (the first one before it starts): frames `first` to `first + count - 1`
 * of the pool. */
uint particle_frame_at(uint first, uint count, float flipbook_time)
{
	uint lo = first, hi = first + count - 1u;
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
 * the way, along A's flow unless `flow` is false, as the sprites play it
 * (sixway_flipbook.c AeronSixwayInternal_Picture, without a loop's blend). A
 * flat flipbook without flows holds each frame until the next. Frames are
 * the pool's. */
struct ParticleMoment
{
	uint a, b;
	float s;
	bool flow;
};

ParticleMoment particle_moment(ParticleLook look, float flipbook_time)
{
	ParticleMoment moment;
	bool hold = (look.info.y & 8u) != 0u;
	/* a flat flipbook without times: frame i shows from time i, so it's found without reading the frames */
	bool numbered = (look.info.y & 16u) != 0u;
	uint first = look.frames.x, count = look.frames.y;
	if (look.loop.y > look.loop.x) {
		if (flipbook_time >= look.loop.y)
			flipbook_time = look.loop.x + fmod(flipbook_time - look.loop.x, look.loop.y - look.loop.x);
		uint last_frame = look.info.z, from_frame = look.info.w;
		float last_time = numbered ? (float)(last_frame - first) : g_frames[last_frame].time.x;
		if (flipbook_time >= last_time) {
			/* the loop's end cross-fades from its last stored frame to the one at its start */
			moment.a = last_frame;
			moment.b = from_frame;
			moment.flow = false;
			moment.s = 0.0;
			if (last_frame != from_frame && !hold)
				moment.s = saturate((flipbook_time - last_time) / (look.loop.y - last_time));
			return moment;
		}
	}
	moment.a = numbered ? first + (uint)clamp(floor(flipbook_time), 0.0, (float)(count - 1u))
	                    : particle_frame_at(first, count, flipbook_time);
	moment.b = min(moment.a + 1u, first + count - 1u);
	moment.flow = true;
	moment.s = 0.0;
	if (moment.b != moment.a && !hold) {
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
	ParticleLook look;
	uint look_index;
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
	/* a flat look's colour */
	float3 colour;
	bool flat;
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
 * right) of the quad of the particle in slot `slot`, at `now`. Returns false
 * when the particle isn't alive, or shows nothing. */
bool particle_quad(uint vertex_id, uint slot, float now, out ParticleQuad quad)
{
	quad = (ParticleQuad)0;
	ParticleRecord record = g_records[slot];
	quad.record = record;
	quad.age = now - record.born.w;
	if (!particle_alive(record, quad.age))
		return false;
	quad.look_index = record.look_b.w;
	quad.look = g_looks[quad.look_index];
	if (quad.look.frames.y == 0u)
		return false;
	quad.flat = particle_look_flat(quad.look);
	float life_fraction = quad.age / record.velocity.w;
	float2 size = particle_halves(record.look_a.x), power_roll = particle_halves(record.look_a.y);
	float2 rate_stretch = particle_halves(record.look_a.z), opacity = particle_halves(record.look_a.w);
	float2 fire = particle_halves(record.look_b.x), flipbook_time = particle_halves(record.look_b.y);
	quad.width = size.x + (size.y - size.x) * pow(life_fraction, power_roll.x);
	quad.opacity = lerp(opacity.x, opacity.y, life_fraction);
	quad.fire = lerp(fire.x, fire.y, life_fraction);
	float2 picture_min = 1e9, picture_max = -1e9;
	/* the picture's height over its width */
	float aspect = 1.0;
	quad.moment = particle_moment(quad.look, flipbook_time.x + flipbook_time.y * quad.age);
	if (quad.flat) {
		/* the whole picture of the moment, in frame A's shape */
		float2 colour_rg = particle_halves(record.look_c.x), colour_b_r = particle_halves(record.look_c.y);
		float2 colour_gb = particle_halves(record.look_c.z);
		quad.colour = lerp(float3(colour_rg, colour_b_r.x), float3(colour_b_r.y, colour_gb), life_fraction);
		float4 size = g_frames[quad.moment.a].time;
		picture_min = 0.0;
		picture_max = 1.0;
		aspect = size.z / max(size.y, 1.0);
	} else {
		/* the picture's part that shows: around both frames' crops and their fire's */
		ParticleFrame frame_a = g_frames[quad.moment.a], frame_b = g_frames[quad.moment.b];
		particle_grow(frame_a.crop, frame_a.box, picture_min, picture_max);
		particle_grow(frame_a.fire, frame_a.fire_box, picture_min, picture_max);
		if (quad.moment.s > 0.0) {
			particle_grow(frame_b.crop, frame_b.box, picture_min, picture_max);
			particle_grow(frame_b.fire, frame_b.fire_box, picture_min, picture_max);
		}
		if (any(picture_max <= picture_min))
			return false;
		picture_min /= (float)quad.look.frames.z;
		picture_max /= (float)quad.look.frames.z;
	}
	/* facing the camera, turned by its roll; stretched along its motion across the view */
	float roll = power_roll.y + rate_stretch.x * quad.age;
	if ((record.look_b.z & 2u) != 0u) {
		/* Measure the roll from the particle's up as this camera sees it, so it keeps its roll in the
		 * world. When that up points almost straight at the camera, keep the camera's up. */
		float3 up = ring_to_scene(particle_direction(record.look_c.w));
		float x = dot(up, camera_right.xyz), y = dot(up, camera_up.xyz);
		if (x * x + y * y >= 0.05 * 0.05)
			roll += atan2(-x, y);
	}
	float roll_cos = cos(roll), roll_sin = sin(roll);
	quad.toward = -camera_forward.xyz;
	quad.right = camera_right.xyz * roll_cos + camera_up.xyz * roll_sin;
	quad.up = camera_up.xyz * roll_cos - camera_right.xyz * roll_sin;
	quad.centre = origin.xyz + ring_to_scene(particle_position(record, quad.age));
	float3 middle = quad.centre;
	float half_width = 0.5 * quad.width, half_height = half_width * aspect;
	if (rate_stretch.y > 0.0) {
		float3 tail = origin.xyz + ring_to_scene(particle_position(record, max(quad.age - rate_stretch.y, 0.0)));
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
	if (((record.look_b.z & 1u) != 0u) != ((quad.look.info.y & 2u) != 0u))
		quad.right = -quad.right;
	float2 corner = float2(vertex_id & 1u, vertex_id >> 1);
	quad.picture = lerp(picture_min, picture_max, corner);
	quad.world = middle + quad.right * ((quad.picture.x - 0.5) * 2.0 * half_width) +
	             quad.up * ((0.5 - quad.picture.y) * 2.0 * half_height);
	return true;
}

#endif
