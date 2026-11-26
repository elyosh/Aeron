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
 * The index (RGBA8, read at texel centres) has one texel per brick: rgb the
 * brick's slot in its atlas, a 0 for an occupied brick, or for an empty one
 * the Chebyshev distance in bricks to the nearest occupied brick of its
 * level. Each frame has a region of the index, its levels side by side
 * along u. The flame index has the same layout: rgb the brick's slot in the
 * flames atlas (r 255 for none), a the brick's densest stored density.
 */
#ifndef SCENE_VOLUME_BRICKS_HLSLI
#define SCENE_VOLUME_BRICKS_HLSLI

#define BRICK 10.0
#define SLOT 12.0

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
