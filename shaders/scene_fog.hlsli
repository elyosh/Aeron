/* Fog (AeronScene_SetFog). A surface at distance d keeps
 * T = exp(-density * d) of its light, and the fog's colour makes up the
 * rest: colour * T + fog * (1 - T).
 *
 * The fog's colour is the sky in the same direction, read from the specular
 * cube, or a colour of its own. The sky is read heavily blurred: light from
 * all around lights the fog, so its colour changes slowly across the view
 * and has none of the detail of the sky far behind it. The key
 * light adds a glow toward its direction.
 *
 * The fog reaches a distance from the camera (sun_direction.w, the extent
 * of AeronScene_SetFog). Anything farther, the sky included, is seen through
 * all of it.
 *
 * With the volume (fog.c, AeronScene_SetFogQuality), a grid that follows the
 * view holds the fog up to depth R: the light the fog adds in front of a
 * point, and how much of the point's light gets through. R is where the fog
 * stops, but at most a few visibility distances. Past R, the formula covers
 * the rest of the fog.
 *
 * Blended effects only fade by T (scene_fog_effect_transmittance), because
 * what is behind them is already fogged. Effects on the sky fade like the
 * sky (scene_fog_sky_transmittance). */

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
    /* xyz: toward the key light, in world space; w: where the fog stops,
     * from the camera (0: never). With the volume, pushed out by the clear
     * space around the camera (fog.c fog_volume_end). */
    float4 sun_direction;
    /* rgb: the key light's illuminance. */
    float4 sun_color;
    /* xyz: the camera position (set without the volume too); w: the
     * volume's range R in view depth (0: no volume). The fields below are
     * zero without the volume. */
    float4 volume_origin;
    /* The world-to-view rows. w: 1 / tan of the half field of view across,
     * then down, then the depth of the first slice boundary. */
    float4 volume_right;
    float4 volume_down;
    float4 volume_forward;
    /* xy: the projection's offsets, z: the slices per unit of log depth,
     * w: the density outside the clouds, also past the volume. */
    float4 volume_grid;
    /* xyz: the cells across, down and in depth. */
    float4 volume_size;
    /* The effects' opacity targets (scene_effects_opacity.hlsli), which
     * blended effects fade by as they fade by the fog: x the render pixels
     * across one pixel of the volume effects' target, yz the viewport's
     * first render pixel, w 1 when any slot holds a target (also without
     * fog). */
    float4 effects_opacity;
    /* xyz: the camera's position, for the opacity targets (also without
     * fog). */
    float4 effects_opacity_camera;
    /* 1 where a slot holds its kind's target, 0 where it holds a
     * placeholder: x the volume effects', y the sprites', z the particles'. */
    float4 effects_opacity_slots;
};

/* How much the glow leans toward the light (Henyey-Greenstein g). */
static const float kSceneFogSunAnisotropy = 0.75f;

float scene_fog_transmittance(float density, float distance)
{
    return exp(-density * distance);
}

/* The sunlight that the fog scatters toward the camera along the unit world
 * direction `direction` (the sun glow). */
float3 scene_fog_sun(SceneFog fog, float3 direction)
{
    if (fog.color.w <= 0.0f)
        return float3(0.0f, 0.0f, 0.0f);
    const float g = kSceneFogSunAnisotropy;
    float cos_theta = dot(direction, fog.sun_direction.xyz);
    float base = max(1.0f + g * g - 2.0f * g * cos_theta, 1.0e-4f);
    float phase = (1.0f - g * g) / (4.0f * 3.14159265f * base * sqrt(base));
    return fog.sun_color.rgb * (fog.color.w * phase);
}

/* The fog's colour without the sun glow. `sky` is the specular cube's
 * colour in the fog's direction, read at mip fog.params.w. It is used only
 * when fog.params.z is above 0. */
float3 scene_fog_ambient(SceneFog fog, float3 sky)
{
    return fog.params.z > 0.0f ? sky * fog.params.z : fog.color.rgb;
}

/* The fog's colour along the unit world direction `direction`, from the
 * camera, with `sky` as in scene_fog_ambient. */
float3 scene_fog_color(SceneFog fog, float3 direction, float3 sky)
{
    return scene_fog_ambient(fog, sky) + scene_fog_sun(fog, direction);
}

float3 scene_fog_apply(float3 color, float transmittance, float3 fog_color)
{
    return lerp(fog_color, color, transmittance);
}

/* ---- The volume ----
 *
 * Each column of cells covers a patch of the view. Along a column, boundary 0
 * is the camera, boundary 1 is at view depth z1, and the next boundaries
 * are each deeper by the same factor, up to R. A depth between two
 * boundaries has a fractional index. Cell k holds the fog between the
 * camera and boundary k + 1. */

bool scene_fog_volume_on(SceneFog fog)
{
    return fog.volume_origin.w > 0.0f;
}

float scene_fog_boundary_depth(SceneFog fog, float boundary)
{
    float z1 = fog.volume_forward.w;
    return boundary <= 1.0f ? boundary * z1 : z1 * exp((boundary - 1.0f) / fog.volume_grid.z);
}

float scene_fog_boundary_index(SceneFog fog, float depth)
{
    float z1 = fog.volume_forward.w;
    return depth <= z1 ? depth / z1 : 1.0f + log(depth / z1) * fog.volume_grid.z;
}

/* The world-space ray through the view point `uv` (0 to 1 across and down),
 * scaled to a view depth of 1. */
float3 scene_fog_volume_ray(SceneFog fog, float2 uv)
{
    float2 ndc = uv * 2.0f - 1.0f;
    float  x   = (ndc.x - fog.volume_grid.x) / fog.volume_right.w;
    float  y   = (ndc.y + fog.volume_grid.y) / fog.volume_down.w;
    return fog.volume_right.xyz * x + fog.volume_down.xyz * y + fog.volume_forward.xyz;
}

/* How much of the distance to `to_point` (from the camera, `distance` long)
 * is fog past the volume. Without a volume, all of it up to the range. */
float scene_fog_distance_past_volume(SceneFog fog, float3 to_point, float distance)
{
    float range = fog.sun_direction.w;
    float fog_end = range > 0.0f ? min(distance, range) : distance;
    if (!scene_fog_volume_on(fog))
        return fog_end;
    /* The part of the line that the volume covers. */
    float depth  = dot(to_point, fog.volume_forward.xyz);
    float inside = depth > fog.volume_origin.w ? distance * (fog.volume_origin.w / depth) : distance;
    return max(fog_end - inside, 0.0f);
}

/* The same along the unit world direction `direction`, all the way out:
 * negative when the fog never stops. */
float scene_fog_sky_past_volume(SceneFog fog, float3 direction)
{
    float range = fog.sun_direction.w;
    if (range <= 0.0f)
        return -1.0f;
    float depth = dot(direction, fog.volume_forward.xyz);
    return depth > 0.0f ? max(range - fog.volume_origin.w / depth, 0.0f) : 0.0f;
}

/* The draws read the volume at SCENE_FOG_FINE times its resolution across
 * the view (scene_fog_upsample.comp), smoothed with a quadratic B-spline,
 * and blend linearly between its columns. */
#define SCENE_FOG_FINE 2.0f

/* The functions below read the integrated volume (scene_fog_integrate.comp):
 * rgb is the light the fog adds and a is the optical depth, so the
 * transmittance is exp(-a). Half floats can't hold the small transmittances
 * of dense fog, and the optical depth interpolates more evenly. Shaders
 * bind the volume as a storage texture and pass it in. shadercross numbers
 * a storage texture after the sampled textures declared before it,
 * whatever its register, so a shader must declare the volume after all of
 * its sampled textures. */

float4 scene_fog_volume_slice(Texture3D<float4> volume, int2 p0, int2 p1, float2 f, int slice)
{
    float4 a = volume.Load(int4(p0.x, p0.y, slice, 0));
    float4 b = volume.Load(int4(p1.x, p0.y, slice, 0));
    float4 c = volume.Load(int4(p0.x, p1.y, slice, 0));
    float4 d = volume.Load(int4(p1.x, p1.y, slice, 0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

/* The volume at view point `uv` and boundary index `boundary`, filtered
 * between the cells: rgb is the light the fog adds in front of that point,
 * a its optical depth. */
float4 scene_fog_volume_sample(Texture3D<float4> volume, SceneFog fog, float2 uv, float boundary)
{
    float2 size = fog.volume_size.xy * SCENE_FOG_FINE;
    float2 p    = clamp(uv * size - 0.5f, 0.0f, size - 1.0f);
    int2   p0   = (int2)p;
    int2   p1   = min(p0 + 1, (int2)size - 1);
    float2 f    = p - (float2)p0;
    /* Cell k holds boundary k + 1; boundary 0 is the camera, with nothing
     * in front of it. */
    float t = min(boundary, fog.volume_size.z) - 1.0f;
    if (t < 0.0f)
        return scene_fog_volume_slice(volume, p0, p1, f, 0) * (t + 1.0f);
    int k0 = (int)t;
    int k1 = min(k0 + 1, (int)fog.volume_size.z - 1);
    return lerp(scene_fog_volume_slice(volume, p0, p1, f, k0), scene_fog_volume_slice(volume, p0, p1, f, k1),
                t - (float)k0);
}

/* Returns the view depth of `to_point` (from the camera) and its view
 * point in `uv`. */
float scene_fog_volume_locate(SceneFog fog, float3 to_point, out float2 uv)
{
    float3 view  = float3(dot(to_point, fog.volume_right.xyz), dot(to_point, fog.volume_down.xyz),
                          dot(to_point, fog.volume_forward.xyz));
    float  depth = max(view.z, 1.0e-4f);
    float2 ndc   = float2(view.x / depth * fog.volume_right.w + fog.volume_grid.x,
                          view.y / depth * fog.volume_down.w - fog.volume_grid.y);
    uv = ndc * 0.5f + 0.5f;
    return depth;
}

/* The volume in front of `to_point`, from the camera. */
float4 scene_fog_volume_read(Texture3D<float4> volume, SceneFog fog, float3 to_point)
{
    float2 uv;
    float  depth = scene_fog_volume_locate(fog, to_point, uv);
    return scene_fog_volume_sample(volume, fog, uv, scene_fog_boundary_index(fog, depth));
}

/* The whole volume along the unit world direction `direction`, for the
 * sky. */
float4 scene_fog_volume_read_far(Texture3D<float4> volume, SceneFog fog, float3 direction)
{
    float2 uv;
    scene_fog_volume_locate(fog, direction, uv);
    return scene_fog_volume_sample(volume, fog, uv, fog.volume_size.z);
}

/* `color` at `to_point` from the camera, seen through the fog. `past` is
 * the distance past the volume (scene_fog_distance_past_volume). `fog_color`
 * is the fog's colour toward the point (scene_fog_color). It's only used
 * when `past` is above 0, so the caller can skip reading it otherwise. */
float3 scene_fog_apply_point(Texture3D<float4> volume, SceneFog fog, float3 color, float3 to_point, float past,
                             float3 fog_color)
{
    /* There are no clouds past the volume, only the fog outside them.
     * Without a volume, the fog has the same density everywhere, up to the
     * range. */
    float density = scene_fog_volume_on(fog) ? fog.volume_grid.w : fog.params.x;
    if (past > 0.0f)
        color = scene_fog_apply(color, scene_fog_transmittance(density, past), fog_color);
    if (scene_fog_volume_on(fog)) {
        float4 cells = scene_fog_volume_read(volume, fog, to_point);
        color = color * exp(-cells.a) + cells.rgb;
    }
    return color;
}

/* What a blended effect at `world_position` keeps of its light. */
float scene_fog_effect_transmittance(Texture3D<float4> volume, SceneFog fog, float3 world_position)
{
    if (fog.params.x <= 0.0f)
        return 1.0f;
    float3 to_point = world_position - fog.volume_origin.xyz;
    float  past     = scene_fog_distance_past_volume(fog, to_point, length(to_point));
    float  depth    = past * (scene_fog_volume_on(fog) ? fog.volume_grid.w : fog.params.x);
    if (scene_fog_volume_on(fog))
        depth += scene_fog_volume_read(volume, fog, to_point).a;
    return exp(-depth);
}

/* What the fog leaves of the sky along the world direction `direction`. */
float scene_fog_sky_transmittance(Texture3D<float4> volume, SceneFog fog, float3 direction)
{
    if (fog.params.x <= 0.0f)
        return 1.0f;
    if (!scene_fog_volume_on(fog))
        return 1.0f - fog.params.y;
    /* When the fog never stops, it hides the sky completely. */
    float past = scene_fog_sky_past_volume(fog, direction);
    if (past < 0.0f)
        return 0.0f;
    return exp(-scene_fog_volume_read_far(volume, fog, direction).a - fog.volume_grid.w * past);
}

#endif
