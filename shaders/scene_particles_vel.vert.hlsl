/*
 * Particles' motion vectors (src/scene/particles.c), in the depth prepass:
 * each particle's quad, as scene_particles.vert draws it, and its screen
 * motion since the previous frame, as the six-way sprites'
 * (scene_sixway_vel.vert). A corner moved with the particle's centre: its
 * size and roll over one frame are left out.
 */
#define PARTICLE_RECORDS_REGISTER t0
#define PARTICLE_FRAMES_REGISTER t1
#define PARTICLE_LOOKS_REGISTER t2
#include "scene_particles.hlsli"

struct VSOut
{
	float4 position : SV_Position;
	/* the place in the picture, in its pixels */
	float2 picture_px : TEXCOORD0;
	float2 velocity : TEXCOORD1;
	/* frame A's crop, as scene_particles.vert gives it, and the particle's opacity times its look's, as the
	 * image has them; flat 1 for a flat look's picture, whose place in picture_px is then 0 to 1 */
	nointerpolation float4 frame_a : TEXCOORD2;
	nointerpolation float4 frame_a_box : TEXCOORD3;
	nointerpolation float opacity : TEXCOORD4;
	nointerpolation float flat : TEXCOORD5;
};

VSOut main(uint vertex_id : SV_VertexID, uint instance_id : SV_InstanceID)
{
	VSOut o = (VSOut)0;
	ParticleQuad quad;
	/* unsorted: the slots from the oldest that may be alive */
	if (!particle_quad(vertex_id, ((uint)ring.x + instance_id) % (uint)ring.y, origin.w, quad)) {
		o.position = float4(0.0, 0.0, -1.0, 1.0);
		return o;
	}
	o.position = mul(view_proj, float4(quad.world, 1.0));
	o.picture_px = quad.flat ? quad.picture : quad.picture * (float)quad.look.frames.z;
	o.flat = quad.flat ? 1.0 : 0.0;
	ParticleFrame frame_a = g_frames[quad.moment.a];
	o.frame_a = frame_a.crop;
	o.frame_a_box = frame_a.box;
	o.opacity = quad.opacity * quad.look.smoke_tint.a;
	/* the corner on the previous frame; a particle born since then is where it was born */
	float age_before = max(params.y - quad.record.born.w, 0.0);
	float3 before_local = particle_position(quad.record, age_before);
	float3 corner_before = quad.world - quad.centre + prev_origin.xyz + before_local.x * prev_ring_axes[0].xyz +
	                       before_local.y * prev_ring_axes[1].xyz + before_local.z * prev_ring_axes[2].xyz;
	float4 now = params.x != 0.0 ? mul(unjittered_view_proj, float4(quad.world, 1.0))
	                             : mul(prev_view_proj, float4(quad.world, 1.0));
	float4 before = mul(prev_view_proj, float4(corner_before, 1.0));
	if (now.w > 1e-6 && before.w > 1e-6)
		o.velocity = (now.xy / now.w - before.xy / before.w) * float2(0.5, -0.5);
	return o;
}
