/*
 * Reading a flat flipbook's frame (src/scene/flipbook_pool.c) at a point of
 * its picture, in pixels from the picture's top left. The flat sprites, the
 * particles and the ribbons use it. The frame is a crop of its
 * picture, in the pool's flat array: `crop` xy is its first texel, z its
 * layer and w its page's mip levels (0 for a frame without a crop); `box` xy
 * is where the crop starts in the picture and zw its size. The picture is
 * empty outside the crop. An image group's picture is its own crop. Nothing
 * here declares a resource: the caller passes the flat array.
 */
#ifndef SCENE_FLAT_FRAME_HLSLI
#define SCENE_FLAT_FRAME_HLSLI

/* Whether the picture's point `q` is inside the frame's crop. */
bool flat_in_frame(float4 crop, float4 box, float2 q)
{
	return crop.w > 0.5 && all(q >= box.xy) && all(q <= box.xy + box.zw);
}

/* The texel in the flat array of the picture's point `q`, kept half a texel inside the crop. */
float2 flat_frame_texel(float4 crop, float4 box, float2 q)
{
	return crop.xy + clamp(q - box.xy, 0.5, box.zw - 0.5);
}

/* The mip level of the frame where the picture's point moves by `q_dx` and `q_dy` pixels from one screen pixel to
 * the next, no lower than its page's last level. */
float flat_frame_level(float4 crop, float2 q_dx, float2 q_dy)
{
	float footprint = max(length(q_dx), length(q_dy));
	return clamp(log2(max(footprint, 1e-6)), 0.0, max(crop.w - 1.0, 0.0));
}

/* The frame at the picture's point `q`, premultiplied, at mip level `level` of `flat`, whose layers are
 * 1 / `inv_size` texels wide: nothing outside its crop. */
float4 flat_frame_read(Texture2DArray<float4> flat, SamplerState flat_sampler, float inv_size, float4 crop, float4 box,
                       float2 q, float level)
{
	if (!flat_in_frame(crop, box, q))
		return 0.0;
	return flat.SampleLevel(flat_sampler, float3(flat_frame_texel(crop, box, q) * inv_size, crop.z), level);
}

#endif
