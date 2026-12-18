#ifndef AERON_GLTF_COOK_LIGHT_IMAGE_H
#define AERON_GLTF_COOK_LIGHT_IMAGE_H

/* Writes the light bakes' debug pictures: light as a tone-mapped PNG. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Returns the exposure that maps the median light to 0.25, over the pixels
 * whose `use` is set. `rgb` has three values per pixel. */
float light_image_exposure(const float* rgb, const uint8_t* use, size_t count);

/* Writes the pixels as a PNG, tone mapped with `scale` and a curve that
 * keeps detail up to 16 times the median. The pixels whose `use` is 0 get
 * `other[kind]`, or `other[0]` without `kind`. Returns false when the file
 * can't be written or when out of memory. */
bool light_image_write(const char* path, int width, int height, const float* rgb, const uint8_t* use,
					   const uint8_t* kind, const uint8_t other[][3], float scale);

#endif
