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
	/* the frame's crop in the flat array and its box in the picture, as the
	 * pool gives them (scene_flat_frame.hlsli), and the picture's width and
	 * height in pixels */
	float4 crop : TEXCOORD3;
	float4 box : TEXCOORD4;
	float2 size : TEXCOORD5;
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

/* The point of the picture at `picture`, in its pixels: x goes from 0 to 1
 * across the picture, and y along it, wrapping. */
float2 ribbon_point(float2 picture, float2 size)
{
	return float2(picture.x, frac(picture.y)) * size;
}

#endif
