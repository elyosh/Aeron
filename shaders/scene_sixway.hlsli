/*
 * Six-way sprites (src/scene/sixway_effect.c): the sprite's block, and
 * reading its frames' maps with it (scene_sixway_maps.hlsli).
 */
#ifndef SCENE_SIXWAY_HLSLI
#define SCENE_SIXWAY_HLSLI

#include "scene_fog.hlsli"
#include "scene_sixway_maps.hlsli"

/* SixwaySpriteFS in sixway_effect.c: one sprite's values, for scene_sixway.frag and scene_sixway_vel.frag. */
cbuffer Sprite : register(b0, space3)
{
	/* the two frames: xy the crop's first texel in its page, z the page, w 1
	 * when the frame has smoke */
	float4 frame_a;
	/* xy where the crop starts in the picture, zw its size, in pixels */
	float4 frame_a_box;
	float4 frame_b;
	float4 frame_b_box;
	/* frame A's flow to frame B: xy its first texel in its page, z the page,
	 * w 1 when there is one */
	float4 flow;
	/* xy where it starts in the picture at a quarter of the size, zw its
	 * size */
	float4 flow_box;
	/* x how far between the frames (0 frame A, 1 frame B), y the pictures'
	 * width in pixels, z 1 / the pages' size, w 1 / the flow pages' size */
	float4 timing;
	/* x the motion a stored 1 is, in the picture's pixels; y half the
	 * picture's width in scene units */
	float4 scales;
	/* the sprite's axes in world space: toward the picture's right (+X), its
	 * top (+Y) and the camera (+Z) */
	float4 axis_right;
	float4 axis_up;
	float4 axis_toward;
	/* rgb the sunlight on the responses to +X, -X, +Y, -Y, +Z, -Z */
	float4 sun[6];
	/* x what turns a point light's illuminance into the asset's units (0: no
	 * point lights) */
	float4 lights;
	/* xyz the camera, w its near plane */
	float4 camera;
	/* xyz the camera's forward direction */
	float4 forward;
	/* xy the viewport's first render pixel, zw the render pixels across and
	 * down one pixel of the target: 1, or about 2 for the magnified sprites
	 * drawn at half resolution (exactly the viewport's size over the half
	 * image's, which is rounded up when the viewport's size is odd) */
	float4 viewport;
	/* the colour treatment: xyz the luminance weights, w the exposure times
	 * the brightness; the tables' ranges; x 1 to apply it */
	float4 treatment_weights;
	float4 treatment_range;
	float4 treatment_on;
	/* the two frames' fire crops, as frame_a and frame_a_box (w 0 without
	 * fire) */
	float4 fire_a;
	float4 fire_a_box;
	float4 fire_b;
	float4 fire_b_box;
	/* the sprite's light grid (scene_sixway_light.hlsli):
	 *   grid_centre: xyz its centre, w 1 / its half size;
	 *   light_grid: x its cells along each axis (0 when it has no grid), yzw its first texel;
	 *   grid_scale: xyz 1 / the size of the grids' texture */
	float4 grid_centre;
	float4 light_grid;
	float4 grid_scale;
	/* the sprite's look:
	 *   smoke_tint: rgb the smoke's tint, a the opacity;
	 *   fire_tint: rgb the fire's tint times its brightness;
	 *   fire_ramp: x the number of stops (0 for no ramp), y 1 / the flipbook's brightest fire;
	 *   fire_ramp_stops: rgb each stop's colour, a its place from 0 to 1 */
	float4 smoke_tint;
	float4 fire_tint;
	float4 fire_ramp;
	float4 fire_ramp_stops[8];
	/* zero without fog */
	SceneFog fog;
};

/* A frame's motion to the next frame at the picture's point q, in its pixels. `f` and `fb` are its flow and the flow's
 * crop, laid out as `flow` and `flow_box` are. */
float2 sixway_flow_of(Texture2DArray<float4> flow_pages, SamplerState flow_sampler, float2 q, float4 f, float4 fb)
{
	if (f.w < 0.5)
		return 0.0;
	float2 quarter = q * 0.25;
	float2 inside = clamp(quarter - fb.xy, 0.5, fb.zw - 0.5);
	float2 v = flow_pages.SampleLevel(flow_sampler, float3((f.xy + inside) * timing.w, f.z), 0.0).rg;
	return (v * 2.0 - 1.0) * scales.x;
}

/* Frame A's motion to frame B at the picture's point q. */
float2 sixway_flow(Texture2DArray<float4> flow_pages, SamplerState flow_sampler, float2 q)
{
	return sixway_flow_of(flow_pages, flow_sampler, q, flow, flow_box);
}

/* Where the sprite's frames A and B read the picture's point q, timing.x of the way from A. */
SixwayAt sixway_at(float2 q, float2 motion)
{
	return sixway_at_of(q, motion, timing.x, frame_a, frame_a_box, frame_b, frame_b_box);
}

/* Two frames' start and end (-1 to 1) blended, `s` of the way from the first, weighted by their opacities oa and
 * ob, so an empty frame doesn't pull the smoke to the middle. */
float2 sixway_depth_of(float2 da, float oa, float2 db, float ob, float s)
{
	float wa = oa * (1.0 - s), wb = ob * s;
	return wa + wb > 0.0 ? (da * wa + db * wb) / (wa + wb) : lerp(da, db, s);
}

/* Frames A and B's start and end blended (sixway_depth_of), timing.x of the way from A. */
float2 sixway_depth(float2 da, float oa, float2 db, float ob)
{
	return sixway_depth_of(da, oa, db, ob, timing.x);
}

/* The smoke along the pixel's ray, as even between its start and its end (start toward the camera): only the share
 * between the near plane and the scene's depth counts, so a hull inside the smoke, or the camera, cuts it. */
struct SixwayCut
{
	float3 middle;
	float near_d, far_d, scene_d; /* view depths */
	float share;
};

SixwayCut sixway_cut(float3 world, float2 depth, float2 position, Texture2D<float> scene_depth)
{
	SixwayCut c;
	float3 start = world + axis_toward.xyz * (depth.x * scales.y);
	float3 end = world + axis_toward.xyz * (depth.y * scales.y);
	c.middle = 0.5 * (start + end);
	float depth_a = dot(start - camera.xyz, forward.xyz);
	float depth_b = dot(end - camera.xyz, forward.xyz);
	c.near_d = min(depth_a, depth_b);
	c.far_d = max(depth_a, depth_b);
	/* the scene's depth (reverse-Z: 1 at the near plane, 0 for the sky) */
	int2 pixel = (int2)(position * viewport.zw) + (int2)viewport.xy;
	float scene_z = scene_depth.Load(int3(pixel, 0));
	c.scene_d = scene_z > 0.0 ? camera.w / scene_z : 1e30;
	float slab = max(c.far_d - c.near_d, 1e-3 * max(abs(c.near_d), 1e-3));
	c.share = saturate((c.scene_d - c.near_d) / slab) - saturate((camera.w - c.near_d) / slab);
	return c;
}

#endif
