/*
 * The explosions' image (src/scene/explosions.c): one instance of six
 * vertices, two triangles, for each entry of the view's sorted list,
 * nearest first:
 *   - a particle of the ring: the part of its picture where its frames show
 *     something (scene_particles.hlsli);
 *   - a cell of a six-way sprite (SIXWAY_ENTRY): a rectangle of its picture
 *     where either frame of its step has something (NAME_cells.bin), or one
 *     rectangle around them. scene_explosions_cells.comp lists each sprite's
 *     cells as instances of their own.
 *
 * The light on each of the six responses:
 *   - a particle's is worked out here, at its centre: the sun, by the square
 *     of its direction's component on each axis on its side; the ambient
 *     light, the scene's diffuse environment read once along each axis; and
 *     the point lights of the cluster at its centre, at most
 *     PARTICLE_MAX_LIGHTS, each mixed by its direction as the sun is. All
 *     times its look's smoke lighting;
 *   - a six-way sprite's is only the ambient light: the fragment shader adds
 *     the sun and its light grid.
 */
#define PARTICLE_RECORDS_REGISTER t1
#define PARTICLE_FRAMES_REGISTER t2
#define PARTICLE_LOOKS_REGISTER t3
#include "scene_particles.hlsli"
#include "scene_sixway.hlsli"
#include "scene_sixway_light.hlsli"
#define AERON_CLUSTER_UNIFORM_BINDING register(b1, space1)
#define AERON_CLUSTER_NO_FRAGMENT_BUFFERS 1
#include "scene_clustered_lights.hlsli"

#define PARTICLE_MAX_LIGHTS 32u
/* the bit of a sorted entry's slot that makes it a six-way sprite */
#define SIXWAY_ENTRY 0x80000000u

TextureCube<float4> g_environment : register(t0, space0);
SamplerState s_environment : register(s0, space0);
/* the pool's cells: x0, y0, x1, y1 in cells, a byte each, the ends excluded */
StructuredBuffer<uint> g_cells : register(t4, space0);
/* the instances in the sorted order: x a six-way sprite's cell, y the particle's slot or SIXWAY_ENTRY + the
 * sprite. Without six-way sprites, the sort's entries, whose x is their key. */
StructuredBuffer<uint2> g_order : register(t5, space0);
StructuredBuffer<SixwaySpriteVS> g_sprites : register(t6, space0);
StructuredBuffer<PbrPointLight> g_point_lights : register(t7, space0);
/* the clusters' depth bins and tile masks (scene_clustered_lights.hlsli) */
StructuredBuffer<uint> g_cluster_data : register(t8, space0);

struct VSOut
{
	float4 position : SV_Position;
	/* 0 to 1 across the picture, from its top left */
	float2 picture : TEXCOORD0;
	float3 world : TEXCOORD1;
	/* a particle's: x how far from frame A to frame B, y its opacity, z its
	 * fire's brightness, w half its width */
	nointerpolation float4 particle : TEXCOORD2;
	/* x 1 for a six-way sprite, + 2 when a particle moves its frames along
	 * their flow; a particle's frames A and B (in the pool's frames) and its
	 * look, or a six-way sprite's index */
	nointerpolation uint4 ids : TEXCOORD3;
	/* the light on the responses to +X, -X, +Y, -Y, +Z, -Z */
	nointerpolation float3 light_px : TEXCOORD4;
	nointerpolation float3 light_nx : TEXCOORD5;
	nointerpolation float3 light_py : TEXCOORD6;
	nointerpolation float3 light_ny : TEXCOORD7;
	nointerpolation float3 light_pz : TEXCOORD8;
	nointerpolation float3 light_nz : TEXCOORD9;
};

/* The environment's radiance along a world direction, times `scale`. */
float3 environment_along(float3 world_direction, float3 scale)
{
	float3 local = float3(dot(world_direction, environment_basis[0].xyz), dot(world_direction, environment_basis[1].xyz),
	                      dot(world_direction, environment_basis[2].xyz));
	return max(g_environment.SampleLevel(s_environment, local, 0.0).rgb, 0.0) * scale;
}

/* Adds `illuminance` from the direction `to_light` to the responses on its side, for axes right, up, toward. */
void add_light(float3 illuminance, float3 to_light, float3 right, float3 up, float3 toward, inout float3 plus[3],
               inout float3 minus[3])
{
	float3 weight_plus, weight_minus;
	sixway_weights(to_light, right, up, toward, weight_plus, weight_minus);
	[unroll] for (int a = 0; a < 3; ++a) {
		plus[a] += illuminance * weight_plus[a];
		minus[a] += illuminance * weight_minus[a];
	}
}

/* The point lights of the cluster at `centre`, in the asset's units, times `scale`. */
void point_lights(float3 centre, ParticleQuad quad, float scale, inout float3 plus[3], inout float3 minus[3])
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
				add_light(illuminance * scale, to_light, quad.right, quad.up, quad.toward, plus, minus);
				++lit_by;
			}
		}
	}
}

void set_lights(inout VSOut o, float3 plus[3], float3 minus[3])
{
	o.light_px = plus[0];
	o.light_nx = minus[0];
	o.light_py = plus[1];
	o.light_ny = minus[1];
	o.light_pz = plus[2];
	o.light_nz = minus[2];
}

/* Vertex `vertex_id` of cell `cell` of six-way sprite `sprite`: two triangles from the cell's corners (top left,
 * top right, bottom right) and (top left, bottom right, bottom left). */
VSOut sixway_vertex(uint vertex_id, uint sprite, uint cell)
{
	VSOut o = (VSOut)0;
	SixwaySpriteVS s = g_sprites[sprite];
	static const uint index[6] = { 0, 1, 2, 0, 2, 3 };
	uint c = index[vertex_id];
	float2 uv;
	if (s.cells.z > 0.5) {
		uv = float2(c == 1 || c == 2 ? s.bounds.z : s.bounds.x, c >= 2 ? s.bounds.w : s.bounds.y);
	} else {
		uint rect = g_cells[(uint)s.cells.x + cell];
		float2 lo = float2(rect & 0xffu, (rect >> 8) & 0xffu), hi = float2((rect >> 16) & 0xffu, rect >> 24);
		uv = float2(c == 1 || c == 2 ? hi.x : lo.x, c >= 2 ? hi.y : lo.y) * s.cells.y;
	}
	/* on the picture's quad: from its top left along its top and its left side */
	o.world = s.corners[0].xyz + uv.x * (s.corners[1].xyz - s.corners[0].xyz) + uv.y * (s.corners[3].xyz - s.corners[0].xyz);
	o.position = mul(view_proj, float4(o.world, 1.0));
	o.picture = uv;
	o.ids = uint4(1u, sprite, 0u, 0u);
	float3 plus[3], minus[3];
	plus[0] = environment_along(s.axis_right.xyz, s.ambient.rgb);
	minus[0] = environment_along(-s.axis_right.xyz, s.ambient.rgb);
	plus[1] = environment_along(s.axis_up.xyz, s.ambient.rgb);
	minus[1] = environment_along(-s.axis_up.xyz, s.ambient.rgb);
	plus[2] = environment_along(s.axis_toward.xyz, s.ambient.rgb);
	minus[2] = environment_along(-s.axis_toward.xyz, s.ambient.rgb);
	set_lights(o, plus, minus);
	return o;
}

VSOut main(uint vertex_id : SV_VertexID, uint instance_id : SV_InstanceID)
{
	VSOut o = (VSOut)0;
	o.position = float4(0.0, 0.0, -1.0, 1.0);
	uint2 entry = g_order[instance_id];
	if ((entry.y & SIXWAY_ENTRY) != 0u)
		return sixway_vertex(vertex_id, entry.y & ~SIXWAY_ENTRY, entry.x);
	/* two triangles: top left, top right, bottom left; bottom left, top right, bottom right */
	static const uint corner[6] = { 0, 1, 2, 2, 1, 3 };
	ParticleQuad quad;
	if (!particle_quad(corner[vertex_id], entry.y, origin.w, quad))
		return o;
	o.position = mul(view_proj, float4(quad.world, 1.0));
	o.picture = quad.picture;
	o.world = quad.world;
	o.particle = float4(quad.moment.s, quad.opacity, quad.fire, 0.5 * quad.width);
	const bool flows = (quad.look.info.y & 1u) != 0u && quad.moment.flow && quad.moment.s > 0.0;
	o.ids = uint4(flows ? 2u : 0u, quad.moment.a, quad.moment.b, quad.look_index);

	float3 plus[3] = { 0.0.xxx, 0.0.xxx, 0.0.xxx }, minus[3] = { 0.0.xxx, 0.0.xxx, 0.0.xxx };
	add_light(sun.rgb, to_sun.xyz, quad.right, quad.up, quad.toward, plus, minus);
	plus[0] += environment_along(quad.right, ambient.rgb);
	minus[0] += environment_along(-quad.right, ambient.rgb);
	plus[1] += environment_along(quad.up, ambient.rgb);
	minus[1] += environment_along(-quad.up, ambient.rgb);
	plus[2] += environment_along(quad.toward, ambient.rgb);
	minus[2] += environment_along(-quad.toward, ambient.rgb);
	[branch] if (ambient.w > 0.0 && fs_cluster_point_count > 0u)
		point_lights(quad.centre, quad, ambient.w, plus, minus);
	/* the look's smoke lighting multiplies every light on the smoke */
	float smoke_lighting = quad.look.loop.z;
	[unroll] for (int a = 0; a < 3; ++a) {
		plus[a] *= smoke_lighting;
		minus[a] *= smoke_lighting;
	}
	set_lights(o, plus, minus);
	return o;
}
