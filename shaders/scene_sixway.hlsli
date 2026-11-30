/*
 * Six-way sprites (src/scene/sixway_effect.c): the layouts of a sprite's
 * values, which the explosions' shaders read from storage buffers, one entry
 * per sprite of the view (src/scene/explosions.c). Declares no resources.
 */
#ifndef SCENE_SIXWAY_HLSLI
#define SCENE_SIXWAY_HLSLI

/* SixwaySpriteVS in sixway_effect.c: what the vertex shader and the sort read */
struct SixwaySpriteVS
{
	/* the picture's corners in the scene: top left, top right, bottom right,
	 * bottom left */
	float4 corners[4];
	/* x the frame step's first cell in the pool's cells, y a cell's share of
	 * the picture's width, z 1 to draw `bounds` instead of the cells, w the
	 * step's cells */
	float4 cells;
	/* the sprite's axes in the scene: toward the picture's right (+X), its
	 * top (+Y) and the camera (+Z) */
	float4 axis_right;
	float4 axis_up;
	float4 axis_toward;
	/* rgb what turns the environment's radiance into light on a response,
	 * in the asset's units (0 without an environment) */
	float4 ambient;
	/* with cells.z 1, the one rectangle drawn instead of the cells, from 0
	 * to 1 across the picture: x0, y0, x1, y1 */
	float4 bounds;
};

/* SixwaySpriteFS in sixway_effect.c: what the fragment shader reads. Crops
 * are in the pool's pages. */
struct SixwaySprite
{
	/* the two frames: xy the crop's first texel in its layer, z the layer, w
	 * 1 when the frame has smoke */
	float4 frame_a;
	/* xy where the crop starts in the picture, zw its size, in pixels */
	float4 frame_a_box;
	float4 frame_b;
	float4 frame_b_box;
	/* frame A's flow to frame B: xy its first texel in its layer, z the
	 * layer, w 1 when there is one */
	float4 flow;
	/* xy where it starts in the picture at a quarter of the size, zw its
	 * size */
	float4 flow_box;
	/* x how far between the frames (0 frame A, 1 frame B), y the pictures'
	 * width in pixels */
	float4 timing;
	/* x the motion a stored 1 is, in the picture's pixels; y half the
	 * picture's width in scene units */
	float4 scales;
	float4 axis_right;
	float4 axis_up;
	float4 axis_toward;
	/* rgb the sunlight on the responses to +X, -X, +Y, -Y, +Z, -Z */
	float4 sun[6];
	/* x what turns a point light's illuminance into the asset's units (0: no
	 * point lights) */
	float4 lights;
	/* the colour treatment: xyz the luminance weights, w the exposure times
	 * the brightness; the tables' ranges; x 1 to apply it, y the tables'
	 * layer, z 1 when the sprite fades toward a second moment (SixwayBlend) */
	float4 treatment_weights;
	float4 treatment_range;
	float4 treatment_on;
	/* the two frames' fire crops, as frame_a and frame_a_box (w 0 without
	 * fire) */
	float4 fire_a;
	float4 fire_a_box;
	float4 fire_b;
	float4 fire_b_box;
	/* the sprite's light grid (scene_sixway_light.hlsli):
	 *   grid_centre: xyz its centre, w 1 / its half size;
	 *   light_grid: x its cells along each axis (0 when it has no grid), yzw its first texel;
	 *   grid_scale: xyz 1 / the size of the grids' texture */
	float4 grid_centre;
	float4 light_grid;
	float4 grid_scale;
	/* the sprite's look:
	 *   smoke_tint: rgb the smoke's tint, a the opacity;
	 *   fire_tint: rgb the fire's tint times its brightness;
	 *   fire_ramp: x the number of stops (0 for no ramp), y 1 / the flipbook's brightest fire;
	 *   fire_ramp_stops: rgb each stop's colour, a its place from 0 to 1 */
	float4 smoke_tint;
	float4 fire_tint;
	float4 fire_ramp;
	float4 fire_ramp_stops[8];
};

/* SixwayBlendFS in sixway_effect.c: the second moment that a looping sprite
 * fades toward, laid out as frames A and B are: frames C and D, their fire,
 * and C's flow to D; blend x how far from C toward D, y how much of the
 * second moment shows */
struct SixwayBlend
{
	float4 frame_c;
	float4 frame_c_box;
	float4 frame_d;
	float4 frame_d_box;
	float4 fire_c;
	float4 fire_c_box;
	float4 fire_d;
	float4 fire_d_box;
	float4 flow_c;
	float4 flow_c_box;
	float4 blend;
};

#endif
