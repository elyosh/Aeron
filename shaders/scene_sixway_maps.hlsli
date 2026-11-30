/*
 * Six-way flipbooks (src/scene/sixway_effect.c): reading a stored frame's
 * maps, for the six-way sprites (scene_sixway.hlsli) and the particles
 * (scene_particles.frag). Nothing here reads a shader's block.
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
#ifndef SCENE_SIXWAY_MAPS_HLSLI
#define SCENE_SIXWAY_MAPS_HLSLI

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

/* What the smoke of opacity `opacity` hides once cut to the share `share`. */
float sixway_cut_opacity(float opacity, float share)
{
	return 1.0 - exp2(share * log2(max(1.0 - opacity, 1e-6)));
}

#endif
