/*
 * optical_flow — the motion between two pictures, for flipbooks whose frames the game blends along it.
 *
 * The flow is DIS ("Fast Optical Flow using Dense Inverse Search", Kroeger et al. 2016) without its
 * variational refinement, with the settings of OpenCV's MEDIUM preset: 8×8 patches every 3 texels, 25
 * Gauss-Newton iterations over two passes of spatial propagation, and a pyramid that stops at half the input
 * size.
 *
 * Both functions work on one pair of pictures and keep no state, so pairs can run on separate threads.
 */
#ifndef IMGBAKE_OPTICAL_FLOW_H
#define IMGBAKE_OPTICAL_FLOW_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Computes the flow from picture a to picture b, both w×h with one byte per texel, such as their luma. Writes
 * w×h pairs (x, y) to out_flow: the motion in texels such that a(p) ≈ b(p + flow(p)). Returns false when a
 * side is shorter than 8 texels, or when memory runs out. */
bool optical_flow_compute(const uint8_t* a, const uint8_t* b, int w, int h, float* out_flow);

/* Shrinks the vectors of `forward` (a to b) that `backward` (b to a) doesn't bring back to where they
 * started, such as the flow just outside a growing fireball that follows sparks faster than its edge. Those
 * texels then cross-fade instead of moving. Both flows are w×h pairs in texels. Returns false, leaving
 * `forward` as it was, when memory runs out. */
bool optical_flow_check_consistency(float* forward, const float* backward, int w, int h);

#ifdef __cplusplus
}
#endif

#endif
