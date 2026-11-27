/*
 * Six-way sprites' motion vectors (src/scene/sixway_effect.c), in the depth
 * prepass: the sprite's quad from SV_VertexID, as scene_sixway.vert draws
 * it, and its screen motion from its corners on the previous frame, as the
 * billboards' (scene_billboard3d_vel.vert).
 */

cbuffer SixwayVelVS : register(b0, space1)
{
	row_major float4x4 view_proj;
	row_major float4x4 unjittered_view_proj;
	row_major float4x4 prev_view_proj;
	/* x 1 when the motion includes the camera's (camera_mb) */
	float4 params;
	/* the picture's corners now and on the previous frame: top left, top
	 * right, bottom right, bottom left */
	float4 corners[4];
	float4 prev_corners[4];
};

struct VSOut
{
	float4 position : SV_Position;
	float2 picture : TEXCOORD0;
	float2 velocity : TEXCOORD1;
};

VSOut main(uint vid : SV_VertexID)
{
	static const uint index[6] = { 0, 1, 2, 0, 2, 3 };
	static const float2 uv[4] = { float2(0.0, 0.0), float2(1.0, 0.0), float2(1.0, 1.0), float2(0.0, 1.0) };
	uint c = index[vid % 6];
	float3 p = corners[c].xyz;
	VSOut o;
	o.position = mul(view_proj, float4(p, 1.0));
	o.picture = uv[c];
	float4 now = params.x != 0.0 ? mul(unjittered_view_proj, float4(p, 1.0)) : mul(prev_view_proj, float4(p, 1.0));
	float4 before = mul(prev_view_proj, float4(prev_corners[c].xyz, 1.0));
	o.velocity = 0.0;
	if (now.w > 1e-6 && before.w > 1e-6)
		o.velocity = (now.xy / now.w - before.xy / before.w) * float2(0.5, -0.5);
	return o;
}
