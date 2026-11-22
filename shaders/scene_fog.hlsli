/* Fog (AeronScene_SetFog). A surface at distance d keeps
 * T = exp(-density * d) of its light, and the fog's colour makes up the
 * rest: colour * T + fog * (1 - T).
 *
 * The fog's colour is the sky in the same direction, read from the specular
 * cube, or a colour of its own. The sky is read heavily blurred: the fog is
 * lit by light from all around, so its colour changes slowly across the view
 * and has none of the sky's detail, which is far behind the fog. The key
 * light adds a glow toward its direction.
 *
 * The fog ends at its range from the camera (sun_direction.w), when it has
 * one: everything past it is seen through all of the range.
 *
 * With the volume (fog.c, AeronScene_SetFogQuality), the fog up to depth R
 * comes from a grid that follows the view: the light the fog adds in front
 * of a point, and how much of the point's light gets through. R is the
 * range, or without one the fog's visibility; past it, the formula covers
 * the rest of the distance.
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
    /* xyz: toward the key light, in world space; w: the fog's range (0: no
     * end). */
    float4 sun_direction;
    /* rgb: the key light's illuminance. */
    float4 sun_color;
    /* The volume. xyz: the camera position, w: its range R in view depth
     * (0: no volume). */
    float4 volume_origin;
    /* The world-to-view rows. w: 1 / tan of the half field of view across,
     * then down, then the depth of the first slice boundary. */
    float4 volume_right;
    float4 volume_down;
    float4 volume_forward;
    /* xy: the projection's offsets, z: the slices per unit of log depth,
     * w: the density between the clumps (the density without them). */
    float4 volume_grid;
    /* xyz: the cells across, down and in depth. */
    float4 volume_size;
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

/* ---- The volume ----
 *
 * Each column of cells covers a patch of the view. Along a column, the
 * slice boundaries are at view depth 0, then at the first boundary z1, then
 * at depths that grow by the same factor up to R. Boundary b, counted from
 * 0 at the camera, has a fractional index between those. Cell k holds what
 * lies between the camera and boundary k + 1. */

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
 * is in fog past the volume. Without a volume, all of it up to the range. */
float scene_fog_distance_past_volume(SceneFog fog, float3 to_point, float distance)
{
    float range = fog.sun_direction.w;
    if (!scene_fog_volume_on(fog))
        return range > 0.0f ? min(distance, range) : distance;
    /* With a range, the volume holds all of the fog. */
    if (range > 0.0f)
        return 0.0f;
    float depth = dot(to_point, fog.volume_forward.xyz);
    return depth > fog.volume_origin.w ? distance * (1.0f - fog.volume_origin.w / depth) : 0.0f;
}

/* The functions below read the integrated volume (scene_fog_integrate.comp):
 * rgb the light the fog adds, a the optical depth: the transmittance is
 * exp(-a). Half floats can't hold the small transmittances of dense fog,
 * and the optical depth also interpolates more evenly. Shaders bind it as a
 * storage texture and pass it in. shadercross numbers a storage texture
 * after the sampled textures declared before it, whatever its register, so
 * a shader must declare the volume after all of its sampled textures. */

float4 scene_fog_volume_slice(Texture3D<float4> volume, int2 p0, int2 p1, float2 f, int slice)
{
    float4 a = volume.Load(int4(p0.x, p0.y, slice, 0));
    float4 b = volume.Load(int4(p1.x, p0.y, slice, 0));
    float4 c = volume.Load(int4(p0.x, p1.y, slice, 0));
    float4 d = volume.Load(int4(p1.x, p1.y, slice, 0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

/* The volume at view point `uv` and boundary index `boundary`, filtered
 * between the cells: rgb the light the fog adds in front of that point,
 * a its optical depth. */
float4 scene_fog_volume_sample(Texture3D<float4> volume, SceneFog fog, float2 uv, float boundary)
{
    int3   size = (int3)fog.volume_size.xyz;
    float2 p    = clamp(uv * fog.volume_size.xy - 0.5f, 0.0f, fog.volume_size.xy - 1.0f);
    int2   p0   = (int2)p;
    int2   p1   = min(p0 + 1, size.xy - 1);
    float2 f    = p - (float2)p0;
    /* Cell k holds boundary k + 1; boundary 0 is the camera, with nothing
     * in front of it. */
    float t = min(boundary, fog.volume_size.z) - 1.0f;
    if (t < 0.0f)
        return scene_fog_volume_slice(volume, p0, p1, f, 0) * (t + 1.0f);
    int k0 = (int)t;
    int k1 = min(k0 + 1, size.z - 1);
    return lerp(scene_fog_volume_slice(volume, p0, p1, f, k0), scene_fog_volume_slice(volume, p0, p1, f, k1),
                t - (float)k0);
}

/* Where `to_point` (from the camera) is in the view: its view depth and
 * its view point. */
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

/* `color` at `to_point` from the camera, seen through the fog. `fog_color`
 * is the fog's colour toward the point (scene_fog_color). It's needed only
 * for the distance past the volume, `past` (scene_fog_distance_past_volume),
 * so the caller reads it only when `past` is above 0. */
float3 scene_fog_apply_point(Texture3D<float4> volume, SceneFog fog, float3 color, float3 to_point, float past,
                             float3 fog_color)
{
    /* Past the volume there are no clumps: only the fog between them.
     * Without a volume, the fog has the average density everywhere, up to
     * the range. */
    float density = scene_fog_volume_on(fog) ? fog.volume_grid.w : fog.params.x;
    if (past > 0.0f)
        color = scene_fog_apply(color, scene_fog_transmittance(density, past), fog_color);
    if (scene_fog_volume_on(fog)) {
        float4 cells = scene_fog_volume_read(volume, fog, to_point);
        color = color * exp(-cells.a) + cells.rgb;
    }
    return color;
}

#endif
