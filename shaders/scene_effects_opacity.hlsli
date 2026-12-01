/*
 * The effects' opacity (src/scene/effects_target.c): what is drawn after the
 * effects, and is transparent, fades behind them, as it fades by the fog.
 * Each kind of effect draws an opacity target beside its colour: the volume
 * effects, the sprites and the particles. A shader that fades by them reads
 * the three, bound by AeronSceneEffects_BindOpacity as consecutive storage
 * textures after the fog volume, with their values in the fog's block
 * (SceneFog's effects_opacity, effects_opacity_camera and effects_opacity_slots). A
 * slot holds a placeholder until its kind has finished drawing, so a kind
 * reads the targets of the kinds drawn before it, not its own.
 *
 * Per pixel, an opacity target holds 1 / the distance where the effects
 * along the ray start (red), where they end, in 256 scene units (green),
 * and their opacity (alpha). 0 is no effect. Drawing into one never reads
 * it: the start and the end are kept with MAX, and the opacities combine as
 * "under" does, in any order. The reader combines the targets the same way:
 * the nearest start, the farthest end, and the opacities combined. The
 * volume effects' target is at the march's resolution (effects_opacity.x
 * render pixels across one of its pixels), the others at the render's.
 *
 * The effects are taken as even between start and end, so something at
 * distance d has the share f = (d - start) / (end - start) of them in
 * front, clamped to 0 and 1, and keeps (1 - opacity)^f of its light. In
 * front of them it keeps all of it, behind them as much as the scene does.
 *
 * Limits: with one start and one end per pixel, something in a gap between
 * two puffs, or between two explosions on the same ray, fades as if the gap
 * were filled.
 */
#ifndef SCENE_EFFECTS_OPACITY_HLSLI
#define SCENE_EFFECTS_OPACITY_HLSLI

#include "scene_fog.hlsli"

/* Two opacity targets' values combined, as their blends would combine them. */
float4 scene_effects_opacity_combine(float4 a, float4 b)
{
	return float4(max(a.r, b.r), max(a.g, b.g), 0.0, a.a + b.a - a.a * b.a);
}

/* The effects' opacity along the ray at render pixel `pixel`: the targets
 * that the slots hold, combined. */
float4 scene_effects_opacity_at(Texture2D<float4> volumes, Texture2D<float4> sprites, Texture2D<float4> particles,
                                SceneFog fog, float2 pixel)
{
	float2 at = pixel - fog.effects_opacity.yz;
	float4 v = 0.0;
	if (fog.effects_opacity_slots.x > 0.5)
		v = scene_effects_opacity_combine(v, volumes.Load(int3((int2)floor(at / fog.effects_opacity.x), 0)));
	if (fog.effects_opacity_slots.y > 0.5)
		v = scene_effects_opacity_combine(v, sprites.Load(int3((int2)floor(at), 0)));
	if (fog.effects_opacity_slots.z > 0.5)
		v = scene_effects_opacity_combine(v, particles.Load(int3((int2)floor(at), 0)));
	return v;
}

/* How much of its light something at render pixel `pixel` and world
 * position `world` keeps through the effects in front of it. */
float scene_effects_opacity_fade(Texture2D<float4> volumes, Texture2D<float4> sprites, Texture2D<float4> particles,
                                 SceneFog fog, float2 pixel, float3 world)
{
	if (fog.effects_opacity.w < 0.5)
		return 1.0;
	float4 v = scene_effects_opacity_at(volumes, sprites, particles, fog, pixel);
	if (v.r <= 0.0 || v.a <= 0.0)
		return 1.0;
	float start = 1.0 / v.r;
	float end = max(v.g * 256.0, start);
	float f = saturate((length(world - fog.effects_opacity_camera.xyz) - start) / max(end - start, 1e-3 * start));
	/* (1 - opacity)^f; pow(0, 0) can be NaN on GPUs */
	return exp2(f * log2(max(1.0 - v.a, 1e-6)));
}

/* What the effects over a source on the sky let through at render pixel
 * `pixel`: all of them are in front. */
float scene_effects_opacity_sky(Texture2D<float4> volumes, Texture2D<float4> sprites, Texture2D<float4> particles,
                                SceneFog fog, float2 pixel)
{
	if (fog.effects_opacity.w < 0.5)
		return 1.0;
	return saturate(1.0 - scene_effects_opacity_at(volumes, sprites, particles, fog, pixel).a);
}

/* What a blended effect at `world_position`, drawn at render pixel `pixel`,
 * keeps of its light: through the fog (scene_fog_effect_transmittance) and
 * through the effects in front of it. For the shaders that do both per
 * pixel. */
float scene_effect_transmittance(Texture3D<float4> volume, Texture2D<float4> volumes, Texture2D<float4> sprites,
                                 Texture2D<float4> particles, SceneFog fog, float3 world_position, float2 pixel)
{
	return scene_fog_effect_transmittance(volume, fog, world_position) *
	       scene_effects_opacity_fade(volumes, sprites, particles, fog, pixel, world_position);
}

#endif
