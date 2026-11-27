/*
 * Six-way sprites (src/scene/sixway_effect.c): one sprite's quad, two
 * triangles from SV_VertexID, and the ambient light on each of its six
 * responses.
 *
 * The ambient light is the scene's diffuse environment. The responses are
 * mixed by the squares of the light's direction in the sprite's axes, so
 * each takes a third of the sphere on its side (2 pi / 3 of solid angle,
 * weighted). The environment is read once along each axis: it's already
 * blurred over the hemisphere around it.
 */

cbuffer SixwayVS : register(b0, space1)
{
	row_major float4x4 view_proj;
	/* the picture's corners in world space: top left, top right, bottom
	 * right, bottom left */
	float4 corners[4];
	/* the sprite's axes in world space: toward the picture's right (+X), its
	 * top (+Y) and the camera (+Z) */
	float4 axis_right;
	float4 axis_up;
	float4 axis_toward;
	/* the rows that turn a world direction into the environment cube's */
	float4 environment_basis[3];
	/* rgb what turns the environment's radiance into light on a response,
	 * in the asset's units (0 without an environment) */
	float4 ambient;
};

TextureCube<float4> g_environment : register(t0, space0);
SamplerState s_environment : register(s0, space0);

struct VSOut
{
	float4 position : SV_Position;
	/* 0 to 1 across the picture, from its top left */
	float2 picture : TEXCOORD0;
	float3 world : TEXCOORD1;
	/* the ambient light on the responses to +X, -X, +Y, -Y, +Z, -Z */
	nointerpolation float3 ambient_px : TEXCOORD2;
	nointerpolation float3 ambient_nx : TEXCOORD3;
	nointerpolation float3 ambient_py : TEXCOORD4;
	nointerpolation float3 ambient_ny : TEXCOORD5;
	nointerpolation float3 ambient_pz : TEXCOORD6;
	nointerpolation float3 ambient_nz : TEXCOORD7;
};

float3 environment_along(float3 world_direction)
{
	float3 local = float3(dot(world_direction, environment_basis[0].xyz), dot(world_direction, environment_basis[1].xyz),
	                      dot(world_direction, environment_basis[2].xyz));
	return max(g_environment.SampleLevel(s_environment, local, 0.0).rgb, 0.0) * ambient.rgb;
}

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
	o.ambient_px = environment_along(axis_right.xyz);
	o.ambient_nx = environment_along(-axis_right.xyz);
	o.ambient_py = environment_along(axis_up.xyz);
	o.ambient_ny = environment_along(-axis_up.xyz);
	o.ambient_pz = environment_along(axis_toward.xyz);
	o.ambient_nz = environment_along(-axis_toward.xyz);
	return o;
}
