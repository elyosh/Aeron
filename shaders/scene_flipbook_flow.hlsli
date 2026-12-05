/*
 * A flipbook frame's flow, the motion to its next stored frame
 * (src/scene/flipbook_pool.c), for the six-way and flat sprites and the
 * particles. A flow is stored at a quarter of the picture's size, in a crop
 * of its own, two channels from 0 to 1 for a motion of -1 to 1 times the
 * flipbook's scale. Nothing here declares a resource: the caller passes the
 * array its flows are in.
 */
#ifndef SCENE_FLIPBOOK_FLOW_HLSLI
#define SCENE_FLIPBOOK_FLOW_HLSLI

/* A frame's motion to the next frame at the picture's point `picture_px`, in its pixels, read from `flows`, whose
 * layers are 1 / `inv_size` texels wide. `flow` is the flow's crop: xy its first texel, z its layer, w 1 when the
 * frame has a flow; `flow_box` xy where it starts in the picture at a quarter of the size, zw its size. `scale` is
 * the motion of a stored 1. */
float2 flipbook_flow_at(Texture2DArray<float4> flows, SamplerState flow_sampler, float inv_size, float2 picture_px,
                        float4 flow, float4 flow_box, float scale)
{
	if (flow.w < 0.5)
		return 0.0;
	float2 inside = clamp(picture_px * 0.25 - flow_box.xy, 0.5, flow_box.zw - 0.5);
	float2 stored = flows.SampleLevel(flow_sampler, float3((flow.xy + inside) * inv_size, flow.z), 0.0).rg;
	return (stored * 2.0 - 1.0) * scale;
}

#endif
