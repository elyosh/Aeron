/* Runs one pass of the low-quality visibility blur (scene_ssao_blur_lq.hlsli). */

#include "scene_ssao_blur_lq.hlsli"

float4 main(VSOut i) : SV_Target0
{
    return ssao_blur(i).visibility;
}
