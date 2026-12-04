/*
 * Flat sprites (src/scene/sprites.c), drawn with the six-way sprites
 * into their off-screen buffer: the sprite's block, for scene_flat_sprite.frag,
 * scene_flat_sprite_blend.frag, scene_flat_sprite_loop.frag and
 * scene_flat_sprite_vel.frag.
 */
#ifndef SCENE_FLAT_SPRITE_HLSLI
#define SCENE_FLAT_SPRITE_HLSLI

#include "scene_fog.hlsli"

/* FlatSpriteFS in sprites.c */
cbuffer FlatSprite : register(b0, space3)
{
	/* the two frames around the moment shown: each one's crop in the flat
	 * array and its box in the picture, as the pool gives them
	 * (scene_flat_frame.hlsli) */
	float4 frame_a;
	float4 frame_a_box;
	float4 frame_b;
	float4 frame_b_box;
	/* frame A's flow to frame B (scene_flipbook_flow.hlsli): xy its first
	 * texel in the flat flows' array, z its layer, w 1 when there is one; xy
	 * where it starts in the picture at a quarter of the size, zw its size */
	float4 flow;
	float4 flow_box;
	/* x how far between the frames (0 frame A, 1 frame B), yz the picture's
	 * width and height in pixels, w the flows' scale (the motion of a stored
	 * 1, in pixels) */
	float4 timing;
	/* rgb the sprite's colour times its opacity, the flipbook's brightness
	 * and the scene's image radiance, a its opacity */
	float4 color;
	/* xyz the camera, w its near plane */
	float4 camera;
	/* xyz the camera's forward direction */
	float4 forward;
	/* xy the viewport's first render pixel */
	float4 viewport;
	/* x 1 / the size of the flat array's layers, y half the depth over which
	 * the scene in front of the sprite's plane fades it, in scene units, z 1 /
	 * the size of the flat flows' layers */
	float4 pages;
	/* zero without fog */
	SceneFog fog;
};

#endif
