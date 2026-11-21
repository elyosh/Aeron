/* What the AO pass (scene_ssao.hlsli) and its depth levels
 * (scene_ssao_depth_mips.comp) share. */

#ifndef SCENE_SSAO_DEPTH_HLSLI
#define SCENE_SSAO_DEPTH_HLSLI

/* The view-space depth of the sky in the depth levels: far enough that GTAO
 * gives it no weight, small enough that its square stays finite. */
static const float kSsaoSkyDepth = 1.0e15f;

/* A GTAO occluder fades out over this share of the radius, ending at the
 * radius (XeGTAO's FalloffRange). */
static const float kSsaoFalloffRange = 0.615f;

/* The AO radius at view depth `z`: `radius_view`, kept on screen between
 * the fractions of the half-width that `min_frac` and `max_frac` give
 * (0 turns a limit off). */
float ssao_effective_radius(float radius_view, float min_frac, float max_frac, float tan_h_half, float z)
{
    float radius = radius_view;
    if (min_frac > 0.0f)
        radius = max(radius, min_frac * tan_h_half * z);
    if (max_frac > 0.0f)
        radius = min(radius, max_frac * tan_h_half * z);
    return radius;
}

#endif
