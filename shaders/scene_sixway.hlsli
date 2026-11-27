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

#endif
