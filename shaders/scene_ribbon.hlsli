/*
 * Ribbons (src/scene/ribbons.c): a vertex of a ribbon, and where it goes.
 * Each point of a ribbon is two vertices, one on each side of the line.
 */
#ifndef SCENE_RIBBON_HLSLI
#define SCENE_RIBBON_HLSLI

/* RibbonVertex in ribbons.c */
struct RibbonVertex
{
	/* the point, and the points before and after it along the ribbon (the
	 * point itself at an end), in the scene */
	float3 pos : POSITION;
	float3 before : TEXCOORD0;
	float3 after : TEXCOORD1;
	/* x: -1 or 1, the vertex's side of the ribbon; y: half the ribbon's width
	 * there; z: where the point is along the picture */
	float3 edge : TEXCOORD2;
	/* rgb the colour times the opacity, a the opacity */
	float4 color : COLOR0;
	/* the picture in the pool's flat array: xy its first texel, z the layer,
	 * w its page's mip levels; and its width and height in texels */
	float4 crop : TEXCOORD3;
	float2 size : TEXCOORD4;
};

/* Where vertex `v` goes for a camera at `camera`: on its side of the line,
 * across the line from the camera. The line's direction at the point is the
 * average of the directions of its two segments. */
float3 ribbon_vertex_position(RibbonVertex v, float3 camera)
{
	float3 a = v.pos - v.before;
	float3 b = v.after - v.pos;
	float la = length(a);
	float lb = length(b);
	float3 along = float3(0.0, 0.0, 0.0);
	if (la > 1e-6)
		along += a / la;
	if (lb > 1e-6)
		along += b / lb;
	float3 across = cross(along, camera - v.pos);
	float l = length(across);
	if (l <= 1e-9)
		return v.pos;
	return v.pos + across * (v.edge.x * v.edge.y / l);
}

/* The texel of the picture at `picture`: x 0 to 1 across it, y along it, which
 * wraps; kept half a texel inside the picture. */
float2 ribbon_texel(float2 picture, float4 crop, float2 size)
{
	return crop.xy + clamp(float2(picture.x, frac(picture.y)) * size, 0.5, size - 0.5);
}

/* The mip level of the picture where `picture` changes by `dx` and `dy` from
 * one pixel to the next, before it wraps. */
float ribbon_level(float2 dx, float2 dy, float4 crop, float2 size)
{
	float footprint = max(length(dx * size), length(dy * size));
	return clamp(log2(max(footprint, 1e-6)), 0.0, crop.w - 1.0);
}

#endif
