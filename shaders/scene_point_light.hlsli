/* A point light as the scene uploads it (AeronScenePointLightGPU): the
 * meshes and the fog read the same buffer. */

#ifndef AERON_SCENE_POINT_LIGHT_INCLUDED
#define AERON_SCENE_POINT_LIGHT_INCLUDED

struct PbrPointLight
{
	/* xyz: the position, w: the inverse square of the range. */
	float4 position_range;
	/* rgb: the intensity, w: the sphere's radius, negative for a one-sided
	 * light. */
	float4 color;
	/* xyz: a tube's half axis, w: its half length (zero for a sphere). A
	 * spot light's x: the offset of its falloff. */
	float4 half_axis;
	/* xyz: a one-sided or spot light's unit direction; w: the inverse of a
	 * tube's half length, or a spot light's falloff scale. A one-sided
	 * sphere has a negative color.w (its sphere radius), so spheres emitting
	 * all around never load the direction. */
	float4 direction;
};

#endif
