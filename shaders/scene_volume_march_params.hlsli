/*
 * One volume effect's march settings (VolumeMarchUniforms in src/scene/volume_effect.c), for the fragment and compute
 * marches (scene_volume_march.hlsli), which declare where they come from before including the march.
 */
#ifndef SCENE_VOLUME_MARCH_PARAMS_HLSLI
#define SCENE_VOLUME_MARCH_PARAMS_HLSLI

#include "scene_fog.hlsli"

struct VolumeMarchParams
{
	/* The camera in texture coordinates (the domain is 0..1). */
	float4 camera_tex;
	/* A pixel's ray, in the volume's axes (the simulation grid's x, y, z, in
	 * metres): forward + ndc.x * right + ndc.y * up, one unit of view depth
	 * long. */
	float4 ray_forward;
	float4 ray_right;
	float4 ray_up;
	/* x 2 / the march target's width, y 2 / its height, z g_depth's pixels
	 * per march pixel along each axis, w the depth's near plane over the
	 * explosion's scale (metres of the simulation per unit of view depth,
	 * times the depth value). */
	float4 viewport;
	/* xy g_depth's first pixel for this march, zw its size. */
	float4 depth_rect;
	/* The box of this frame's density, in texture coordinates. */
	float4 density_min;
	float4 density_max;
	/* x the step in metres, y the extinction per unit of stored density and
	 * metre, z texture units per metre, w the largest optical depth in
	 * g_light_lut. */
	float4 march;
	/* The level: x voxels per axis, y bricks per axis, z its first texel in
	 * g_index along u (the frame's region included), w a brick's size in
	 * metres. */
	float4 level;
	/* xyz 1 / the size in texels of the atlas this level's density and
	 * temperature are in (the BC5 one, or at the finest level the BC4 one). */
	float4 atlas;
	/* xyz 1 / the flames atlas's size in texels. */
	float4 flame_atlas;
	/* xyz 1 / the BC5 atlas's size, for the temperature at the finest level. */
	float4 temp_atlas;
	/* The direction toward the sun, in the volume's axes. */
	float4 to_light;
	/* The position in the light atlas of texture coordinates p:
	 * (dot(p, light_x), dot(p, light_y), dot(p, light_z)) + light_origin. It
	 * puts the faces of the density's box on the centres of the outer cells
	 * of this explosion's grid, so filtering never reads the next grid. */
	float4 light_origin;
	float4 light_x;
	float4 light_y;
	float4 light_z;
	/* xyz 1 / g_index's size in texels, w the frame's first texel in it
	 * along w. */
	float4 index_scale;
	/* x the optical depth a step may reach at a brick's densest point before
	 * steps get longer: a brick whose densest point stays under it with a
	 * step of 2 or 4 is marched with that step (0: always the base step).
	 * Behind smoke (other explosions' and this one's), the limit is
	 * divided by what it lets through, and where that is less than half, a
	 * step of 8 is allowed. z
	 * the width of the sample offsets, in voxels (0: none, at most 1); see
	 * main. w the stored density times w is the albedo table's density
	 * coordinate. */
	float4 thin;
	/* The frame's rows in g_tables (24) and g_light_lut (32): x 1 / g_tables'
	 * height, y its first row; z 1 / g_light_lut's height, w its first row. */
	float4 tables;
	/* At the finest level, the next level, which holds the temperature: x its
	 * voxels per axis, y its bricks per axis, z its first texel in g_index
	 * along u minus this level's; w 1 when this is the finest level. A brick
	 * of this level lies inside one brick of the next, so one index read per
	 * brick finds it. */
	float4 temp_level;
	/* rgb the sunlight on the smoke, relative to the light it was fitted
	 * under (the sun's colour times smoke_lighting). */
	float4 light_scale;
	/* For the fog, in the scene's space: the camera, a pixel's ray as
	 * world_forward + ndc.x * world_right + ndc.y * world_up, and the
	 * explosion's centre. */
	float4 world_camera;
	float4 world_forward;
	float4 world_right;
	float4 world_up;
	float4 world_centre;
	/* x the scene units per metre of the simulation, for the layer's
	 * distances */
	float4 layer;
	/* x 1 when the fragment march's g_occlusion says which pixels to march; y
	 * the share of the pixel under which a ray stops (OCCLUSION_CUT); z for
	 * the compute march, 1 when the explosion's level is in its asset's
	 * textures, 0 in the streaming pool's */
	float4 occlusion;
	/* zero without fog */
	SceneFog fog;
};

#endif
