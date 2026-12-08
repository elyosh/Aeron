/* Runs the horizontal pass of the low-quality visibility blur with GTAO's
 * denoiser (scene_ssao_blur_lq.hlsli), then GTAO's history
 * (scene_ssao_history.hlsli). Running both in one pass saves writing the
 * denoised AO and reading it back. */

#include "scene_ssao_blur_lq.hlsli"
#include "scene_ssao_history.hlsli"

SsaoHistoryOut main(VSOut i)
{
    SsaoBlurOut blurred = ssao_blur(i);
    return ssao_history(blurred.texel, blurred.visibility, blurred.variance);
}
