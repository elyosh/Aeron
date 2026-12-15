/*
 * This is the fragment shader of the depth, normal and velocity prepass for
 * glTF meshes.
 *
 * Its vertex shader computes the raster position exactly as the forward
 * vertex shader does, so the later draw with a depth test of "equal" gets
 * the same depth.
 *
 * Outputs:
 *   - SV_Target0 is the geometric world normal, octahedral-encoded
 *     (R16G16_SNORM). The visibility pass reads it for the SSAO. It is the
 *     true face normal, from the screen-space derivatives of the world
 *     position. The interpolated vertex normal isn't used: on the legacy
 *     meshes it tilts up to about 60° off the face, which turns the SSAO
 *     hemisphere the wrong way. The normal is computed here at full
 *     resolution, because rebuilding it per pixel at half resolution in the
 *     SSAO pass gave a grid. The parity of its two codes holds the pixel's
 *     flags for the visibility pass (oct_encode_flagged).
 *   - SV_Target1 is the screen-space velocity (R16G16_FLOAT), which the
 *     motion blur resolve reads. It is only bound when the motion blur tier
 *     is on (the prepass pipeline with two targets). The pipeline with one
 *     target drops it.
 *
 * The velocity is (ndc_now - ndc_prev) in UV space. The vertex shader gives
 * both clip positions, and the divide is done here, per pixel.
 * The pipeline writes the depth, so that the later passes can reject hidden
 * pixels early.
 */

#include "scene_pbr_prepass_common.hlsli"
#include "scene_pbr_vsout.hlsli"

PbrPrepassFSOut main(PbrPrepassVSOut i)
{
    return pbr_build_prepass_output(i.position, i.world_pos, i.world_normal,
                                    i.clip_curr, i.clip_prev, i.normal_flags);
}
