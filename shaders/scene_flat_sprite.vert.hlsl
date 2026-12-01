/*
 * Flat sprites (src/scene/sixway_effect.c), drawn with the six-way sprites
 * into their off-screen buffer: the picture's quad from SV_VertexID, two
 * triangles.
 */

cbuffer FlatSpriteVS : register(b0, space1)
{
	row_major float4x4 view_proj;
	/* the picture's corners in world space: top left, top right, bottom
	 * right, bottom left */
	float4 corners[4];
};

struct VSOut
{
	float4 position : SV_Position;
	/* 0 to 1 across the picture, from its top left */
	float2 picture : TEXCOORD0;
	float3 world : TEXCOORD1;
};

VSOut main(uint vid : SV_VertexID)
{
	/* (top left, top right, bottom right) and (top left, bottom right, bottom left) */
	static const uint index[6] = { 0, 1, 2, 0, 2, 3 };
	static const float2 uv[4] = { float2(0.0, 0.0), float2(1.0, 0.0), float2(1.0, 1.0), float2(0.0, 1.0) };
	uint c = index[vid % 6];
	VSOut o;
	o.world = corners[c].xyz;
	o.position = mul(view_proj, float4(o.world, 1.0));
	o.picture = uv[c];
	return o;
}
