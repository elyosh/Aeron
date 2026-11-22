/* Fog with the same density everywhere (AeronScene_SetFog). A surface at
 * distance d keeps T = exp(-density * d) of its light, and the fog's colour
 * makes up the rest: colour * T + fog * (1 - T).
 *
 * The fog's colour is the sky in the same direction, read from the specular
 * cube, or a colour of its own. The sky is read heavily blurred: the fog is
 * lit by light from all around, so its colour changes slowly across the view
 * and has none of the sky's detail, which is far behind the fog. The key
 * light adds a glow toward its direction.
 *
 * Blended effects only fade by T (scene_fog_fade): what is behind them is
 * already in fog. */

#ifndef SCENE_FOG_HLSLI
#define SCENE_FOG_HLSLI

/* Mirrors AeronSceneFogGPU (src/scene/internal.h). */
struct SceneFog
{
    /* x: the density per world unit (0: no fog), y: the sky's opacity,
     * z: the scale of the specular cube's radiance (0: the fog has its own
     * colour), w: the cube's mip to read. */
    float4 params;
    /* rgb: the fog's own colour, w: the sun glow. */
    float4 color;
    /* xyz: toward the key light, in world space. */
    float4 sun_direction;
    /* rgb: the key light's illuminance. */
    float4 sun_color;
};

/* How much the glow leans toward the light (Henyey-Greenstein g). */
static const float kSceneFogSunAnisotropy = 0.75f;

float scene_fog_transmittance(float density, float distance)
{
    return exp(-density * distance);
}

/* The fog's colour along the unit world direction `direction`, from the
 * camera. `sky` is the specular cube's colour in that direction, read at
 * mip fog.params.w. It is used only when fog.params.z is above 0. */
float3 scene_fog_color(SceneFog fog, float3 direction, float3 sky)
{
    float3 color = fog.params.z > 0.0f ? sky * fog.params.z : fog.color.rgb;
    if (fog.color.w > 0.0f) {
        const float g = kSceneFogSunAnisotropy;
        float cos_theta = dot(direction, fog.sun_direction.xyz);
        float base = max(1.0f + g * g - 2.0f * g * cos_theta, 1.0e-4f);
        float phase = (1.0f - g * g) / (4.0f * 3.14159265f * base * sqrt(base));
        color += fog.sun_color.rgb * (fog.color.w * phase);
    }
    return color;
}

float3 scene_fog_apply(float3 color, float transmittance, float3 fog_color)
{
    return lerp(fog_color, color, transmittance);
}

/* What a blended effect at `world_position` keeps of its light, for the
 * fades. `camera` holds the camera position and the density
 * (AeronSceneInternal_FogCamera). */
float scene_fog_fade(float4 camera, float3 world_position)
{
    if (camera.w <= 0.0f)
        return 1.0f;
    return scene_fog_transmittance(camera.w, length(world_position - camera.xyz));
}

#endif
