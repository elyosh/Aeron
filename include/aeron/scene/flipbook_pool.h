#ifndef AERON_SCENE_FLIPBOOK_POOL_H
#define AERON_SCENE_FLIPBOOK_POOL_H

/*
 * A pool of six-way flipbooks (aeron/scene/sixway_effect.h): where their
 * pages live on the GPU. Loading a pool reads each flipbook's description,
 * then uploads its pages straight from their files into texture arrays that
 * all its flipbooks share, one per map. Six-way sprites of its flipbooks and
 * particles (aeron/scene/particles.h) both draw from these arrays, so no page
 * is stored twice, and particles of any of its flipbooks can be drawn in one
 * draw.
 *
 * The pool owns its flipbooks. A six-way sprite names one of them
 * (AeronSceneSixwayEffectDesc.asset), and a particle look names its index
 * (AeronParticleLook.flipbook).
 */

#include "aeron/scene/sixway_effect.h"
#include "aeron/vfs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AeronFlipbookPool AeronFlipbookPool;

/* Where a flipbook of a pool is read from: a VFS, its root, and the flipbook's YAML file there. */
typedef struct AeronFlipbookPoolSource {
	AeronVfs*    vfs;
	AeronVfsRoot root;
	const char*  yaml_path;
} AeronFlipbookPoolSource;

/* Loads the `count` flipbooks `sources` into a new pool, as its flipbooks 0 to count - 1. Their pages go straight
 * into the pool's texture arrays and nowhere else; six-way sprites of these flipbooks and particles both draw from
 * there. The pool owns the flipbooks (AeronFlipbookPool_Flipbook). A flipbook that can't be loaded is left out, with
 * the reason logged, and its index stays without a flipbook. So is one whose mip levels or map formats differ from
 * the first one's, or whose flow pages aren't a quarter of its pages' size, as volume_bake sixway writes them. NULL
 * when none can be loaded or the arrays can't be made. Needs the render device. */
AeronFlipbookPool* AeronFlipbookPool_Load(const AeronFlipbookPoolSource* sources, int count);
/* Flipbook `flipbook` of the pool, or NULL when it was left out. */
const AeronSixwayEffectAsset* AeronFlipbookPool_Flipbook(const AeronFlipbookPool* pool, int flipbook);
/* Its particle rings (aeron/scene/particles.h) must be destroyed first, and its flipbooks no longer drawn.
 * Releases its flipbooks. */
void AeronFlipbookPool_Destroy(AeronFlipbookPool* pool);
/* How long flipbook `flipbook` of the pool lasts, in seconds; 0 when there's no such flipbook. */
float AeronFlipbookPool_Duration(const AeronFlipbookPool* pool, int flipbook);

#ifdef __cplusplus
}
#endif

#endif /* AERON_SCENE_FLIPBOOK_POOL_H */
