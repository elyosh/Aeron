/*
 * Six-way sprites' light grids (src/scene/sixway_effect.c): what the
 * grid pass (scene_sixway_light.comp) and the sprites (scene_sixway.frag)
 * share.
 *
 * A sprite's grid has n cells along each of the sprite's axes (right, up,
 * toward the camera). It covers the smoke: half the picture's width each
 * way from the sprite's centre. n is SIXWAY_GRID for a sprite that is large
 * on screen, and smaller for smaller sprites, down to 1 cell at the centre.
 * Each cell holds the light that the sprite's point lights give each of its
 * six responses, in RGB: 18 values in SIXWAY_GRID_TEXELS texels, which are
 * side by side along x, n texels apart. All the grids of the frame are
 * packed into one texture, and each starts at its own first texel.
 */
#ifndef SCENE_SIXWAY_LIGHT_HLSLI
#define SCENE_SIXWAY_LIGHT_HLSLI

#include "scene_point_light.hlsli"

#define SIXWAY_GRID 16
#define SIXWAY_GRID_TEXELS 5

#define AERON_LIGHT_KIND_SPHERE 0u
#define AERON_LIGHT_KIND_SPOT 1u
#define AERON_LIGHT_KIND_TUBE 2u

/* A point light's illuminance at p, and the direction toward it. As the
 * mesh shaders light a surface facing the light (scene_pbr_lighting.hlsli),
 * without the surface: spheres and spot lights from their centre, tubes
 * with their light spread evenly along them, toward their nearest point. */
float3 point_light_at(PbrPointLight light, uint kind, float3 p, out float3 L)
{
	float3 to_centre = light.position_range.xyz - p;
	float source_r = abs(light.color.w);
	float3 to_near = to_centre;
	float inv_d2 = 0.0;
	if (kind == AERON_LIGHT_KIND_TUBE) {
		/* s runs along the axis from the point of its line nearest p, at
		 * distance h: the integral of 1 / (h^2 + s^2) is atan(s / h) / h */
		float half_len = light.half_axis.w;
		float3 u = light.half_axis.xyz * light.direction.w;
		float t0 = -dot(to_centre, u);
		to_near = to_centre + u * clamp(t0, -half_len, half_len);
		float3 perp = to_centre + u * t0;
		float h = sqrt(dot(perp, perp) + source_r * source_r);
		inv_d2 = (atan((half_len - t0) / h) - atan((-half_len - t0) / h)) / h * (0.5 * light.direction.w);
	}
	float d2 = dot(to_near, to_near);
	float q2 = d2 * light.position_range.w;
	L = to_near * rsqrt(max(d2, 1e-6));
	if (!(q2 < 1.0))
		return 0.0;
	if (kind != AERON_LIGHT_KIND_TUBE) {
		float near_d = max(sqrt(d2), source_r);
		inv_d2 = 1.0 / (near_d * near_d);
	}
	float e = (1.0 - q2 * q2) * inv_d2;
	if (kind == AERON_LIGHT_KIND_SPOT) {
		float cone = saturate(-dot(light.direction.xyz, L) * light.direction.w + light.half_axis.x);
		e *= cone * cone;
	} else if (light.color.w < 0.0) {
		e *= saturate(-dot(light.direction.xyz, L));
	}
	return light.color.rgb * e;
}

/* The weights of a light from direction L (toward it) on the responses to +X, +Y, +Z (plus) and -X, -Y, -Z (minus):
 * the squares of its direction's components in the sprite's axes, on its side. */
void sixway_weights(float3 L, float3 right, float3 up, float3 toward, out float3 plus, out float3 minus)
{
	float3 d = float3(dot(L, right), dot(L, up), dot(L, toward));
	float3 w = d * d;
	plus = w * step(0.0, d);
	minus = w - plus;
}

#endif
