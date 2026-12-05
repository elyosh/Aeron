/*
 * The light grids' jobs (src/scene/volume_effect.c), shared by the density
 * pass (scene_volume_density.comp) and the light pass
 * (scene_volume_light.comp).
 *
 * The brick reads are compiled only for the passes that ask for them, so a
 * pass declares only the textures it reads (the compilers drop unread ones,
 * which moves the textures after them):
 *   - SCENE_VOLUME_DENSITY_AT: density_at, which needs g_density_temp,
 *     g_density_fine and g_index and their samplers;
 *   - SCENE_VOLUME_TEMPERATURE_AT: temperature_at, which needs
 *     g_density_temp and g_index and their samplers.
 * Both need index_scale (xyz: 1 / the index's size in texels), declared
 * before including this file.
 */
#ifndef SCENE_VOLUME_LIGHT_JOB_HLSLI
#define SCENE_VOLUME_LIGHT_JOB_HLSLI

#include "scene_volume_bricks.hlsli"

/* The largest light grid (LIGHT_ATLAS_SIZE in volume_effect.c): the passes
 * stop there whatever the jobs say. */
#define MAX_CELLS 64

/* One explosion's light grid (VolumeLightJob in volume_effect.c). */
struct LightJob
{
	/* The box of the frame's density, in texture coordinates. */
	float4 density_min;
	float4 density_max;
	/* xyz the grid's centre in texture coordinates. */
	float4 centre;
	/* Its half size along each of its axes, in texture coordinates. */
	float4 half_size;
	/* The grid's axes in texture coordinates: axis_z is the light's direction
	 * of travel. */
	float4 axis_x;
	float4 axis_y;
	float4 axis_z;
	/* x the optical depth per unit of stored density between two cells along
	 * the light, w the scale of the stored glow. */
	float4 params;
	/* The level read: x voxels per axis, y bricks per axis, z its first texel
	 * in g_index along u (the frame's region included), w 1 for the finest
	 * level (g_density_fine). */
	float4 level;
	/* xyz the grid's first texel in g_light, w its size in cells. */
	float4 atlas_offset;
	/* x the frame's first texel in g_index along w; y, z the frame's glow
	 * tile along u and w. */
	float4 region;
	/* xyz 1 / the size in texels of the atlas the level is in. */
	float4 atlas_scale;
	/* At the finest level, the next level, which holds the temperature: x its
	 * voxels per axis, y its bricks per axis, z its first texel in g_index
	 * along u minus this level's; w 1 when it is read. */
	float4 temp_level;
	/* xyz 1 / the BC5 atlas's size in texels. */
	float4 temp_atlas;
	/* x the job's first light in g_point_lights, y how many, z metres of the
	 * simulation per texture unit, w the steps toward each light through the
	 * smoke (0: the smoke doesn't shadow them). */
	float4 point_lights;
	/* rgb turns a light's illuminance into the smoke's light, before the
	 * albedo; w the extinction per metre per unit of stored density. */
	float4 point_scale;
	/* rgb turns the environment's mean radiance into the smoke's light,
	 * before the albedo (0: no ambient light); w a cell's half width in
	 * metres, squared. */
	float4 ambient_scale;
	/* x 1 / g_tables' height, y the frame's first row, z the stored density
	 * times z is the albedo table's density coordinate. */
	float4 tables;
	/* x how many of the job's lights get shadows: the first ones, which are
	 * the brightest at its centre. */
	float4 shadows;
};

/* A point light in one explosion's texture coordinates (VolumePointLight in
 * volume_effect.c). Lengths are in metres of the simulation. */
struct PointLight
{
	/* xyz the position, w 1 / the range squared. */
	float4 position;
	/* rgb the illuminance 1 m away, w the sphere's radius squared. */
	float4 color;
	/* xyz a tube's half axis, along the texture's axes; w 1 / its half
	 * length (0 for a sphere). */
	float4 half_axis;
	/* xyz a one-sided or spot light's unit direction, along the texture's
	 * axes; w 0 for a light shining all around, 1 for a one-sided one, 2 for
	 * a spot light. */
	float4 direction;
	/* xy a spot light's cone, saturate(cos * x + y)^2; z the squared
	 * distance past which its light is too weak to count (AeronScene's
	 * weak_light): there, it's skipped. */
	float4 spot;
};

/* Point p (texture coordinates) in the job's grid, in cells: 0 to res - 1
 * on each axis. */
float3 grid_of(float3 p, LightJob job, float res)
{
	float3 q = p - job.centre.xyz;
	float3 g = float3(dot(q, job.axis_x.xyz), dot(q, job.axis_y.xyz), dot(q, job.axis_z.xyz)) + job.half_size.xyz;
	return g * (res - 1.0) / (2.0 * job.half_size.xyz);
}

/* The centre of the job's grid cell c, in texture coordinates. The cells
 * sit on the density box's faces and between them (res - 1 intervals), so
 * the march's lookups at the faces land on the outer cells' centres. c may
 * be fractional. */
float3 cell_position(float3 c, LightJob job, float res)
{
	float3 cell = 2.0 * job.half_size.xyz / (res - 1.0);
	float3 g = -job.half_size.xyz + c * cell;
	return job.centre.xyz + job.axis_x.xyz * g.x + job.axis_y.xyz * g.y + job.axis_z.xyz * g.z;
}

/* From a point to a light's nearest point (its centre for a sphere, the
 * nearest point of the segment for a tube), given `to_centre`, from the
 * point to the light's centre, in metres. */
float3 light_nearest(PointLight light, float3 to_centre)
{
	if (light.half_axis.w <= 0.0)
		return to_centre;
	float3 u = light.half_axis.xyz * light.half_axis.w;
	float half_len = 1.0 / light.half_axis.w;
	return to_centre + u * clamp(-dot(to_centre, u), -half_len, half_len);
}

#ifdef SCENE_VOLUME_DENSITY_AT
/* The job's density at p (texture coordinates), from its level. */
float density_at(float3 p, LightJob job)
{
	float3 pv = p * job.level.x;
	int3 b = volume_brick_of(pv, job.level.y);
	float3 index_uvw = (float3(b.x + job.level.z, b.y, b.z + job.region.x) + 0.5) * index_scale.xyz;
	uint4 entry = volume_index(g_index.SampleLevel(g_index_sampler, index_uvw, 0));
	if (!volume_index_occupied(entry))
		return 0.0;
	float3 uvw = volume_atlas_texel(pv, b, volume_index_slot(entry)) * job.atlas_scale.xyz;
	[branch] if (job.level.w > 0.5)
		return g_density_fine.SampleLevel(g_density_fine_sampler, uvw, 0);
	return g_density_temp.SampleLevel(g_density_temp_sampler, uvw, 0).x;
}
#endif

#ifdef SCENE_VOLUME_TEMPERATURE_AT
/* The temperature at p, from the job's level, or at the finest level from
 * the next one. 0 where that level has no brick. */
float temperature_at(float3 p, LightJob job)
{
	bool fine = job.level.w > 0.5;
	if (fine && job.temp_level.w < 0.5)
		return 0.0;
	float4 lv = fine ? float4(job.temp_level.xy, job.level.z + job.temp_level.z, 0.0) : job.level;
	float3 pv = p * lv.x;
	int3 b = volume_brick_of(pv, lv.y);
	float3 index_uvw = (float3(b.x + lv.z, b.y, b.z + job.region.x) + 0.5) * index_scale.xyz;
	uint4 entry = volume_index(g_index.SampleLevel(g_index_sampler, index_uvw, 0));
	if (!volume_index_occupied(entry))
		return 0.0;
	float3 scale = fine ? job.temp_atlas.xyz : job.atlas_scale.xyz;
	return g_density_temp.SampleLevel(g_density_temp_sampler, volume_atlas_texel(pv, b, volume_index_slot(entry)) * scale, 0).y;
}

#endif

#endif
