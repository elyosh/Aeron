/*
 * Flat sprites (src/scene/sixway_effect.c), drawn with the six-way sprites
 * into their off-screen buffer: the sprite's block, for scene_flat_sprite.frag and
 * scene_flat_sprite_vel.frag.
 */
#ifndef SCENE_FLAT_SPRITE_HLSLI
#define SCENE_FLAT_SPRITE_HLSLI

#include "scene_fog.hlsli"

/* FlatSpriteFS in sixway_effect.c */
cbuffer FlatSprite : register(b0, space3)
{
	/* the picture in the pool's flat array: xy its first texel, z the layer,
	 * w its page's mip levels; and in box.zw its width and height */
	float4 crop;
	float4 box;
	/* rgb the sprite's colour times its opacity and the scene's image
	 * radiance, a its opacity */
	float4 color;
	/* xyz the camera, w its near plane */
	float4 camera;
	/* xyz the camera's forward direction */
	float4 forward;
	/* xy the viewport's first render pixel */
	float4 viewport;
	/* x 1 / the size of the flat array's layers, y half the depth over which
	 * the scene in front of the sprite's plane fades it, in scene units */
	float4 pages;
	/* zero without fog */
	SceneFog fog;
};

/* The texel at `picture` (0 to 1 from the picture's top left), kept half a
 * texel inside the picture. */
float2 flat_sprite_texel(float2 picture)
{
	return crop.xy + clamp(picture * box.zw, 0.5, box.zw - 0.5);
}

#endif
