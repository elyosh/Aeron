/*
 * Draws an explosion volume alone for effect_bake volume-flipbook, with aeron's renderer in a hidden window.
 * The camera sits at the origin and looks along +z at the volume, which plays from its start. Each picture is
 * drawn twice, over a background of 0 and over a background of 1, so that the caller can work out the colour
 * and the opacity.
 */
#ifndef VOLUME_RENDER_H
#define VOLUME_RENDER_H

typedef struct VolumeRender {
	const char* folder; /* holds the pack: NAME.volume and NAME.yaml */
	const char* name;
	int         pixels;   /* the pictures' width and height */
	int         frames;   /* how many pictures */
	double      rate;     /* pictures per second */
	double      distance; /* from the camera to the volume's origin, in metres of the simulation */
	double      fov_degrees;
	double      sun[3];  /* toward the sun, in camera space: x right, y up, z away from the camera */
	double      ambient; /* the radiance of a uniform light from all around, 0 for none */
} VolumeRender;

/* Draws the pictures: black[i] and white[i] get picture i over 0 and over 1, pixels × pixels RGB floats, the
 * top row first. Returns 0 after printing an error. */
int volume_render(const VolumeRender* render, float** black, float** white);

#endif
