/*
 * The bricked storage of volume effects (src/scene/volume_effect.c), shared
 * by the light pass and the march.
 *
 * Each level of a frame is cut into bricks of BRICK^3 voxels. The occupied
 * bricks are stored in the atlases as SLOT^3 texels, with a one-voxel border,
 * so trilinear filtering inside a brick never reads its neighbour in the
 * atlas:
 *   - the finest level's density in a BC4 atlas;
 *   - the coarser levels' density and temperature in a BC5 atlas;
 *   - every level's flames in a BC4 atlas, for the bricks with flames.
 * Stored values: the density over the frame's densest voxel, the temperature
 * on the tables' log scale, the flames over the flames axis's top.
 *
 * Texture axes: u, v, w are the simulation grid's z, y, x.
 *
 * The index (RGBA16, read at texel centres, volume_index) has one texel per
 * brick. An occupied brick's alpha is 0x8000, plus 0x100 when it has flames,
 * plus its densest stored density (0 to 255); its r, g and b hold its slot in
 * its atlas in the low byte and in the high byte its smoke box along u, v and
 * w: where a sample can read smoke, from the start (bits 8-11) to the end
 * (bits 12-15), in voxels from the brick's first face, none when the start
 * isn't below the end. An empty brick's alpha is 1 + how many voxels a ray
 * can go past its far side before a sample could read smoke. Each frame has a
 * region of the index, its levels side by side along u. The flame index
 * (RGBA8) has the same layout: rgb the brick's slot in the flames atlas (r 255
 * for none), a the brick's densest stored density.
 */
#ifndef SCENE_VOLUME_BRICKS_HLSLI
#define SCENE_VOLUME_BRICKS_HLSLI

#define BRICK 10.0
#define SLOT 12.0

/* An index texel, read as RGBA16 UNORM, as its integers. */
uint4 volume_index(float4 texel)
{
	return (uint4)(texel * 65535.0 + 0.5);
}

/* Whether index entry e is an occupied brick. */
bool volume_index_occupied(uint4 e)
{
	return e.a >= 32768u;
}

/* The atlas slot of occupied index entry e. */
float3 volume_index_slot(uint4 e)
{
	return (float3)(e.rgb & 255u);
}

/* The brick of level-voxel position pv (voxel centres at i + 0.5), clamped to
 * the level. */
int3 volume_brick_of(float3 pv, float bricks_per_axis)
{
	return (int3)clamp(floor(pv / BRICK), 0.0, bricks_per_axis - 1.0);
}

/* The atlas texel position, in texels, of level-voxel position pv inside
 * occupied brick b at slot `slot`. */
float3 volume_atlas_texel(float3 pv, int3 b, float3 slot)
{
	return slot * SLOT + 1.0 + (pv - b * BRICK);
}

#endif
