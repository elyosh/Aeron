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
	/* x the pictures' width in pixels, y 1 / the pages' size, z 1 / the flow
	 * pages' size, w the motion a stored 1 is, in the picture's pixels */
	float4 timing;
	/* xyz the camera, w its near plane */
	float4 camera;
	/* xyz the camera's forward direction, w the blend's reference distance */
	float4 forward;
	/* xy the viewport's first render pixel */
	float4 viewport;
	/* the flipbook's colour treatment: xyz the luminance weights, w the
	 * exposure times the brightness; the tables' ranges; x 1 to apply it */
	float4 treatment_weights;
	float4 treatment_range;
	float4 treatment_on;
	/* the look, as the six-way sprites' (scene_sixway.hlsli) */
	float4 smoke_tint;
	float4 fire_tint;
	float4 fire_ramp;
	float4 fire_ramp_stops[8];
	/* zero without fog */
	SceneFog fog;
};

#endif
