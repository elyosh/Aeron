/* The fog volume's spot lights, averaged over frames (fog.c). The light
 * pass (scene_fog_light.comp) lights each cell with the spot lights along a
 * line that moves across the column from frame to frame. This pass blends
 * that with the previous frame's average, read where the same point of the
 * world was in the previous frame's volume. Over a few frames, the cell
 * takes the light of its whole width, so the base of a spot light's cone,
 * much sharper than a column, no longer snaps from column to column.
 *
 * The previous average is first clamped to the range of this frame's values
 * in the 3 x 3 cells around, so a light that moves leaves almost no trail.
 * The range is widened by kClampMargin of its width on each side: each
 * frame's values come from one line, and a tight range pulled a still
 * average toward them, so the fog flickered. */

#include "scene_fog.hlsli"

cbuffer FogVolumeSpot : register(b0, space2)
{
    SceneFog fog;
    /* The previous frame's fog. Only its volume fields are set. */
    SceneFog history;
    /* xyz: the offset from this frame's scene space to the previous
     * frame's; w: 1 when the previous frame can be read. */
    float4 history_shift;
    /* x: the weight of this frame in the blend. */
    float4 params;
};

static const float kClampMargin = 0.5f;

Texture3D<float4>   g_previous         : register(t0, space0);
SamplerState        g_previous_sampler : register(s0, space0);
Texture3D<float4>   g_current          : register(t1, space0);
RWTexture3D<float4> g_average          : register(u0, space1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint3 size = (uint3)fog.volume_size.xyz;
    if (any(id.xy >= size.xy) || id.z >= size.z)
        return;
    int2   last    = (int2)size.xy - 1;
    float3 current = g_current.Load(int4(id, 0)).rgb;
    float3 low     = current;
    float3 high    = current;
    [unroll] for (int j = -1; j <= 1; j++) {
        [unroll] for (int i = -1; i <= 1; i++) {
            float3 v = g_current.Load(int4(clamp((int2)id.xy + int2(i, j), 0, last), id.z, 0)).rgb;
            low      = min(low, v);
            high     = max(high, v);
        }
    }
    float3 value = current;
    [branch] if (history_shift.w > 0.0f) {
        float2 uv     = ((float2)id.xy + 0.5f) / (float2)size.xy;
        float3 ray    = scene_fog_volume_ray(fog, uv);
        float  centre = scene_fog_boundary_depth(fog, (float)id.z + 0.5f);
        float3 before = fog.volume_origin.xyz + ray * centre + history_shift.xyz - history.volume_origin.xyz;
        float2 before_uv;
        float  depth    = scene_fog_volume_locate(history, before, before_uv);
        float  boundary = scene_fog_boundary_index(history, depth);
        if (dot(before, history.volume_forward.xyz) > 0.0f && all(before_uv >= 0.0f) && all(before_uv <= 1.0f) &&
            boundary <= history.volume_size.z) {
            float3 previous = g_previous
                                  .SampleLevel(g_previous_sampler,
                                               float3(before_uv, boundary / history.volume_size.z), 0.0f)
                                  .rgb;
            float3 margin = (high - low) * kClampMargin;
            value         = lerp(clamp(previous, low - margin, high + margin), current, params.x);
        }
    }
    g_average[id] = float4(value, 0.0f);
}
