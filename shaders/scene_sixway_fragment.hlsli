/*
 * What the six-way sprites' and the particles' fragment shaders share
 * (scene_sixway_frag_impl.hlsli, scene_particles_frag_impl.hlsli): the
 * flipbook's maps and the scene's depth, at the same registers in both;
 * their output; and the reads of a stored frame's maps, of its flow, and the
 * fire ramp. Registers t6 to t8 and s6 to s8, the storage textures and the
 * storage buffers are the including shader's. It must declare its storage
 * textures after its sampled textures: the compiled shaders number the
 * storage textures in the order they're declared.
 *
 * Define SIXWAY_PAGE_SCALE and SIXWAY_FLOW_PAGE_SCALE before including it:
 * 1 / the size of the pages and of the flow pages, from the including
 * shader's block.
 */
#ifndef SCENE_SIXWAY_FRAGMENT_HLSLI
#define SCENE_SIXWAY_FRAGMENT_HLSLI

#include "scene_sixway_maps.hlsli"

/* the flipbook's maps (scene_sixway_maps.hlsli), in the order of MAP_LIGHT to MAP_FLOW in sixway_flipbook_internal.h */
Texture2DArray<float4> g_light : register(t0, space2);
Texture2DArray<float4> g_shares : register(t1, space2);
Texture2DArray<float4> g_fire : register(t2, space2);
Texture2DArray<float4> g_shape : register(t3, space2);
Texture2DArray<float4> g_flow : register(t4, space2);
/* the scene's depth (reverse-Z: 1 at the near plane, 0 for the sky), read with Load */
Texture2D<float> g_scene_depth : register(t5, space2);
SamplerState s_light : register(s0, space2);
SamplerState s_shares : register(s1, space2);
SamplerState s_fire : register(s2, space2);
SamplerState s_shape : register(s3, space2);
SamplerState s_flow : register(s4, space2);
SamplerState s_scene_depth : register(s5, space2);

struct PSOut
{
	float4 color : SV_Target0;
	float4 opacity : SV_Target1;
};

/* Recolours the fire with a ramp of `stops` stops: the fire's brightness times `inverse_peak` gives a place from 0
 * to 1, which picks a colour between the stops. The fire keeps its brightness. */
float3 fire_ramped(float3 fire, int stops, float inverse_peak, float4 ramp[8])
{
	static const float3 luminance_weights = float3(0.2126, 0.7152, 0.0722);
	float luminance = dot(fire, luminance_weights);
	if (luminance <= 0.0)
		return fire;
	float place = saturate(luminance * inverse_peak);
	float3 colour = ramp[0].rgb;
	[loop] for (int k = 1; k < stops; ++k) {
		float4 below = ramp[k - 1], above = ramp[k];
		if (place >= below.a)
			colour = lerp(below.rgb, above.rgb, saturate((place - below.a) / max(above.a - below.a, 1e-6)));
	}
	return colour * (luminance / max(dot(colour, luminance_weights), 1e-6));
}

/* A frame's motion to the next frame at the picture's point `picture_px`, in its pixels: `flow` and `flow_box` are
 * its flow and the flow's crop, `scale` the motion a stored 1 is. */
float2 flow_at(float2 picture_px, float4 flow, float4 flow_box, float scale)
{
	if (flow.w < 0.5)
		return 0.0;
	float2 inside = clamp(picture_px * 0.25 - flow_box.xy, 0.5, flow_box.zw - 0.5);
	float2 stored = g_flow.SampleLevel(s_flow, float3((flow.xy + inside) * SIXWAY_FLOW_PAGE_SCALE, flow.z), 0.0).rg;
	return (stored * 2.0 - 1.0) * scale;
}

/* A frame's shape map at `picture_px` (the share from +Z, the opacity, the smoke's start and end): read first, to
 * skip the other maps where nothing shows. No opacity outside its crop. */
float4 read_shape(float4 frame, float4 box, float2 picture_px, float2 gradient_x, float2 gradient_y, bool inside)
{
	if (!inside)
		return SIXWAY_EMPTY_SHAPE;
	return g_shape.SampleGrad(s_shape, sixway_page_uv(frame, box, picture_px, SIXWAY_PAGE_SCALE), gradient_x,
	                          gradient_y);
}

/* A frame's fire at `picture_px`, from its own crop: none outside it, or without one. */
float3 read_fire(float4 fire_frame, float4 fire_box, float2 picture_px, float2 gradient_x, float2 gradient_y)
{
	if (!sixway_in_frame(fire_frame, fire_box, picture_px))
		return 0.0;
	return g_fire
	    .SampleGrad(s_fire, sixway_page_uv(fire_frame, fire_box, picture_px, SIXWAY_PAGE_SCALE), gradient_x, gradient_y)
	    .rgb;
}

/* The rest of a frame's maps at `picture_px`, with its shape map and its fire, already read. */
SixwayMaps read_frame(float4 frame, float4 box, float2 picture_px, float2 gradient_x, float2 gradient_y, bool inside,
                      float4 shape, float3 fire)
{
	if (!inside)
		return sixway_zero();
	float3 uv = sixway_page_uv(frame, box, picture_px, SIXWAY_PAGE_SCALE);
	float3 light = g_light.SampleGrad(s_light, uv, gradient_x, gradient_y).rgb;
	float4 shares = g_shares.SampleGrad(s_shares, uv, gradient_x, gradient_y);
	return sixway_maps_of(shares, shape, light, fire);
}

#endif
