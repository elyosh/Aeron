/*
 * Ribbons' velocity (src/scene/ribbons.c): the same vertices as
 * scene_ribbon.vert, with the camera's motion only. A ribbon's points stay
 * where they were made, so its vertices are taken as still:
 *   vel = (ndc_now - ndc_prev) * (0.5, -0.5)
 * as for the billboards (scene_billboard3d_vel.vert). With params.x 0, the
 * "now" end goes through the previous camera too, so nothing is left.
 */
#include "scene_ribbon.hlsli"

/* RibbonVelVS in ribbons.c */
cbuffer RibbonVelVS : register(b0, space1)
{
	row_major float4x4 view_proj;
	row_major float4x4 unjittered_view_proj;
	row_major float4x4 prev_view_proj;
	/* x camera_mb */
	float4 params;
	/* xyz the camera, in the scene */
	float4 camera;
};

struct VSOut
{
	float4 position : SV_Position;
	float2 picture : TEXCOORD0;
	float2 vel : TEXCOORD1;
	float opacity : TEXCOORD2;
	nointerpolation float4 crop : TEXCOORD3;
	nointerpolation float4 box : TEXCOORD4;
	nointerpolation float2 size : TEXCOORD5;
};

VSOut main(RibbonVertex v)
{
	VSOut o;
	float3 world = ribbon_vertex_position(v, camera.xyz);
	o.position = mul(view_proj, float4(world, 1.0));
	o.picture = float2(v.edge.x > 0.0 ? 1.0 : 0.0, v.edge.z);
	o.opacity = v.color.a;
	o.crop = v.crop;
	o.box = v.box;
	o.size = v.size;
	float4 cn = params.x != 0.0 ? mul(unjittered_view_proj, float4(world, 1.0)) : mul(prev_view_proj, float4(world, 1.0));
	float4 pn = mul(prev_view_proj, float4(world, 1.0));
	o.vel = float2(0.0, 0.0);
	if (cn.w > 1e-6 && pn.w > 1e-6)
		o.vel = (cn.xy / cn.w - pn.xy / pn.w) * float2(0.5, -0.5);
	return o;
}
