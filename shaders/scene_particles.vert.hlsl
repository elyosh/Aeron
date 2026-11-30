/*
 * Particles (src/scene/particles.c): one instance per record of the ring,
 * from its oldest particle that may be alive, as a strip of four corners.
 * A dead particle, or one whose frames show nothing, puts its four corners
 * on one point and isn't drawn.
 *
 * The light on each of the particle's six responses is worked out once per
 * corner, at the particle's centre, as for the six-way sprites but without
 * a light grid:
 *   - the sun, by the square of its direction's component on each axis, on
 *     its side;
 *   - the ambient light: the scene's diffuse environment read once along
 *     each axis;
 *   - the point lights of the cluster at the particle's centre (its screen
 *     tile and depth bin), at most PARTICLE_MAX_LIGHTS, each mixed by its
 *     direction as the sun is.
 */
#define PARTICLE_RECORDS_REGISTER t1
#define PARTICLE_FRAMES_REGISTER t2
#include "scene_particles.hlsli"
#include "scene_sixway_light.hlsli"
#define AERON_CLUSTER_UNIFORM_BINDING register(b1, space1)
#define AERON_CLUSTER_NO_FRAGMENT_BUFFERS 1
#include "scene_clustered_lights.hlsli"

#define PARTICLE_MAX_LIGHTS 32u

TextureCube<float4> g_environment : register(t0, space0);
SamplerState s_environment : register(s0, space0);
StructuredBuffer<PbrPointLight> g_point_lights : register(t3, space0);
/* the clusters' depth bins and tile masks (scene_clustered_lights.hlsli) */
StructuredBuffer<uint> g_cluster_data : register(t4, space0);

struct VSOut
{
	float4 position : SV_Position;
	/* 0 to 1 across the picture, from its top left */
	float2 picture : TEXCOORD0;
	float3 world : TEXCOORD1;
	/* x how far from frame A to frame B, y the particle's opacity, z its
	 * fire's brightness, w half its width */
	nointerpolation float4 particle : TEXCOORD2;
	/* the two frames' crops, their fire's and A's flow, as the six-way
	 * sprites' block holds them (scene_sixway.hlsli); flow.w 0 without flow */
	nointerpolation float4 frame_a : TEXCOORD3;
	nointerpolation float4 frame_a_box : TEXCOORD4;
	nointerpolation float4 frame_b : TEXCOORD5;
	nointerpolation float4 frame_b_box : TEXCOORD6;
	nointerpolation float4 fire_a : TEXCOORD7;
	nointerpolation float4 fire_a_box : TEXCOORD8;
	nointerpolation float4 fire_b : TEXCOORD9;
	nointerpolation float4 fire_b_box : TEXCOORD10;
	nointerpolation float4 flow : TEXCOORD11;
	nointerpolation float4 flow_box : TEXCOORD12;
	/* the light on the responses to +X, -X, +Y, -Y, +Z, -Z */
	nointerpolation float3 light_px : TEXCOORD13;
	nointerpolation float3 light_nx : TEXCOORD14;
	nointerpolation float3 light_py : TEXCOORD15;
	nointerpolation float3 light_ny : TEXCOORD16;
	nointerpolation float3 light_pz : TEXCOORD17;
	nointerpolation float3 light_nz : TEXCOORD18;
};

float3 environment_along(float3 world_direction)
{
	float3 local = float3(dot(world_direction, environment_basis[0].xyz), dot(world_direction, environment_basis[1].xyz),
	                      dot(world_direction, environment_basis[2].xyz));
	return max(g_environment.SampleLevel(s_environment, local, 0.0).rgb, 0.0) * ambient.rgb;
}

/* Adds `illuminance` from the direction `to_light` to the responses on its side. */
void add_light(float3 illuminance, float3 to_light, ParticleQuad quad, inout float3 plus[3], inout float3 minus[3])
{
	float3 weight_plus, weight_minus;
	sixway_weights(to_light, quad.right, quad.up, quad.toward, weight_plus, weight_minus);
	[unroll] for (int a = 0; a < 3; ++a) {
		plus[a] += illuminance * weight_plus[a];
		minus[a] += illuminance * weight_minus[a];
	}
}

/* The point lights of the cluster at `centre`, in the asset's units. */
void point_lights(float3 centre, ParticleQuad quad, inout float3 plus[3], inout float3 minus[3])
{
	float4 clip = mul(view_proj, float4(centre, 1.0));
	if (clip.w <= 0.0)
		return;
	float2 ndc = clip.xy / clip.w;
	float2 viewport_size = float2(fs_cluster_viewport_width, fs_cluster_viewport_height);
	float2 pixel = clamp(float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * viewport_size, 0.0, viewport_size - 1.0);
	uint tile_x = min((uint)pixel.x / fs_cluster_tile_size, fs_cluster_grid_x - 1u);
	uint tile_y = min((uint)pixel.y / fs_cluster_tile_size, fs_cluster_grid_y - 1u);
	uint bin = clustered_light_depth_slice(dot(centre - fs_cluster_camera_position, fs_cluster_camera_forward));
	uint bin_base = AERON_CLUSTER_BIN_WORDS * bin;
	uint mask_base = clustered_light_mask_base(tile_y * fs_cluster_grid_x + tile_x);
	uint lit_by = 0u;
	/* the spheres, the spot lights, then the tubes */
	[loop] for (uint kind = 0u; kind < 3u; ++kind) {
		uint range = g_cluster_data[bin_base + kind];
		uint first = range & 0xffffu, last = range >> 16u;
		for (uint word = first >> 5u; first <= last && word <= (last >> 5u); ++word) {
			uint mask = g_cluster_data[mask_base + word] & clustered_light_range_bits(word, first, last);
			while (mask != 0u && lit_by < PARTICLE_MAX_LIGHTS) {
				uint bit = firstbitlow(mask);
				mask &= mask - 1u;
				float3 to_light;
				float3 illuminance = point_light_at(g_point_lights[(word << 5u) + bit], kind, centre, to_light);
				add_light(illuminance * ambient.w, to_light, quad, plus, minus);
				++lit_by;
			}
		}
	}
}

VSOut main(uint vertex_id : SV_VertexID, uint instance_id : SV_InstanceID)
{
	VSOut o = (VSOut)0;
	ParticleQuad quad;
	if (!particle_quad(vertex_id, instance_id, origin.w, quad)) {
		o.position = float4(0.0, 0.0, -1.0, 1.0);
		return o;
	}
	o.position = mul(view_proj, float4(quad.world, 1.0));
	o.picture = quad.picture;
	o.world = quad.world;
	o.particle = float4(quad.moment.s, quad.opacity, quad.fire, 0.5 * quad.width);
	ParticleFrame frame_a = g_frames[quad.moment.a], frame_b = g_frames[quad.moment.b];
	o.frame_a = frame_a.crop;
	o.frame_a_box = frame_a.box;
	o.frame_b = frame_b.crop;
	o.frame_b_box = frame_b.box;
	o.fire_a = frame_a.fire;
	o.fire_a_box = frame_a.fire_box;
	o.fire_b = frame_b.fire;
	o.fire_b_box = frame_b.fire_box;
	if (flags.x > 0.5 && quad.moment.flow && quad.moment.s > 0.0) {
		o.flow = frame_a.flow;
		o.flow_box = frame_a.flow_box;
	}

	float3 plus[3] = { 0.0.xxx, 0.0.xxx, 0.0.xxx }, minus[3] = { 0.0.xxx, 0.0.xxx, 0.0.xxx };
	add_light(sun.rgb, to_sun.xyz, quad, plus, minus);
	plus[0] += environment_along(quad.right);
	minus[0] += environment_along(-quad.right);
	plus[1] += environment_along(quad.up);
	minus[1] += environment_along(-quad.up);
	plus[2] += environment_along(quad.toward);
	minus[2] += environment_along(-quad.toward);
	[branch] if (ambient.w > 0.0 && fs_cluster_point_count > 0u)
		point_lights(quad.centre, quad, plus, minus);
	o.light_px = plus[0];
	o.light_nx = minus[0];
	o.light_py = plus[1];
	o.light_ny = minus[1];
	o.light_pz = plus[2];
	o.light_nz = minus[2];
	return o;
}
