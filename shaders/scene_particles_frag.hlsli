/*
 * Particles (src/scene/particles.c): the fragment shaders' block, the same
 * for scene_particles.frag and scene_particles_vel.frag.
 */
#ifndef SCENE_PARTICLES_FRAG_HLSLI
#define SCENE_PARTICLES_FRAG_HLSLI

#include "scene_fog.hlsli"

/* PartFS in particles.c */
cbuffer ParticlesFS : register(b0, space3)
{
	/* x 1 / the pool's pages' size, y 1 / its flow pages' size, z the
	 * explosions' brightness, which multiplies each flipbook's exposure,
	 * w 1 / the size of the flat array's layers */
	float4 pages;
	/* xyz the camera, w its near plane */
	float4 camera;
	/* xyz the camera's forward direction */
	float4 forward;
	/* xy the viewport's first render pixel, z what a flat look's colour is
	 * multiplied by: the scene's image radiance, as for its other unlit
	 * images */
	float4 viewport;
	/* x 1 / the size of the flat flows' layers */
	float4 flat_flows;
	/* zero without fog */
	SceneFog fog;
};

#endif
