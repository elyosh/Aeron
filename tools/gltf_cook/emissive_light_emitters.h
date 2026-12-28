#ifndef AERON_GLTF_COOK_EMISSIVE_LIGHT_EMITTERS_H
#define AERON_GLTF_COOK_EMISSIVE_LIGHT_EMITTERS_H

/* The light sources of the emissive light bake, called emitters, and the
 * points that the bake samples on them (aeron/asset/flight_emissive_light.h).
 *
 * - Static materials (fixed emission) merge into one emitter per tag-group
 *   mask and optional part. Their light is RGB.
 * - Animated materials (an emissive flipbook, or a colour flipbook drawn
 *   partly unlit) split into lamp groups: the texels that light up in the
 *   same images. Each group gives one emitter per optional part. A frame
 *   table gives each group's light in each image.
 * - Each screen material (not a hologram) gives one emitter per optional
 *   part.
 *
 * Each emitter has a pattern P over its surface: the light that its
 * surface gives out at full strength, RGB for static emitters, and a
 * luminance for lamp groups. Screens have P = 1. The bake spreads points
 * over the emitters' triangles, about four per texel of the smallest size, and
 * gives each the P of its texel. */

#include "effect_library_texels.h"

#include "aeron/asset/flight_emissive_light.h"
#include "aeron/asset/flight_model.h"

#include <stdbool.h>
#include <stdint.h>

/* The default image radiance (classic_lighting.image_radiance in
 * resources/remaster/config.yaml), which the shader multiplies colour
 * frames by. */
#define EMISSIVE_IMAGE_RADIANCE 59.2056f

/* A point on an emitter, standing for a small area of its surface. */
typedef struct EmissivePoint {
	float pos[3];
	float normal[3]; /* the front face of its triangle */
	/* P times the area that the point stands for, times the material's
	 * emissiveLightScale: RGB for static emitters, value[0] for the others. */
	float value[3];
	/* How likely the point is to be picked: value[0], or the largest of the
	 * three for static emitters. */
	float weight;
	uint32_t two_sided;
} EmissivePoint;

/* The points of an emitter inside one cube of EMISSIVE_CELL_SIZE. The reach
 * bound and the picking of points work per cell. */
#define EMISSIVE_CELL_SIZE 0.25f

typedef struct EmissiveCell {
	float min[3], max[3];
	float weight; /* the sum of its points' weights */
	uint32_t point_first, point_count;
} EmissiveCell;

/* A node of an emitter's light tree (emissive_light_tree.h). */
typedef struct EmissiveTreeNode {
	float min[3], max[3]; /* the box of its points */
	/* The box's centre and half-diagonal: the sphere around the box. */
	float centre[3];
	float radius;
	/* The cone of its points' normals: its axis, and the cosine of the
	 * largest angle between a normal and the axis. cos_spread is -1 when
	 * light can leave in any direction, as from a two-sided point. */
	float axis[3];
	float cos_spread;
	/* The smallest dot(point - centre, axis) of its points: how far they
	 * reach behind the centre along the axis. 0 when cos_spread is -1. */
	float axis_min;
	float weight; /* the sum of its points' weights */
	/* A leaf has `count` points, from tree_points[first]. Another node has
	 * count 0 and its two children at `first` and `first + 1`. */
	uint32_t first, count;
} EmissiveTreeNode;

typedef struct EmissiveEmitter {
	/* The most light per unit of P that the emitter can give: 1 for static
	 * emitters, the largest value of a lamp group's frame table, and for
	 * screens, the light of white at the default display strength. */
	float peak;
	float weight; /* the sum of its points' weights */
	uint32_t cell_first, cell_count;
	uint32_t tree_root; /* in tree_nodes */
	/* 0, or the distance between its points when emissive_emitters_build
	 * made it larger than usual so that all the points fit in
	 * EMISSIVE_MAX_SCENE_BYTES. Each point then carries the light of a
	 * square this wide, so the bake keeps every texel at least this far
	 * from the emitter's points. */
	float min_distance;
} EmissiveEmitter;

typedef struct EmissiveEmitters {
	uint32_t count;
	EmissiveEmitter* emitters;
	AeronFlightEmissiveEmitter* block; /* one per emitter */
	EmissiveCell* cells;
	uint32_t cell_count;
	EmissivePoint* points;
	uint32_t point_count;
	/* The emitters' light trees. tree_points lists the points of the leaves,
	 * as indices into `points`. */
	EmissiveTreeNode* tree_nodes;
	uint32_t tree_node_count;
	uint32_t* tree_points;
	/* The bounds of all points. */
	float min[3], max[3];

	/* The block's other parts. */
	AeronFlightEmissivePoint* colour_points;
	uint32_t colour_point_count;
	AeronFlightEmissiveAnimMaterial* anim_materials;
	uint32_t anim_material_count;
	uint32_t* table;
	uint32_t table_row_count, table_word_count;
	uint32_t* frame_rows; /* one per flipbook frame of the model */

	/* For the report. */
	uint32_t static_count, lamp_group_count, screen_count;
	uint32_t missing_frames;
} EmissiveEmitters;

typedef struct EmissiveEmitterInput {
	const AeronFlightModel* model;
	/* Per level-0 triangle, its optional part slot or
	 * AERON_FLIGHT_EMISSIVE_LIGHT_NO_PART. */
	const uint8_t* parts;
	/* Per material, its emissiveLightScale: 0 leaves it out. */
	const float* material_scales;
	ModelTexels* texels;     /* the model's atlases */
	const char* effects_dir; /* NULL without libraries */
	/* The base texel size, in metres: points are half of it apart. */
	float texel;
	/* For the interior light bake, which bakes light that doesn't change:
	 * when `average` is true, all the emitters merge into one static
	 * emitter with RGB points, at their average light. A lamp group gives
	 * its usual light, the light of each image times the share of time that
	 * it shows. A screen gives white at the default display strength. The
	 * merged emitter is on no optional part, and the emitters that are on
	 * one are left out of it. */
	bool average;
	/* When `even` is true, emitters place their points on a grid instead of
	 * at random. Each triangle is cut into squares half a texel wide, and
	 * each square gets one point. When the points of all the emitters
	 * wouldn't fit in EMISSIVE_MAX_SCENE_BYTES, the surfaces with the most
	 * points get larger squares until they do. The other surfaces, such as
	 * small lamps, keep theirs. A static
	 * emitter's point carries all the light of its square and sits at the
	 * centre of that light, so each light, even a small one, gives the
	 * right amount of light. A lamp group's or a screen's point sits at the
	 * centre of its square's part of the triangle. The cockpit and interior
	 * light bakes use it. */
	bool even;
	/* The threads that place the even points, 0 or 1 for one. */
	int jobs;
} EmissiveEmitterInput;

/* The most bytes that the emitters, their trees and their points can take
 * in the GPU buffer of the bake's light step (emissive_light_gpu_bake.c).
 * It is the largest buffer that the GPU helpers make
 * (COMPUTE_GPU_MAX_BUFFER). With 1.25 mm between the points, it holds about
 * 3.3 square metres of emitters. */
#define EMISSIVE_MAX_SCENE_BYTES (128u << 20)

/* Finds the emitters of the model and spreads their points. A model can
 * have no emitter. Returns false when out of memory, with a message in the
 * tool log. */
bool emissive_emitters_build(const EmissiveEmitterInput* input, EmissiveEmitters* out);
void emissive_emitters_free(EmissiveEmitters* emitters);

/* The bytes that the emitters, their trees and their points take in the GPU
 * buffer of the light step: 2, 3 and 3 float4 each. */
uint64_t emissive_emitters_scene_bytes(const EmissiveEmitters* emitters);

/* The most light that emitter `e` can give at a point of the box [min, max],
 * with nothing in the way, in the bake's unit (irradiance / pi): the sum
 * over its cells of peak * weight / (pi * d^2), where d is the distance
 * between the cell's box and [min, max], at least `min_distance` and the
 * emitter's own min_distance. */
float emissive_emitter_bound(const EmissiveEmitters* emitters, uint32_t e, const float min[3],
							 const float max[3], float min_distance);

/* light_inputs.c also uses the three functions below, to compute the keys.
 *
 * emissive_light_flipbook returns true when a flipbook emits light. A colour
 * flipbook does when it is drawn partly unlit. */
bool emissive_light_flipbook(const AeronGltfFlipbook* book);

/* Returns true when the material is a screen that emits light. Holograms don't
 * emit light. */
bool emissive_is_screen(const AeronGltfMaterial* m);

/* Returns the maximum brightness of a screen's rects. The caller multiplies it
 * by the image radiance and the display strength. */
float emissive_screen_peak(const AeronGltfModel* render, const AeronGltfMaterial* m);

/* ---- Lamp groups --------------------------------------------------------- */

/* One animated material, sampled for its lamp groups. Its texels are the
 * texels of its texture that its triangles use. */
typedef struct EmissiveLampInput {
	uint32_t texel_count;
	uint32_t image_count;
	/* [texel][image][3]: each image's light at each texel. */
	const float* light;
	/* [image]: what an image's light is multiplied by to compare it with
	 * the others' (the image radiance for colour frames, else 1). */
	const float* image_scale;
	/* [image]: the share of time that each image shows, for P. */
	const float* usual;
	/* [image]: 1 when the image can show. The others count only in the
	 * frame table. */
	const uint8_t* shows;
	/* Samples spread over the surface by area: their texel and area. */
	uint32_t sample_count;
	const uint32_t* sample_texel;
	const float* sample_area;
	/* The material is small: all its texels have one signature. */
	bool one_group;
} EmissiveLampInput;

typedef struct EmissiveLampGroups {
	uint32_t group_count; /* at most AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS */
	int32_t* texel_group; /* per texel, or -1 when the texel isn't lit */
	float* texel_power;   /* per texel: P */
	/* [image][group][3]: the group's light in the image, divided by its P,
	 * both summed over the group's samples by area. */
	float* table;
} EmissiveLampGroups;

/* Splits a material's texels into lamp groups:
 * - only the images that can show count, except in the frame table;
 * - a texel is lit when its brightest image gives more than 2% of the
 *   material's brightest texel;
 * - its signature has a bit per image, set when the image gives more than
 *   25% of the texel's brightest value;
 * - the texels with the same signature, or all the texels of a small
 *   material, form groups of texels of about the same colour in each image
 *   where they are on, so that each group has one colour in each frame.
 *   Red buttons and yellow buttons that light up together get two groups,
 *   and so do a button that turns from red to green and one that stays red;
 * - beyond AERON_FLIGHT_EMISSIVE_LIGHT_MAX_GROUPS groups, those with the
 *   least light join the kept group whose signature differs in the fewest
 *   bits, then whose colours are nearest.
 * Groups are sorted by their light, the brightest first. P is the luminance
 * of the usual light plus 10% of the texel's brightest image. Returns false
 * when out of memory. */
bool emissive_lamp_groups(const EmissiveLampInput* input, EmissiveLampGroups* out);
void emissive_lamp_groups_free(EmissiveLampGroups* groups);

#endif
