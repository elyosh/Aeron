#ifndef AERON_SCENE_CLUSTERED_LIGHTS_INCLUDED
#define AERON_SCENE_CLUSTERED_LIGHTS_INCLUDED

#ifdef AERON_SCENE_LIGHTING_ENVIRONMENT
#include "scene_fog.hlsli"
#endif

#ifndef AERON_CLUSTER_UNIFORM_BINDING
#define AERON_CLUSTER_UNIFORM_BINDING register(b2, space3)
#endif

cbuffer ClusteredLightUniform : AERON_CLUSTER_UNIFORM_BINDING {
	float3 fs_cluster_camera_position;
	float  fs_cluster_near_z;
	float3 fs_cluster_camera_forward;
	float  fs_cluster_slice_scale;
	float  fs_cluster_tan_h_half;
	float  fs_cluster_tan_v_half;
	float  fs_cluster_proj_x_offset;
	float  fs_cluster_proj_y_offset;
	uint   fs_cluster_viewport_x;
	uint   fs_cluster_viewport_y;
	uint   fs_cluster_viewport_width;
	uint   fs_cluster_viewport_height;
	uint   fs_cluster_grid_x;
	uint   fs_cluster_grid_y;
	uint   fs_cluster_grid_z;
	uint   fs_cluster_point_count;
	/* The point lights come as spheres, spot lights, then tubes: the low 16
	 * bits hold the first spot light's index, the high 16 bits the first
	 * tube's. */
	uint   fs_cluster_kind_starts;
	uint   fs_cluster_mask_words;
	uint   fs_cluster_tile_size;
	uint   fs_cluster_flags;
#ifdef AERON_SCENE_LIGHTING_ENVIRONMENT
	/* Image-based lighting environment (AeronScenePbrEnvironment):
	 * x = diffuse strength (0 = no diffuse cube), y = specular strength,
	 * z = specular mip count, w = reserved. The basis rows map world
	 * directions into the cubes' local frame. */
	float4 fs_environment_params;
	float4 fs_environment_basis[3];
	/* Debug material override: x = enabled, y = metallic, z = perceptual
	 * roughness. Read only by the diagnostic shader variant. */
	float4 fs_debug_material;
	/* x = emissive scale (AeronScene_SetEmissiveScale), y = radiance of an
	 * unlit image texel of 1 (AeronScene_SetImageRadiance). */
	float4 fs_emission;
	/* xy = render-target size in pixels, zw = its inverse. */
	float4 fs_render_size;
	/* The drawn object's probe set (AeronScene_AddProbeSet), read by the
	 * probe variants only: x = probe count, y = cube array mip count,
	 * zw = grid points along x and y; the strengths of the grid's light
	 * and of the reflections, in rgb (AeronScene_SetProbeTint);
	 * the rows of the world-to-model matrix (scene units to model metres);
	 * and the grid mapping g = p * scale + offset in grid texel units,
	 * scale.w = grid points along z. */
	float4 fs_probe_params;
	float4 fs_probe_diffuse;
	float4 fs_probe_specular;
	float4 fs_world_to_model[3];
	float4 fs_grid_scale;
	float4 fs_grid_offset;
	/* The probe occlusion grid: its low corner in model metres, w = 1
	 * while it applies; its cells along x, y, z, w = their size in metres. */
	float4 fs_occlusion_origin;
	float4 fs_occlusion_dims;
	/* The reflecting floor (planar_reflection.c), in model metres: its
	 * centre and half size along x and y; its height, how far from it a
	 * surface takes its reflection, 1 while the drawn instance takes it, and
	 * the reflection's mip count. While the mirrored view draws, its camera
	 * position (w = 1). Where the floor reads the reflection: x0, y0, x1,
	 * y1 in half-resolution texels. */
	float4 fs_planar_rect;
	float4 fs_planar_params;
	float4 fs_planar_eye;
	float4 fs_planar_screen;
	/* The light list of the instance being drawn (light_list.h). Only the
	 * `_list` shaders read it. x is the number of combined far lights. The
	 * indices of the near lights are sorted, so the list holds its spheres
	 * first, then its spot lights, then its tubes: y is the number of
	 * spheres, z is the number of spheres and spot lights, and w is the
	 * number of near lights. fs_light_list_indices holds up to 8 indices,
	 * two 16-bit ones in each component (light_list_index). Each combined
	 * far light takes three entries of fs_far_lights (AeronSceneFarLightGPU):
	 * its direction and how much it widens the highlight, its diffuse, and
	 * its highlight's illuminance. */
	uint4  fs_light_list;
	uint4  fs_light_list_indices;
	float4 fs_far_lights[6];
	/* The fog (scene_fog.hlsli). */
	SceneFog fs_fog;
	/* The emissive light (scene_emissive_light.hlsli): x = the animated
	 * lightmap's strength and z = its sky occlusion; y and w = the same for
	 * a static lightmap that adds its light. 0 turns one off. */
	float4 fs_emissive_light_strengths;
#endif
};

#define fs_cluster_debug_view (fs_cluster_flags & 1u)

/* The cluster build's output buffer. Lights are sorted by view depth
 * within the spheres, the spot lights and the tubes. First, per depth bin,
 * three words: the index ranges of the spheres, the spot lights and the
 * tubes that reach the bin, each first | last << 16 (first > last when
 * empty). Then, per
 * screen tile, a bitmask of the lights that reach the tile,
 * fs_cluster_mask_words words long. A light reaches a fragment if it is in
 * both its tile's mask and its bin's range. */
#define AERON_CLUSTER_BIN_WORDS 3u
#define AERON_CLUSTER_EMPTY_RANGE 0xffffu

uint clustered_light_mask_base(uint tile_index) {
	return AERON_CLUSTER_BIN_WORDS * fs_cluster_grid_z + tile_index * fs_cluster_mask_words;
}

uint clustered_light_depth_slice(float view_depth) {
	float depth       = max(view_depth, fs_cluster_near_z);
	float slice_value = log2(depth / fs_cluster_near_z) * fs_cluster_slice_scale;
	return min((uint)max(floor(slice_value), 0.0f), fs_cluster_grid_z - 1u);
}

/* The bits of a mask word that hold the lights first to last. */
uint clustered_light_range_bits(uint word, uint first, uint last) {
	uint word_first = word << 5u;
	uint lo         = first > word_first ? first - word_first : 0u;
	uint hi         = last + 1u > word_first ? last + 1u - word_first : 0u;
	uint below_hi   = hi >= 32u ? 0xffffffffu : (1u << hi) - 1u;
	uint below_lo   = lo >= 32u ? 0xffffffffu : (1u << lo) - 1u;
	return below_hi & ~below_lo;
}

#ifndef AERON_CLUSTER_NO_FRAGMENT_BUFFERS
#ifndef AERON_CLUSTER_DATA_REGISTER
#define AERON_CLUSTER_DATA_REGISTER t10
#endif
StructuredBuffer<uint> fs_cluster_data : register(AERON_CLUSTER_DATA_REGISTER, space2);

/* The fragment's lights: returns its tile's mask base, and its bin's
 * sphere, spot light and tube ranges in `ranges`. */
uint clustered_light_fragment(float2 screen_position, float3 world_position, out uint3 ranges) {
	float2 viewport_position = screen_position - float2(fs_cluster_viewport_x, fs_cluster_viewport_y);
	if (any(viewport_position < 0.0f.xx) ||
		any(viewport_position >= float2(fs_cluster_viewport_width, fs_cluster_viewport_height))) {
		ranges = uint3(AERON_CLUSTER_EMPTY_RANGE, AERON_CLUSTER_EMPTY_RANGE, AERON_CLUSTER_EMPTY_RANGE);
		return 0u;
	}
	uint  tile_x     = min((uint)viewport_position.x / fs_cluster_tile_size, fs_cluster_grid_x - 1u);
	uint  tile_y     = min((uint)viewport_position.y / fs_cluster_tile_size, fs_cluster_grid_y - 1u);
	float view_depth = dot(world_position - fs_cluster_camera_position, fs_cluster_camera_forward);
	uint  bin        = clustered_light_depth_slice(view_depth);
	uint  base       = AERON_CLUSTER_BIN_WORDS * bin;
	ranges = uint3(fs_cluster_data[base], fs_cluster_data[base + 1u], fs_cluster_data[base + 2u]);
	return clustered_light_mask_base(tile_y * fs_cluster_grid_x + tile_x);
}

uint clustered_light_range_count(uint range, uint mask_base) {
	uint first = range & 0xffffu;
	uint last  = range >> 16u;
	uint count = 0u;
	for (uint word = first >> 5u; first <= last && word <= (last >> 5u); ++word) {
		count += countbits(fs_cluster_data[mask_base + word] & clustered_light_range_bits(word, first, last));
	}
	return count;
}

float3 clustered_light_debug_color(float2 screen_position, float3 world_position) {
	if (fs_cluster_point_count == 0u)
		return 0.0f.xxx;
	uint3 ranges;
	uint  mask_base = clustered_light_fragment(screen_position, world_position, ranges);
	uint  count     = clustered_light_range_count(ranges.x, mask_base) + clustered_light_range_count(ranges.y, mask_base) +
				  clustered_light_range_count(ranges.z, mask_base);
	if (count > 32u)
		return float3(1.0f, 0.0f, 0.0f);
	if (count > 16u)
		return float3(1.0f, 0.35f, 0.0f);
	if (count > 8u)
		return float3(1.0f, 0.9f, 0.0f);
	if (count > 4u)
		return float3(0.1f, 1.0f, 0.1f);
	if (count > 0u)
		return float3(0.1f, 0.35f, 1.0f);
	return 0.0f.xxx;
}
#endif

#endif
