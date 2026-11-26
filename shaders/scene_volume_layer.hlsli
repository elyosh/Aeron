/*
 * The explosion layer (src/scene/volume_effect.c): what is drawn after the
 * explosions, and is transparent, fades by the smoke between the camera and
 * itself, as it fades by the fog. Its values come in the fog's block
 * (SceneFog's volume_layer and volume_layer_camera), and the layer is bound
 * as a storage texture beside the fog volume (AeronSceneVolumeFx_BindLayer).
 *
 * The march writes the layer at its reduced resolution: per pixel, 1 / the
 * distance where the explosions' smoke starts along the ray (red), where it
 * ends, in 256 scene units (green), and its opacity (alpha). 0 is no smoke.
 * The smoke is taken as even between start and end, so something at
 * distance d has the share f = (d - start) / (end - start) of it in front,
 * clamped to 0 and 1, and keeps (1 - opacity)^f of its light. In front of
 * the smoke it keeps all of it, behind it as much as the scene does.
 *
 * Limits: with one start and one end per pixel, something in a gap between
 * two puffs, or between two explosions on the same ray, fades as if the gap
 * were smoke.
 */
#ifndef SCENE_VOLUME_LAYER_HLSLI
#define SCENE_VOLUME_LAYER_HLSLI

#include "scene_fog.hlsli"

/* How much of its light something at render pixel `pixel` and world
 * position `world` keeps through the explosions' smoke in front of it. */
float scene_volume_layer_fade(Texture2D<float4> layer, SceneFog fog, float2 pixel, float3 world)
{
	if (fog.volume_layer.w < 0.5)
		return 1.0;
	int2 texel = (int2)floor((pixel - fog.volume_layer.yz) / fog.volume_layer.x);
	float4 v = layer.Load(int3(texel, 0));
	if (v.r <= 0.0 || v.a <= 0.0)
		return 1.0;
	float start = 1.0 / v.r;
	float end = max(v.g * 256.0, start);
	float f = saturate((length(world - fog.volume_layer_camera.xyz) - start) / max(end - start, 1e-3 * start));
	/* (1 - opacity)^f; pow(0, 0) can be NaN on GPUs */
	return exp2(f * log2(max(1.0 - v.a, 1e-6)));
}

/* What the smoke over a source on the sky lets through at render pixel
 * `pixel`: all of it is in front. */
float scene_volume_layer_sky(Texture2D<float4> layer, SceneFog fog, float2 pixel)
{
	if (fog.volume_layer.w < 0.5)
		return 1.0;
	int2 texel = (int2)floor((pixel - fog.volume_layer.yz) / fog.volume_layer.x);
	return saturate(1.0 - layer.Load(int3(texel, 0)).a);
}

/* What a blended effect at `world_position`, drawn at render pixel `pixel`,
 * keeps of its light: through the fog (scene_fog_effect_transmittance) and
 * through the explosions' smoke. For the shaders that do both per pixel. */
float scene_effect_transmittance(Texture3D<float4> volume, Texture2D<float4> layer, SceneFog fog,
                                 float3 world_position, float2 pixel)
{
	return scene_fog_effect_transmittance(volume, fog, world_position) *
	       scene_volume_layer_fade(layer, fog, pixel, world_position);
}

#endif
