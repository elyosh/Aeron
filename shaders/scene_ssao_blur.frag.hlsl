/* Runs one pass of the visibility blur (scene_ssao_blur.hlsli). */

#include "scene_ssao_blur.hlsli"

float4 main(VSOut i) : SV_Target0
{
    return ssao_blur(i).visibility;
}
