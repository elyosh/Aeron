#ifndef AERON_SCENE_SIXWAY_FLIPBOOK_H
#define AERON_SCENE_SIXWAY_FLIPBOOK_H
/*
 * Six-way flipbooks: explosions stored as pictures that a sprite facing the
 * camera shows, lit by the scene (aeron/scene/sprites.h).
 *
 * A six-way flipbook is NAME.yaml (`kind: sixway`) and its five KTX2 texture
 * arrays, written by effect_bake sixway-flipbook. Each stored frame is a picture of
 * the explosion seen from one side. For each pixel it holds:
 *   - the smoke's responses to a white light from each of six directions
 *     (right, left, up, down, from the viewer's side, from behind), added
 *     up, in colour: the light map;
 *   - each direction's share of that light: the shares map, and the first
 *     value of the shape map; the share from behind is the rest;
 *   - the fire, which the scene's lights don't change;
 *   - the opacity, and where the smoke starts and ends along the view: the
 *     rest of the shape map;
 * and each frame has the motion to the next one (its flow). The frames are
 * cropped to their smoke and packed into pages.
 *
 * Flipbooks are loaded into a pool (aeron/scene/flipbook_pool.h), whose
 * shared texture arrays hold the pages of all its flipbooks, for the six-way
 * sprites and the particles alike. The pool owns them.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AeronSixwayFlipbook AeronSixwayFlipbook;

/* How long the explosion lasts as it plays, in seconds, to the end of its
 * last frame. */
float AeronSixwayFlipbook_Duration(const AeronSixwayFlipbook* asset);
/* The width the pictures cover, and the largest side of the smoke's box over
 * all frames, in metres of the simulation. */
float AeronSixwayFlipbook_PictureSize(const AeronSixwayFlipbook* asset);
float AeronSixwayFlipbook_BoxSize(const AeronSixwayFlipbook* asset);

/* A stretch of a flipbook that plays over and over, in seconds of flipbook
 * time. Past `to`, the time goes back to `from`. `to` must be after `from`;
 * a `to` past the end of the flipbook counts as its end. The flipbook stores
 * the motion from each frame to the next, but none from the loop's end back
 * to its start, so:
 *   - With `blend` 0, `from` moves to the nearest stored frame. From the
 *     last stored frame before `to` until `to`, the picture cross-fades to
 *     the frame at `from`, without motion. This is for flipbooks made to
 *     loop.
 *   - With `blend`, over the loop's last `blend` seconds the picture fades
 *     toward the moment one loop length earlier, so that at `to` it shows
 *     the picture at `from`. Any stretch then loops without a seam, but the
 *     sprite costs about 1.5 times as much while it fades. The fade uses
 *     the part of the flipbook just before `from`, so a `blend` longer than
 *     `from` or than the loop is cut.
 * All zero: no loop. */
typedef struct AeronSixwayFlipbookLoop {
	float from, to, blend;
} AeronSixwayFlipbookLoop;

/* The light the explosion casts at `time` (in seconds from its start), as
 * AeronVolumeEffect_Light gives it: the illuminance per channel one scene
 * unit away for an explosion of scale 1 and brightness 1, in the colour of
 * its fire and the units the sprite is drawn in. `loop` is the sprite's loop,
 * or NULL for none. `radius`, if given, gets half the largest side of the
 * frame's smoke box, in metres of the simulation: the light's size. Returns
 * 0 when the asset has no light curve. */
int AeronSixwayFlipbook_Light(const AeronSixwayFlipbook* asset, float time,
							  const AeronSixwayFlipbookLoop* loop, float rgb[3], float* radius);
/* The luminance of the brightest fire over all frames, in the units the
 * fire is stored in. Fire ramps are relative to it. Returns 0 when the file
 * has no `fire_peak`, as with older bakes. */
float AeronSixwayFlipbook_FirePeak(const AeronSixwayFlipbook* asset);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_SIXWAY_FLIPBOOK_H */
