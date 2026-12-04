#ifndef AERON_SCENE_RIBBONS_H
#define AERON_SCENE_RIBBONS_H
/*
 * Ribbons: strips of a picture along a line of points, such as the trail
 * behind a missile. The picture is a flat flipbook's picture of a pool of
 * flipbooks (aeron/scene/flipbook_pool.h): its width goes across the ribbon,
 * and its height along it, repeated as often as the points' `v` says. A
 * sprite flipbook file's picture is empty outside its frame's crop.
 *
 * Each point becomes two vertices, one on each side of the line, across the
 * line from the camera, so the ribbon faces each view's camera. A point's
 * width is in scene units, so a ribbon narrows with the distance. At a point
 * between two others, the line's direction is the average of the two
 * segments'.
 *
 * Ribbons glow: a texel of 1 times a colour of 1 is as bright as the scene's
 * other unlit images (AeronScene_SetImageRadiance, times
 * AeronScene_EmissiveScale). They are drawn premultiplied, over the scene,
 * after the effects and the transparent meshes and before the overlay
 * billboards (aeron/scene/billboard.h), tested against the scene's depth
 * without writing it. The fog and the effects' smoke in front of them fade
 * them, as they fade the billboards. They give the velocity buffer the
 * camera's motion only.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct AeronScene3D;
struct AeronFlipbookPool;

/* The most points of one ribbon. */
#define AERON_SCENE_RIBBON_MAX_POINTS 1024

typedef struct AeronSceneRibbonPoint {
	/* in the scene, in scene units */
	float pos[3];
	/* half the ribbon's width there, in scene units */
	float half_width;
	/* where the point is along the picture: 0 at its top, 1 at its bottom;
	 * the picture repeats past 1 */
	float v;
	/* rgb: the linear colour that multiplies the picture, already multiplied
	 * by the opacity; a: the opacity */
	float color[4];
} AeronSceneRibbonPoint;

typedef struct AeronSceneRibbonDesc {
	const struct AeronFlipbookPool* pool;
	/* a flat flipbook of the pool, and its picture, from 0 */
	int flipbook, picture;
	/* the points, in order along the ribbon: 2 to AERON_SCENE_RIBBON_MAX_POINTS */
	const AeronSceneRibbonPoint* points;
	int                          point_count;
	/* The views that draw the ribbon, one bit for each view of
	 * AeronScene_SetViews; 0 for every view. */
	uint32_t view_mask;
} AeronSceneRibbonDesc;

/* Adds a ribbon to the frame being built (after AeronScene_Begin). The points
 * are copied. Returns 0 when the description is invalid, as when the pool has
 * no such picture, or when there's no memory for it. */
int AeronScene_AddRibbon(struct AeronScene3D* scene, const AeronSceneRibbonDesc* desc);

/* Makes the ribbons' shaders and pipelines for the scene now, so that the
 * first frame that draws a ribbon doesn't wait for them. They depend on the
 * scene's colour format and sample count, so a new scene needs them again.
 * AeronScene_PrepareResources makes them too. Returns 0 if they can't be
 * made. */
int AeronScene_PrepareRibbons(struct AeronScene3D* scene);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_RIBBONS_H */
