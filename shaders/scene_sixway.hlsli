/*
 * Six-way sprites (src/scene/sixway_effect.c): reading a stored frame's maps.
 *
 * A frame's maps are cropped to its smoke and packed into pages, the same
 * place in each map's texture array. A frame is read at a point of the
 * picture, in the picture's pixels (0 at its top left); outside its crop it
 * has no smoke. The crops have an empty border of 8 pixels, so reads are
 * kept 4 pixels inside them (half a texel of the coarsest of their 4
 * levels): filtering never reads the next crop.
 *
 * The maps:
 *   responses_a  +X, -X, +Y: the smoke's response to a white light of
 *                strength 1 from the right, the left and the top (grey);
 *   responses_b  -Y, +Z, -Z: from the bottom, the viewer's side, behind;
 *   fire         the fire, RGB;
 *   colour       red and blue over the luminance, 0 to 2 stored as 0 to 1
 *                (green follows from the luminance being 1), and the opacity;
 *   depth        where the smoke starts and ends, toward the viewer, over
 *                half the picture's width, -1 to 1 stored as 0 to 1.
 * The responses and the fire are in the units the volume effects draw in,
 * before their colour treatment.
 */
#ifndef SCENE_SIXWAY_HLSLI
#define SCENE_SIXWAY_HLSLI

#include "scene_fog.hlsli"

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
	/* xy the viewport's first render pixel; zw unused */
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

struct SixwayMaps
{
	float3 plus;  /* the responses to light from +X, +Y, +Z */
	float3 minus; /* from -X, -Y, -Z */
	float3 fire;
	float2 colour; /* red and blue over the luminance */
	float opacity;
	float2 depth; /* start and end, -1 to 1 */
};

SixwayMaps sixway_zero()
{
	SixwayMaps m;
	m.plus = 0.0;
	m.minus = 0.0;
	m.fire = 0.0;
	m.colour = 1.0;
	m.opacity = 0.0;
	m.depth = 0.0;
	return m;
}

SixwayMaps sixway_lerp(SixwayMaps a, SixwayMaps b, float s)
{
	SixwayMaps m;
	m.plus = lerp(a.plus, b.plus, s);
	m.minus = lerp(a.minus, b.minus, s);
	m.fire = lerp(a.fire, b.fire, s);
	m.colour = lerp(a.colour, b.colour, s);
	m.opacity = lerp(a.opacity, b.opacity, s);
	m.depth = lerp(a.depth, b.depth, s);
	return m;
}

/* Where the picture's point q (pixels) is in the pages: `frame` xy is the
 * crop's first texel in its page, z the page; `box` xy where the crop starts
 * in the picture, zw its size. `inv_page` is 1 / the page's size. */
float3 sixway_page_uv(float4 frame, float4 box, float2 q, float inv_page)
{
	float2 inside = clamp(q - box.xy, 4.0, box.zw - 4.0);
	return float3((frame.xy + inside) * inv_page, frame.z);
}

/* The red, green and blue of a pixel whose luminance is 1. */
float3 sixway_colour(float2 rb)
{
	float r = rb.x, b = rb.y;
	return max(float3(r, (1.0 - 0.2126 * r - 0.0722 * b) / 0.7152, b), 0.0);
}

/* Whether frame `frame` (crop `box`) has anything at the picture's point q: outside its crop it's empty. */
bool sixway_in_frame(float4 frame, float4 box, float2 q)
{
	return frame.w > 0.5 && all(q >= box.xy) && all(q < box.xy + box.zw);
}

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

/* Where the two frames read the picture's point q: frame A back along the motion by the share s of the gap, frame B
 * forward by the rest. */
struct SixwayAt
{
	float2 qa, qb;
	bool in_a, in_b;
};

/* Where frames `fa` and `fb` (crops `ba` and `bb`) read the picture's point q, `s` of the way from the first. */
SixwayAt sixway_at_of(float2 q, float2 motion, float s, float4 fa, float4 ba, float4 fb, float4 bb)
{
	SixwayAt at;
	at.qa = q - s * motion;
	at.qb = q + (1.0 - s) * motion;
	at.in_a = sixway_in_frame(fa, ba, at.qa);
	at.in_b = s > 0.0 && sixway_in_frame(fb, bb, at.qb);
	return at;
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
	int2 pixel = (int2)position + (int2)viewport.xy;
	float scene_z = scene_depth.Load(int3(pixel, 0));
	c.scene_d = scene_z > 0.0 ? camera.w / scene_z : 1e30;
	float slab = max(c.far_d - c.near_d, 1e-3 * max(abs(c.near_d), 1e-3));
	c.share = saturate((c.scene_d - c.near_d) / slab) - saturate((camera.w - c.near_d) / slab);
	return c;
}

/* What the smoke of opacity `opacity` hides once cut to the share `share`. */
float sixway_cut_opacity(float opacity, float share)
{
	return 1.0 - exp2(share * log2(max(1.0 - opacity, 1e-6)));
}

#endif
