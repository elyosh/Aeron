/*
 * A picture's texel that shows nothing: no opacity and no colour. Effects'
 * pictures are premultiplied, so a texel with colour but no opacity still
 * adds light, such as the faint edge of a glow, and is kept. The flat
 * sprites, the particles and the billboards leave out the same texels.
 */
#ifndef SCENE_PICTURE_HLSLI
#define SCENE_PICTURE_HLSLI

bool scene_picture_empty(float4 texel)
{
	return texel.a < 1.0 / 1024.0 && max(texel.r, max(texel.g, texel.b)) <= 0.0;
}

#endif
