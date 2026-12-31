#ifndef AERON_XWAU_HDR_CUBE_H
#define AERON_XWAU_HDR_CUBE_H

/*
 * Reads the light of XWAU's HDR cube folders (HDRCubeMap.cpp in the ddraw
 * wrapper).
 *
 * An HDR cube folder is a cube folder (xwau_cube_faces.h) with a subfolder
 * `hdr`. ddraw makes the six face images and the two files below from .hdr
 * images. Mods can ship these files without the .hdr images.
 *   - light.txt has the sun, as "key = value" lines;
 *   - light.dds is a cube with the light of the sky without its sun, in linear
 *     RGBA16F, with the faces in D3D order.
 */

#include <stdbool.h>
#include <stddef.h>

typedef struct XwauHdrSun {
	bool present;       /* when false, the other values are 0 */
	float direction[3]; /* points toward the sun, in the directions of XWAU's cube */
	/* A surface that faces the sun gets this irradiance, in the units of
	 * light.dds. When there is a sun, its luminance is above 0. */
	float color[3];
	float solid_angle; /* in steradians */
} XwauHdrSun;

typedef enum XwauHdrCube {
	XWAU_HDR_CUBE_NONE,  /* the folder has no `hdr` subfolder */
	XWAU_HDR_CUBE_BAD,   /* the light can't be used, and `err` says why */
	XWAU_HDR_CUBE_FOUND, /* `sun` is set */
} XwauHdrCube;

/* Reads the sun of the cube folder `dir`, and checks that light.dds can be
 * used. */
XwauHdrCube XwauHdrCube_Read(const char* dir, XwauHdrSun* sun, char* err, size_t errsz);

/* Writes the path of light.dds to `out`. Returns false when there is none. */
bool XwauHdrCube_LightPath(const char* dir, char* out, size_t cap);

/* Holds square faces of linear RGB, in OpenXWA's order (+X to -Z) and frame.
 * `size` is a power of two. */
typedef struct XwauHdrLight {
	int size;
	float* rgb[6];
} XwauHdrLight;

/* Reads the largest mip level of light.dds. Returns false with a message in
 * `err` when it can't be read. */
bool XwauHdrCube_ReadLight(const char* dir, XwauHdrLight* out, char* err, size_t errsz);
void XwauHdrCube_FreeLight(XwauHdrLight* light);

#endif /* AERON_XWAU_HDR_CUBE_H */
