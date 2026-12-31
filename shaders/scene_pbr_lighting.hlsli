/*
 * Shared PBR lighting building blocks for the cooked-glb mesh
 * fragment shader.
 *
 * Provides:
 *   - compact, caller-selected cbuffer declarations.
 *   - PbrMaterialParams struct — function-parameter type used by
 *     cook_torrance_spec; the consumer constructs an instance per
 *     fragment from its per-material data.
 *   - world_ambient(N) — Valve/HL2 ambient-cube fill.
 *   - cook_torrance_spec(N, V, L, mp) — GGX D · Smith-Schlick G ·
 *     Schlick F specular BRDF.
 */

#ifndef AERON_SCENE_PBR_LIGHTING_INCLUDED
#define AERON_SCENE_PBR_LIGHTING_INCLUDED

#ifndef AERON_DIRECTIONAL_SHADOW_ONLY
struct PbrMaterialParams
{
    float  spec_intensity;
    float  roughness;
    float3 F0;
    /* Fresnel at grazing incidence: 1 except for KHR_materials_specular
     * dielectrics, where it is specularFactor. */
    float  F90;
    float3 albedo;
};

#ifndef AERON_PBR_LIGHT_UNIFORM_REGISTER
#define AERON_PBR_LIGHT_UNIFORM_REGISTER b1
#endif

/* FS-side mirror of the per-camera light + world-ambient environment.
 * Pushed once per pass by the host. */
cbuffer PbrLightFS : register(AERON_PBR_LIGHT_UNIFORM_REGISTER, space3)
{
    /* Directional lights do not light anything inside a probe grid,
     * because a probe set is treated as sealed. Nonzero when the key light
     * is in the probe sets' bake (for example a hangar ceiling light). Its
     * shadow inside the grid then removes `key_probe_shadow` (0-1) of the
     * probe light that comes from the light's side, whichever way the
     * surface faces. When `key_shadow_facing` is nonzero, the shadow
     * instead applies only as much as the surface faces the light (N.L),
     * for comparison. */
    float key_shadow_in_probes;
    float key_probe_shadow;
    float debug_isolate_term;
    float key_shadow_facing;
    float reserved_xvt; /* formerly the XvT flat-shading switch */
    float ssao_intensity;
    float ssao_power;
    /* Unused; they keep the layout the hosts write. Two floats, not a
     * float2: a float2 would start at byte 32 instead of 28 and move the
     * fields after it. */
    float reserved_ssao_rt_w;
    float reserved_ssao_rt_h;
    float ssao_direct;
    float spec_geom_adapt;
    /* Unused. This was the camera position; the shaders now read
     * fs_cluster_camera_position. */
    float4 reserved_camera_pos;
    /* Engine ships `light_world` (propagation direction); the snapshot
     * negates it on the way in so `fs_directional_dir` arrives as the
     * "to-light" direction (surface → light) — the standard L for
     * Blinn-PBR. */
    float3 fs_directional_dir;    float _pad_fs_dir;
    float3 sun_color;             float _pad_sun;
    float3 amb_pos_x;             float _pad_amb_px;
    float3 amb_neg_x;             float _pad_amb_nx;
    float3 amb_pos_y;             float _pad_amb_py;
    float3 amb_neg_y;             float _pad_amb_ny;
    float3 amb_pos_z;             float _pad_amb_pz;
    float3 amb_neg_z;             float _pad_amb_nz;
    /* Additional diffuse-only directional lights (XWA scenes carry
     * several backdrop suns/planets; the classic sums plain Lambert
     * contributions per light, with no specular). Unused slots have zero
     * illuminance. dir = surface -> light. */
    float4 fs_extra_dir[3];
    float4 fs_extra_col[3];
    /* The least diffuse light from the environment: rgb, and the inverse
     * of its luminance in w (0 when there is no minimum). */
	float4 fs_ambient_minimum;
	/* Reserved: formerly the diffuse environment, now in the scene
	 * lighting block (b2). Keeps the 368-byte layout games mirror. */
	float4 fs_reserved_environment[4];
};

#include "scene_point_light.hlsli"
#ifndef AERON_PBR_POINT_LIGHT_REGISTER
#define AERON_PBR_POINT_LIGHT_REGISTER t9
#endif
StructuredBuffer<PbrPointLight> fs_point_lights : register(AERON_PBR_POINT_LIGHT_REGISTER, space2);
/* The fragment-side b2 block is the scene lighting block: clustered-light
 * parameters followed by the image-based lighting environment. */
#define AERON_SCENE_LIGHTING_ENVIRONMENT 1
#include "scene_clustered_lights.hlsli"
#endif

#ifndef AERON_DIRECTIONAL_SHADOW_UNIFORM_REGISTER
#define AERON_DIRECTIONAL_SHADOW_UNIFORM_REGISTER b1
#endif

cbuffer DirectionalShadowFS : register(AERON_DIRECTIONAL_SHADOW_UNIFORM_REGISTER, space3)
{
    row_major float4x4 shadow_view_proj[4];
    float4 shadow_atlas_scale_bias[4];
    float4 shadow_atlas_clamp[4];
    float4 shadow_split_data[4];
    float4 shadow_texel_data[4]; /* world units/texel XY, normalized depth/texel XY */
    float4 shadow_params;         /* enabled, count, reserved, debug */
    float4 shadow_camera_pos;    /* xyz position; w reserved */
    float4 shadow_camera_forward; /* xyz forward; w reserved */
    float4 shadow_bias;           /* normal texels, depth texels, reserved, max distance */
    float4 shadow_fade;           /* start, end, inverse atlas width and height */
    float4 shadow_pcss;           /* reserved, tan angular radius, max radius, minimum radius */
    float4 shadow_pcss_temporal;  /* enabled, FSR temporal phase, reserved, reserved */
    float4 shadow_light_dir;      /* xyz = normalized surface-to-light direction */
};

#ifndef AERON_SHADOW_COMPARISON_TEXTURE_REGISTER
#define AERON_SHADOW_COMPARISON_TEXTURE_REGISTER t5
#define AERON_SHADOW_COMPARISON_SAMPLER_REGISTER s5
#define AERON_SHADOW_DEPTH_TEXTURE_REGISTER t6
#define AERON_SHADOW_DEPTH_SAMPLER_REGISTER s6
#endif

Texture2D<float> g_directional_shadow
    : register(AERON_SHADOW_COMPARISON_TEXTURE_REGISTER, space2);
SamplerComparisonState g_directional_shadow_sampler
    : register(AERON_SHADOW_COMPARISON_SAMPLER_REGISTER, space2);
/* AERON_SHADOW_DEPTH_TEXTURE 0: the shader doesn't declare the raw depth,
 * which only the PCSS blocker search reads, and sample_shadow_raw_depth
 * returns the far depth. Such a shader must never run the search. */
#ifndef AERON_SHADOW_DEPTH_TEXTURE
#define AERON_SHADOW_DEPTH_TEXTURE 1
#endif
#if AERON_SHADOW_DEPTH_TEXTURE
Texture2D<float> g_directional_shadow_depth
    : register(AERON_SHADOW_DEPTH_TEXTURE_REGISTER, space2);
SamplerState g_directional_shadow_depth_sampler
    : register(AERON_SHADOW_DEPTH_SAMPLER_REGISTER, space2);
#endif

float sample_shadow_tap(uint cascade, float2 local_uv, float receiver_depth,
                        float2 receiver_depth_per_texel, float2 offset)
{
    float4 scale_bias = shadow_atlas_scale_bias[cascade];
    float2 atlas_uv = local_uv * scale_bias.xy + scale_bias.zw;
    atlas_uv = clamp(atlas_uv + offset * shadow_fade.zw,
                     shadow_atlas_clamp[cascade].xy,
                     shadow_atlas_clamp[cascade].zw);
    float tap_receiver_depth =
        saturate(receiver_depth + dot(receiver_depth_per_texel, offset));
    return g_directional_shadow.SampleCmpLevelZero(
        g_directional_shadow_sampler, atlas_uv, tap_receiver_depth);
}

float sample_shadow_raw_depth(uint cascade, float2 local_uv, float2 offset)
{
#if AERON_SHADOW_DEPTH_TEXTURE
    float4 scale_bias = shadow_atlas_scale_bias[cascade];
    float2 atlas_uv = local_uv * scale_bias.xy + scale_bias.zw;
    atlas_uv = clamp(atlas_uv + offset * shadow_fade.zw,
                     shadow_atlas_clamp[cascade].xy,
                     shadow_atlas_clamp[cascade].zw);
    return g_directional_shadow_depth.SampleLevel(
        g_directional_shadow_depth_sampler, atlas_uv, 0.0f);
#else
    /* Reversed Z: nothing in front of the receiver. */
    return 0.0f;
#endif
}

float2 shadow_pcss_filter_rotation(float2 screen_position)
{
    if (shadow_pcss_temporal.x == 0.0f) {
        return float2(1.0f, 0.0f);
    }

    /* Fine screen-space noise is reprojected and accumulated by FSR. The
     * golden-angle phase visits a low-discrepancy sequence of orientations. */
    float2 pixel = floor(screen_position);
    float spatial_phase = frac(52.9829189f * frac(
        dot(pixel, float2(0.06711056f, 0.00583715f))));
    float temporal_phase = frac(shadow_pcss_temporal.y * 0.38196601125f);
    float sine;
    float cosine;
    sincos(frac(spatial_phase + temporal_phase) * 6.28318530718f,
           sine, cosine);
    return float2(cosine, sine);
}

float2 rotate_shadow_disk_offset(float2 offset, float2 rotation)
{
    return float2(offset.x * rotation.x - offset.y * rotation.y,
                  offset.x * rotation.y + offset.y * rotation.x);
}

/* Blocker search keeps a centre sample for thin occluders, then distributes
 * the remaining taps from the centre to the edge of the adaptive footprint. */
static const float2 pcss_blocker_offsets[16] = {
    float2( 0.0000f,  0.0000f),
    float2(-0.1904f,  0.1744f),
    float2( 0.0319f, -0.3638f),
    float2( 0.2721f,  0.3549f),
    float2(-0.5085f, -0.0899f),
    float2( 0.4871f, -0.3099f),
    float2(-0.1642f,  0.6108f),
    float2(-0.3149f, -0.6062f),
    float2( 0.6860f,  0.2505f),
    float2(-0.7160f,  0.2956f),
    float2( 0.3461f, -0.7395f),
    float2( 0.2563f,  0.8171f),
    float2(-0.7739f, -0.4485f),
    float2( 0.9092f, -0.1999f),
    float2(-0.5556f,  0.7903f),
    float2(-0.1285f, -0.9917f)
};

/* Low-discrepancy disk of the 16 filter taps. */
static const float2 pcss_filter_offsets[16] = {
    float2(-0.5214f,  0.4776f),
    float2( 0.0437f, -0.4981f),
    float2( 0.5269f,  0.6873f),
    float2(-0.3481f, -0.0616f),
    float2( 0.6670f, -0.4243f),
    float2(-0.1590f,  0.5914f),
    float2(-0.4311f, -0.8301f),
    float2( 0.2348f,  0.0858f),
    float2(-0.6933f,  0.2862f),
    float2( 0.2369f, -0.5063f),
    float2( 0.2698f,  0.8601f),
    float2(-0.3746f, -0.2171f),
    float2( 0.8098f, -0.1780f),
    float2(-0.3804f,  0.5411f),
    float2(-0.1244f, -0.9602f),
    float2( 0.1352f,  0.1139f)
};

/* `lit` is set when the search finds no blocker and covers `lit_radius`,
 * the filter's extent at its smallest: the filter would then compare
 * against unoccluded texels only, so the caller skips it. */
float2 pcss_filter_radius(uint cascade, float2 local_uv,
                          float physical_receiver_depth, float comparison_receiver_depth,
                          float2 physical_depth_per_texel,
                          float2 comparison_depth_per_texel, float2 lit_radius,
                          out bool lit)
{
    lit = false;
    float2 normalized_depth_per_texel =
        max(shadow_texel_data[cascade].zw, 1.0e-9f.xx);
    /* A directional source can only be occluded between the receiver and
     * the light-facing end of the orthographic projection. Limit the search
     * to that physical footprint, then apply the configured penumbra cap. */
    float2 search_radius = min(
        shadow_pcss.z.xx,
        max(1.0f - physical_receiver_depth, 0.0f) *
            shadow_pcss.y / normalized_depth_per_texel);
    float blocker_delta_sum = 0.0f;
    float blocker_count = 0.0f;
    [unroll] for (int tap = 0; tap < 16; tap++) {
        float2 offset = pcss_blocker_offsets[tap] * search_radius;
        float tap_comparison_depth = saturate(
            comparison_receiver_depth + dot(comparison_depth_per_texel, offset));
        float blocker_depth = sample_shadow_raw_depth(cascade, local_uv, offset);
        /* Reversed Z: a blocker closer to the light has greater depth. */
        if (blocker_depth > tap_comparison_depth) {
            float tap_physical_depth = saturate(
                physical_receiver_depth + dot(physical_depth_per_texel, offset));
            blocker_delta_sum += max(blocker_depth - tap_physical_depth, 0.0f);
            blocker_count += 1.0f;
        }
    }
    if (blocker_count == 0.0f) {
        lit = all(search_radius >= lit_radius + 1.0f);
        return shadow_pcss.w.xx;
    }

    float2 blocker_distance_texels =
        (blocker_delta_sum / blocker_count) /
        normalized_depth_per_texel;
    float2 penumbra_radius = blocker_distance_texels * shadow_pcss.y;
    return clamp(penumbra_radius, shadow_pcss.w.xx, shadow_pcss.z.xx);
}

/* 16 comparison taps over an ellipse: `shape` maps the unit disk to it. */
float sample_shadow_pcss_ellipse(uint cascade, float2 local_uv, float receiver_depth,
                                 float2 receiver_depth_per_texel, float2x2 shape,
                                 float2 rotation)
{
    float visibility = 0.0f;
    [unroll] for (int tap = 0; tap < 16; tap++) {
        float2 offset = mul(shape, rotate_shadow_disk_offset(
            pcss_filter_offsets[tap], rotation));
        visibility += sample_shadow_tap(
            cascade, local_uv, receiver_depth, receiver_depth_per_texel, offset);
    }
    return visibility * (1.0f / 16.0f);
}

/* Contact-hardening PCSS, or with `single_tap` one hardware-filtered
 * comparison. */
float sample_shadow_cascade(uint cascade, float3 world_pos, float3 geometric_normal,
                            float3 world_pos_dx, float3 world_pos_dy,
                            float2 screen_position, bool single_tap)
{
    float4x4 view_proj = shadow_view_proj[cascade];
    float4 physical_clip = mul(view_proj, float4(world_pos, 1.0f));
    /* Move the receiver laterally in light space. Expressing the offset in
     * cascade texels keeps the separation consistent across fits and shadow
     * resolutions without coupling it to the filter width. */
    float3 light_dir = shadow_light_dir.xyz;
    float3 lateral_normal = geometric_normal -
                            light_dir * dot(light_dir, geometric_normal);
    float grazing = 1.0f - saturate(dot(geometric_normal, light_dir));
    float grazing2 = grazing * grazing;
    grazing = grazing2 * grazing2;
    float usable_texels = shadow_atlas_scale_bias[cascade].x /
                          max(shadow_fade.z, 1.0e-9f);
    float2 lateral_texel_vector = float2(
        dot(view_proj[0].xyz, lateral_normal),
        dot(view_proj[1].xyz, lateral_normal)) * (0.5f * usable_texels);
    float lateral_length_sq = dot(lateral_normal, lateral_normal);
    float projected_length_sq = dot(lateral_texel_vector, lateral_texel_vector);
    float directional_world_per_texel = sqrt(
        lateral_length_sq / max(projected_length_sq, 1.0e-12f));
    float3 normal_offset = lateral_normal *
                           (grazing * shadow_bias.x * directional_world_per_texel);
    float3 biased_world = world_pos + normal_offset;
    float4 clip = mul(view_proj, float4(biased_world, 1.0f));
    float3 ndc = clip.xyz / max(abs(clip.w), 1.0e-6f);
    if (any(abs(ndc.xy) > 1.0f.xx) || ndc.z < 0.0f || ndc.z > 1.0f) {
        return 1.0f;
    }
    float2 local_uv = float2(ndc.x * 0.5f + 0.5f, -ndc.y * 0.5f + 0.5f);
    float receiver_depth = saturate(ndc.z + shadow_bias.y *
                                    shadow_split_data[cascade].w);
    float physical_receiver_depth =
        saturate(physical_clip.z / max(abs(physical_clip.w), 1.0e-6f));
    float2 physical_depth_per_texel = float2(0.0f, 0.0f);
    float2 receiver_depth_per_texel = float2(0.0f, 0.0f);
    if (!single_tap) {
        float2 local_uv_dx = float2(
            dot(view_proj[0].xyz, world_pos_dx) * 0.5f,
            -dot(view_proj[1].xyz, world_pos_dx) * 0.5f);
        float2 local_uv_dy = float2(
            dot(view_proj[0].xyz, world_pos_dy) * 0.5f,
            -dot(view_proj[1].xyz, world_pos_dy) * 0.5f);
        float2 uv_dx = local_uv_dx * shadow_atlas_scale_bias[cascade].xy;
        float2 uv_dy = local_uv_dy * shadow_atlas_scale_bias[cascade].xy;
        float depth_dx = dot(view_proj[2].xyz, world_pos_dx);
        float depth_dy = dot(view_proj[2].xyz, world_pos_dy);
        float determinant = uv_dx.x * uv_dy.y - uv_dx.y * uv_dy.x;
        if (abs(determinant) > 1.0e-12f) {
            float inverse_determinant = rcp(determinant);
            float2 depth_gradient = float2(
                uv_dy.y * depth_dx - uv_dx.y * depth_dy,
                uv_dx.x * depth_dy - uv_dy.x * depth_dx) * inverse_determinant;
            /* Near a light-grazing projection the mathematical gradient
             * becomes unbounded and can flip sign under tiny raster or
             * cascade changes. Fade it out using the geometric incidence;
             * smoothstep's quadratic approach to zero suppresses the 1/N.L
             * divergence. The endpoint matches the existing eight-texel
             * maximum useful receiver-plane slope. */
            const float max_receiver_plane_slope = 8.0f;
            float receiver_plane_incidence = abs(dot(geometric_normal, light_dir));
            float receiver_plane_weight = smoothstep(
                0.0f, rcp(max_receiver_plane_slope), receiver_plane_incidence);
            physical_depth_per_texel =
                depth_gradient * shadow_fade.zw * receiver_plane_weight;
            float gradient_limit = max(
                shadow_split_data[cascade].w * max_receiver_plane_slope, 1.0e-7f);
            physical_depth_per_texel = clamp(
                physical_depth_per_texel, -gradient_limit.xx, gradient_limit.xx);
            receiver_depth_per_texel = physical_depth_per_texel;
            receiver_depth_per_texel = clamp(
                receiver_depth_per_texel, -gradient_limit.xx, gradient_limit.xx);
        }
    }
    if (single_tap) {
        return sample_shadow_tap(cascade, local_uv, receiver_depth,
                                 receiver_depth_per_texel, float2(0.0f, 0.0f));
    }
    float2 rotation = shadow_pcss_filter_rotation(screen_position);
    /* The filter also covers the shadow texels under the pixel. Like a
     * mipmap, it then reads all of them instead of
     * skipping most where the pixel covers many, as on distant ships.
     * Where the surface is seen at a low angle, the pixel covers a long,
     * thin strip of the map, so the filter is an ellipse along the strip:
     * a disk would also blur across it, which shows as a gray outline
     * along ships. `step_x` and `step_y` are the steps to the next pixel,
     * in shadow texels. */
    float2 texel_scale = 0.5f * shadow_atlas_scale_bias[cascade].xy / shadow_fade.zw;
    float2 step_x = float2(dot(view_proj[0].xyz, world_pos_dx),
                           -dot(view_proj[1].xyz, world_pos_dx)) * texel_scale;
    float2 step_y = float2(dot(view_proj[0].xyz, world_pos_dy),
                           -dot(view_proj[1].xyz, world_pos_dy)) * texel_scale;
    /* The pixel's footprint has the spread of an ellipse with covariance
     * (step_x step_x^T + step_y step_y^T) / 3, in unit-disk terms. */
    float footprint_xx = (step_x.x * step_x.x + step_y.x * step_y.x) / 3.0f;
    float footprint_xy = (step_x.x * step_x.y + step_y.x * step_y.y) / 3.0f;
    float footprint_yy = (step_x.y * step_x.y + step_y.y * step_y.y) / 3.0f;
    float max_radius_sq = shadow_pcss.z * shadow_pcss.z;
    float2 lit_radius = min(sqrt(shadow_pcss.w * shadow_pcss.w + float2(footprint_xx, footprint_yy)),
                            shadow_pcss.z.xx);
    bool lit;
    float2 filter_radius = pcss_filter_radius(
        cascade, local_uv, physical_receiver_depth, receiver_depth,
        physical_depth_per_texel, receiver_depth_per_texel, lit_radius, lit);
    if (lit) {
        return 1.0f;
    }
    /* Adding the spreads of the penumbra disk and of the footprint
     * approximates the filter that covers both. */
    float xx = filter_radius.x * filter_radius.x + footprint_xx;
    float xy = footprint_xy;
    float yy = filter_radius.y * filter_radius.y + footprint_yy;
    /* The ellipse's axes, each limited to the largest radius. */
    float half_trace = 0.5f * (xx + yy);
    float spread = sqrt(max(half_trace * half_trace - (xx * yy - xy * xy), 0.0f));
    float major = min(half_trace + spread, max_radius_sq);
    float minor = min(max(half_trace - spread, 0.0f), max_radius_sq);
    float2 axis = abs(xy) > 1.0e-12f ? normalize(float2(xy, half_trace + spread - xx))
                                     : (xx >= yy ? float2(1.0f, 0.0f) : float2(0.0f, 1.0f));
    float2 across = float2(-axis.y, axis.x);
    float major_radius = sqrt(major);
    float minor_radius = sqrt(minor);
    float2x2 shape = float2x2(
        major_radius * axis.x * axis.x + minor_radius * across.x * across.x,
        major_radius * axis.x * axis.y + minor_radius * across.x * across.y,
        major_radius * axis.x * axis.y + minor_radius * across.x * across.y,
        major_radius * axis.y * axis.y + minor_radius * across.y * across.y);
    return sample_shadow_pcss_ellipse(
        cascade, local_uv, receiver_depth, receiver_depth_per_texel, shape, rotation);
}

float directional_shadow_visibility(float3 world_pos, float3 geometric_normal,
                                    float ndotl, float3 world_pos_dx,
                                    float3 world_pos_dy, float2 screen_position,
                                    bool single_tap, out uint cascade_index,
                                    out float cascade_blend, out float shadow_coverage)
{
    cascade_index = 4u;
    cascade_blend = 0.0f;
    shadow_coverage = 0.0f;
    if (shadow_params.x == 0.0f) {
        return 1.0f;
    }
    float view_depth = dot(world_pos - shadow_camera_pos.xyz,
                           shadow_camera_forward.xyz);
    uint cascade_count = min((uint)shadow_params.y, 4u);
    if (cascade_count == 0u || view_depth < 0.0f || view_depth > shadow_bias.w) {
        return 1.0f;
    }
    [unroll] for (uint c = 0u; c < 4u; c++) {
        if (c < cascade_count && view_depth <= shadow_split_data[c].y) {
            cascade_index = c;
            break;
        }
    }
    if (cascade_index >= cascade_count) {
        return 1.0f;
    }
    if (cascade_index + 1u < cascade_count &&
        view_depth > shadow_split_data[cascade_index].z) {
        cascade_blend = saturate(
            (view_depth - shadow_split_data[cascade_index].z) /
            max(shadow_split_data[cascade_index].y -
                shadow_split_data[cascade_index].z, 1.0e-4f));
    }
    shadow_coverage = 1.0f;
    if (view_depth > shadow_fade.x) {
        shadow_coverage = 1.0f - saturate(
            (view_depth - shadow_fade.x) /
            max(shadow_fade.y - shadow_fade.x, 1.0e-4f));
    }
    /* Keep cascade debug bands independent of surface orientation. The
     * directional contribution is zero here, so no shadow lookup is needed. */
    if (ndotl <= 0.0f) {
        return 1.0f;
    }
    float visibility = sample_shadow_cascade(cascade_index, world_pos,
                                              geometric_normal,
                                              world_pos_dx, world_pos_dy,
                                              screen_position, single_tap);
    if (cascade_blend > 0.0f) {
        float next_visibility = sample_shadow_cascade(
            cascade_index + 1u, world_pos, geometric_normal,
            world_pos_dx, world_pos_dy, screen_position, single_tap);
        visibility = lerp(visibility, next_visibility, cascade_blend);
    }
    return lerp(1.0f, visibility, shadow_coverage);
}

#ifndef AERON_DIRECTIONAL_SHADOW_ONLY
/* How far, as a fraction of the view distance, the depth of a visibility
 * texel can be from the pixel's before it stops counting. A texel this far
 * keeps 37% of its weight. */
static const float kScreenVisibilityDepthTolerance = 0.02f;
/* Past this many tolerances, a texel's weight is below 0.01%, and the texel
 * belongs to another surface. */
static const float kScreenVisibilityMatchLimit = 3.0f;

/* Reads the half-resolution visibility pass (scene_ssao.hlsli) for the
 * full-resolution pixel at `pixel` (SV_Position.xy) and reverse-Z `depth`.
 * Texel j holds full-resolution pixel 2j + 1, with its depth in A. Plain
 * bilinear filtering mixes in the texels of other surfaces at edges: a
 * surface in a cast shadow then took the sun's light from the sky or from
 * a lit surface behind it. Each of the four nearest texels is weighed by
 * how close its depth is to the pixel's, and when none is close, the
 * closest one is used.
 *
 * `matched` is false when none of the four texels is on the pixel's
 * surface. With MSAA, this happens at silhouettes: the visibility pass
 * works from the single-sample prepass, but the MSAA pass also shades
 * pixels whose centre the surface doesn't cover. The texels there can all
 * be sky, which is fully lit, so the caller must read the shadow map
 * itself. */
float4 read_screen_visibility(Texture2D<float4> visibility, float2 pixel, float depth, out bool matched)
{
    uint width, height;
    visibility.GetDimensions(width, height);
    int2 last = int2(width, height) - 1;
    float2 position = (pixel - 1.5f) * 0.5f;
    float2 base = floor(position);
    float2 fraction = position - base;
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float weight_sum = 0.0f;
    float4 closest = float4(1.0f, 1.0f, 1.0f, 0.0f);
    float closest_difference = 1.0e30f;
    [unroll] for (int k = 0; k < 4; k++) {
        int2 offset = int2(k & 1, k >> 1);
        float4 texel = visibility.Load(int3(clamp(int2(base) + offset, int2(0, 0), last), 0));
        float2 bilinear = lerp(1.0f - fraction, fraction, float2(offset));
        /* Reverse-Z depth is near / z, so this is also the relative
         * difference of the view distances. */
        float difference = abs(texel.a - depth) / max(depth, 1.0e-12f);
        float x = difference / kScreenVisibilityDepthTolerance;
        float weight = bilinear.x * bilinear.y * exp(-x * x);
        sum += texel * weight;
        weight_sum += weight;
        if (difference < closest_difference) {
            closest_difference = difference;
            closest = texel;
        }
    }
    matched = closest_difference < kScreenVisibilityMatchLimit * kScreenVisibilityDepthTolerance;
    return weight_sum > 1.0e-4f ? sum / weight_sum : closest;
}

/* World-axis ambient irradiance for a unit-length surface normal.
 * Squared components naturally sum to 1, so the blend stays energy-
 * preserving regardless of N's orientation. Valve / HL2 ambient
 * cube formulation. */
float3 world_ambient(float3 N)
{
    float3 n2 = N * N;
    float3 amb_x = (N.x >= 0.0f) ? amb_pos_x : amb_neg_x;
    float3 amb_y = (N.y >= 0.0f) ? amb_pos_y : amb_neg_y;
    float3 amb_z = (N.z >= 0.0f) ? amb_pos_z : amb_neg_z;
    return n2.x * amb_x + n2.y * amb_y + n2.z * amb_z;
}

/* Returns how much light to add to `light` to reach the ambient minimum.
 * Returns 0 if `light` is already as bright as the minimum. */
float3 ambient_fill_missing(float3 light)
{
    float lit = dot(light, float3(0.2126f, 0.7152f, 0.0722f));
    return fs_ambient_minimum.rgb * saturate(1.0f - lit * fs_ambient_minimum.w);
}

/* Raises the environment's diffuse light to the ambient minimum. Where the
 * light is dimmer than the minimum, adds the part of the minimum that is
 * missing, so the light reaches the minimum's luminance but keeps its own
 * colour as much as it can. Brighter light is left as it is. */
float3 apply_ambient_minimum(float3 light)
{
    return light + ambient_fill_missing(light);
}

/* Returns the share of the ambient light that a surface keeps when it sees
 * the share `visibility` of the sky. It keeps more than `visibility`,
 * because the surfaces that hide the sky also reflect light. The fit
 * assumes that they have the same albedo as the surface. It is the
 * multi-bounce fit of Jimenez et al. 2016 ("Practical Real-Time Strategies
 * for Accurate Indirect Occlusion"). */
float3 ambient_occlusion_multi_bounce(float visibility, float3 albedo)
{
    float3 a = 2.0404f * albedo - 0.3324f;
    float3 b = -4.7951f * albedo + 0.6417f;
    float3 c = 2.7552f * albedo + 0.6903f;
    return max(visibility, ((visibility * a + b) * visibility + c) * visibility);
}

/* Cook-Torrance specular BRDF D·G·F / (4·N·L·N·V), with the N·L from
 * the rendering equation absorbed into the denominator so the
 * contribution becomes D·G·F / (4·N·V).
 *
 *   D — GGX / Trowbridge-Reitz NDF.
 *   G — Smith × Smith with Schlick-GGX (Karis k for direct lighting).
 *   F — Schlick Fresnel evaluated on V·H.
 *
 * Roughness is on a perceptual 0..1 scale; α = roughness² puts artist
 * values on a more linear lobe-sharpness curve. The ε on N·V avoids a
 * divide-by-zero at silhouettes. Caller multiplies in `spec_intensity`
 * and the light's illuminance.
 *
 * `out_G` returns the Smith-Smith G product so the caller's debug-
 * isolate path can visualise it as a grayscale grid. */
float3 cook_torrance_spec(float3 N, float3 V, float3 L,
                           PbrMaterialParams mp,
                           out float out_G)
{
    float3 H = normalize(L + V);
    float ndotl = saturate(dot(N, L));
    float ndotv = saturate(dot(N, V));
    float ndoth = saturate(dot(N, H));
    float vdoth = saturate(dot(V, H));

    float alpha  = mp.roughness * mp.roughness;
    float alpha2 = alpha * alpha;

    float d_denom = ndoth * ndoth * (alpha2 - 1.0f) + 1.0f;
    float D = alpha2 / (3.14159265f * d_denom * d_denom);

    float k   = (alpha + 1.0f) * (alpha + 1.0f) * (1.0f / 8.0f);
    float G_L = ndotl / (ndotl * (1.0f - k) + k);
    float G_V = ndotv / (ndotv * (1.0f - k) + k);
    float G   = G_L * G_V;

    float3 F = mp.F0 + (mp.F90 - mp.F0) * pow(1.0f - vdoth, 5.0f);

    out_G = G;
    return (D * G) * F / max(4.0f * ndotv, 1e-4f);
}

/* cook_torrance_spec for a local light, which runs once per light: it takes
 * the light's widened GGX alpha directly, and folds the four divisions into
 * one, as F alpha^2 N.L N.V / (pi d^2 (N.L (1-k) + k) (N.V (1-k) + k) 4 N.V). */
float3 local_light_spec(float3 N, float3 V, float3 L, float alpha, PbrMaterialParams mp)
{
    float3 H     = normalize(L + V);
    float  ndotl = saturate(dot(N, L));
    float  ndotv = saturate(dot(N, V));
    float  ndoth = saturate(dot(N, H));
    float  vdoth = saturate(dot(V, H));

    float alpha2  = alpha * alpha;
    float d_denom = ndoth * ndoth * (alpha2 - 1.0f) + 1.0f;
    float k       = (alpha + 1.0f) * (alpha + 1.0f) * (1.0f / 8.0f);
    float denom   = 3.14159265f * d_denom * d_denom * (ndotl * (1.0f - k) + k) *
                    (ndotv * (1.0f - k) + k) * max(4.0f * ndotv, 1e-4f);

    /* (1 - v.h)^5 by multiplications: DXC keeps pow for the Vulkan and
     * D3D12 drivers, which may not expand it (Metal does). */
    float  f1 = 1.0f - vdoth;
    float  f2 = f1 * f1;
    float3 F  = mp.F0 + (mp.F90 - mp.F0) * (f2 * f2 * f1);
    return F * (alpha2 * ndotl * ndotv / denom);
}

/* Diffuse illuminance per unit colour from a one-sided tube: the
 * Lambertian strip centre +- half_axis emitting along `n` (perpendicular
 * to the axis) with 1 / (2 |half_axis|) per unit length, seen from a
 * surface of normal N at `to_center` from the centre. With n perpendicular
 * to the axis, the emitter cosine along the strip is h / |L|, h the
 * surface's height in front of the strip's plane, so the integral of
 * h N.L / |L|^4 has a closed form once the strip is clipped to the
 * surface's side of its plane. The thickness keeps it finite at the strip.
 * The caller rejects surfaces behind the strip (h <= 0). `a` is the half
 * length and `inv_a` its inverse. */
float one_sided_tube_diffuse(float3 to_center, float3 half_axis, float a, float inv_a, float3 n,
                             float3 N, float source_r)
{
    float  h    = -dot(n, to_center);
    float3 u    = half_axis * inv_a;
    /* s runs along the axis from the point of its line nearest the
     * surface, where N.L = A + s B and |L|^2 = d^2 + s^2. */
    float  t0   = -dot(to_center, u);
    float3 perp = to_center + u * t0;
    float  d2   = dot(perp, perp) + source_r * source_r;
    float  A    = dot(N, perp);
    float  B    = dot(N, u);
    float  s0   = -a - t0;
    float  s1   = a - t0;
    if (B > 0.0f) {
        s0 = max(s0, -A / B);
    } else if (B < 0.0f) {
        s1 = min(s1, -A / B);
    } else if (A <= 0.0f) {
        return 0.0f;
    }
    if (s1 <= s0) {
        return 0.0f;
    }
    /* Two atan cost less than one atan2 of the difference on Apple GPUs, and
     * these divisions less than shared reciprocals. */
    float d  = sqrt(d2);
    float q0 = d2 + s0 * s0;
    float q1 = d2 + s1 * s1;
    float along = s1 / q1 - s0 / q0 + (atan(s1 / d) - atan(s0 / d)) / d;
    return 0.25f * h * inv_a * (A / d2 * along - B * (1.0f / q1 - 1.0f / q0));
}

#ifndef AERON_TUBE_SPHERE_LENGTHS
#define AERON_TUBE_SPHERE_LENGTHS 8.0f
#endif

/* Clustered punctual-light accumulator. Returns the summed diffuse
 * ILLUMINANCE x N.L (the caller applies the Lambert BRDF, albedo x
 * (1-metallic) / pi) and adds the per-light Cook-Torrance specular into
 * `spec_out` (already scaled by spec_intensity).
 *
 * Lights are physical spheres of radius color.w giving
 * win * color / max(d, color.w)^2 with Lambert diffuse, where the
 * 1-(d/r)^4 window (KHR_lights_punctual's recommended falloff) ends them at
 * their range r. Their GGX alpha widens
 * by half the sphere's angular radius (alpha + r / 2d), so a light passing
 * close to a glossy surface leaves a highlight of its size rather than a
 * pinpoint; the normalized GGX keeps the energy.
 *
 * A light with a half axis is a tube (a laser streak), shaded by
 * accumulate_tube_light: the scene orders tubes after the spheres and
 * each loop below takes them separately, so spheres pay nothing for them.
 * A tube is the segment centre +- half_axis, color.w thick, with the same
 * total intensity. The window measures from the segment. Diffuse is the
 * closed form of Lambert from a line, 2 / (|L0||L1| + L0.L1) times the
 * mean of N.L at its ends, which becomes N.L / d^2 for a short or distant
 * tube. Specular evaluates the BRDF toward the segment point nearest the
 * reflection ray (the representative point), widened by the thickness
 * as a sphere, and scales it by alpha / (alpha + half the tube's angular
 * length): the stretched highlight reflects about the energy of the
 * unstretched one.
 *
 * A two-sided tube farther than AERON_TUBE_SPHERE_LENGTHS half lengths is
 * shaded as a sphere at its centre, which costs less. Its diffuse is
 * then off by at most 1 / AERON_TUBE_SPHERE_LENGTHS^2, along the tube's
 * axis. Its highlight is round instead of a streak: the GGX alpha widens by
 * half the tube's angular half length across the view of it, so the
 * highlight keeps about the streak's size, and its energy.
 *
 * A light with a direction is one-sided: a sphere's light and highlight
 * scale by the emitter cosine toward the surface, and nothing reaches
 * surfaces behind it. A one-sided tube's diffuse is the closed form of
 * one_sided_tube_diffuse, its highlight scaled by the emitter cosine
 * toward the representative point.
 *
 * Spot lights are spheres in a range of their own, shaded by
 * accumulate_spot_light, so other spheres pay nothing for them. */
void accumulate_point_light(uint light_index, float3 N, float3 N_spec, float3 V,
                            float3 world_pos, PbrMaterialParams mp,
                            inout float3 diff, inout float3 spec_out)
{
    PbrPointLight point_light = fs_point_lights[light_index];
    float3 dv = point_light.position_range.xyz - world_pos;
    float  d2 = dot(dv, dv);
    float  q2 = d2 * point_light.position_range.w;
    if (!(q2 < 1.0f)) {
        return;
    }
    /* Skip a light that is behind the surface for both normals. It adds
     * nothing: the diffuse term and the highlight are both multiplied by a
     * clamped N.L, which is zero here. */
    if (dot(N, dv) <= 0.0f && dot(N_spec, dv) <= 0.0f) {
        return;
    }
    float  d      = sqrt(d2);
    float3 L      = dv / max(d, 1e-3f);
    float  win    = 1.0f - q2 * q2;
    float  source_r = abs(point_light.color.w);
    float  near_d = max(d, source_r);
    float3 radiance = point_light.color.rgb * (win / (near_d * near_d));
    if (point_light.color.w < 0.0f) {
        float emit = -dot(point_light.direction.xyz, L);
        if (emit <= 0.0f) {
            return;
        }
        radiance *= emit;
    }
    diff += radiance * saturate(dot(N, L));
    float alpha = saturate(mp.roughness * mp.roughness + source_r / (2.0f * near_d));
    spec_out += local_light_spec(N_spec, V, L, alpha, mp) * radiance * mp.spec_intensity;
}

/* A sphere shaded as accumulate_point_light shades it, with
 * KHR_lights_punctual's cone falloff, saturate(cos * scale + offset)^2,
 * where cos is the cosine from the spot's direction. */
void accumulate_spot_light(uint light_index, float3 N, float3 N_spec, float3 V,
                           float3 world_pos, PbrMaterialParams mp,
                           inout float3 diff, inout float3 spec_out)
{
    PbrPointLight point_light = fs_point_lights[light_index];
    float3 dv = point_light.position_range.xyz - world_pos;
    float  d2 = dot(dv, dv);
    float  q2 = d2 * point_light.position_range.w;
    if (!(q2 < 1.0f)) {
        return;
    }
    /* Skip a light that is behind the surface for both normals. It adds
     * nothing: the diffuse term and the highlight are both multiplied by a
     * clamped N.L, which is zero here. */
    if (dot(N, dv) <= 0.0f && dot(N_spec, dv) <= 0.0f) {
        return;
    }
    float  d    = sqrt(d2);
    float3 L    = dv / max(d, 1e-3f);
    float  cone = saturate(-dot(point_light.direction.xyz, L) * point_light.direction.w +
                           point_light.half_axis.x);
    if (cone <= 0.0f) {
        return;
    }
    float  win      = 1.0f - q2 * q2;
    float  source_r = point_light.color.w;
    float  near_d   = max(d, source_r);
    float3 radiance = point_light.color.rgb * (cone * cone * win / (near_d * near_d));
    diff += radiance * saturate(dot(N, L));
    float alpha = saturate(mp.roughness * mp.roughness + source_r / (2.0f * near_d));
    spec_out += local_light_spec(N_spec, V, L, alpha, mp) * radiance * mp.spec_intensity;
}

/* `R` is the view direction reflected about N_spec, the same for every
 * light. Lengths and their divisions share one rsqrt: each division
 * expands to several instructions. */
void accumulate_tube_light(uint light_index, float3 N, float3 N_spec, float3 V, float3 R,
                           float3 world_pos, PbrMaterialParams mp,
                           inout float3 diff, inout float3 spec_out)
{
    PbrPointLight point_light = fs_point_lights[light_index];
    float3 to_center = point_light.position_range.xyz - world_pos;
    float3 half_axis = point_light.half_axis.xyz;
    float  half_len  = point_light.half_axis.w;
    float  inv_len   = point_light.direction.w;
    float  half_len2 = half_len * half_len;
    /* The window measures from the segment's nearest point. */
    float3 dv = to_center + half_axis * clamp(-dot(to_center, half_axis) * (inv_len * inv_len), -1.0f, 1.0f);
    float  d2 = dot(dv, dv);
    float  q2 = d2 * point_light.position_range.w;
    if (!(q2 < 1.0f)) {
        return;
    }
    /* Skip a tube whose two ends are behind the surface for both normals.
     * Every point of the segment is then behind it too, and the diffuse
     * and the highlight both come from points of the segment, so they are
     * zero. */
    if (dot(N, to_center) + abs(dot(N, half_axis)) <= 0.0f &&
        dot(N_spec, to_center) + abs(dot(N_spec, half_axis)) <= 0.0f) {
        return;
    }
    float  win      = 1.0f - q2 * q2;
    float  source_r = abs(point_light.color.w);
    if (point_light.color.w > 0.0f && d2 > AERON_TUBE_SPHERE_LENGTHS * AERON_TUBE_SPHERE_LENGTHS * half_len2) {
        /* The centre is at least as far as the nearest point, which is far. */
        float  center_d  = sqrt(dot(to_center, to_center));
        float3 L         = to_center / center_d;
        float  near_d    = max(center_d, source_r);
        float3 radiance  = point_light.color.rgb * (win / (near_d * near_d));
        /* The part of the half axis across the direction to the tube. */
        float3 across    = half_axis - L * dot(half_axis, L);
        float  spread    = source_r + sqrt(dot(across, across));
        float  alpha     = saturate(mp.roughness * mp.roughness + spread / (2.0f * near_d));
        diff += radiance * saturate(dot(N, L));
        spec_out += local_light_spec(N_spec, V, L, alpha, mp) * radiance * mp.spec_intensity;
        return;
    }
    float3 L0       = to_center - half_axis;
    float3 L1       = to_center + half_axis;
    /* The lengths are at least 1e-3. */
    float  l0_sq    = max(dot(L0, L0), 1e-6f);
    float  l1_sq    = max(dot(L1, L1), 1e-6f);
    float  inv_l0   = rsqrt(l0_sq);
    float  inv_l1   = rsqrt(l1_sq);
    float3 radiance = point_light.color.rgb *
                      (win * 2.0f / (l0_sq * inv_l0 * l1_sq * inv_l1 + dot(L0, L1) +
                                     2.0f * source_r * source_r));
    float3 n0       = L0 * inv_l0;
    float3 n1       = L1 * inv_l1;
    bool   one_sided = point_light.color.w < 0.0f;
    float3 emit_dir  = 0.0f.xxx;
    if (one_sided) {
        emit_dir = point_light.direction.xyz;
        if (dot(emit_dir, to_center) >= 0.0f) {
            return;
        }
        diff += point_light.color.rgb *
                (win * one_sided_tube_diffuse(to_center, half_axis, half_len, inv_len, emit_dir, N, source_r));
    } else {
        diff += radiance * saturate(0.5f * dot(N, n0 + n1));
    }
    float  r_a    = dot(R, half_axis);
    float  ts     = saturate((dot(R, L0) * r_a - dot(L0, half_axis)) /
                             max(2.0f * (half_len2 - r_a * r_a), 1e-6f));
    float3 Ls     = L0 + half_axis * (2.0f * ts);
    float  ls_sq  = max(dot(Ls, Ls), 1e-6f);
    float  inv_ls = rsqrt(ls_sq);
    float3 Ls_dir = Ls * inv_ls;
    float  alpha  = saturate(mp.roughness * mp.roughness +
                             source_r / (2.0f * max(ls_sq * inv_ls, source_r)));
    float  spec_scale = alpha / saturate(alpha + 0.5f * length(n0 - n1));
    if (one_sided) {
        spec_scale *= saturate(-dot(emit_dir, Ls_dir));
    }
    spec_out += local_light_spec(N_spec, V, Ls_dir, alpha, mp) * radiance *
                (spec_scale * mp.spec_intensity);
}

#define AERON_LIGHT_KIND_SPHERE 0u
#define AERON_LIGHT_KIND_SPOT 1u
#define AERON_LIGHT_KIND_TUBE 2u

/* The lights of one kind in a fragment's range (first | last << 16) that
 * its tile's mask holds. */
void accumulate_light_range(uint range, uint mask_base, uint kind, float3 N, float3 N_spec, float3 V,
                            float3 R, float3 world_pos, PbrMaterialParams mp,
                            inout float3 diff, inout float3 spec_out)
{
    uint first = range & 0xffffu;
    uint last  = range >> 16u;
    if (first > last)
        return;
    for (uint word = first >> 5u; word <= (last >> 5u); ++word) {
        uint mask = fs_cluster_data[mask_base + word] & clustered_light_range_bits(word, first, last);
        while (mask != 0u) {
            uint light_index = (word << 5u) + firstbitlow(mask);
            mask &= mask - 1u;
            if (kind == AERON_LIGHT_KIND_TUBE)
                accumulate_tube_light(light_index, N, N_spec, V, R, world_pos, mp, diff, spec_out);
            else if (kind == AERON_LIGHT_KIND_SPOT)
                accumulate_spot_light(light_index, N, N_spec, V, world_pos, mp, diff, spec_out);
            else
                accumulate_point_light(light_index, N, N_spec, V, world_pos, mp, diff, spec_out);
        }
    }
}

float3 accumulate_point_lights(float3 N, float3 N_spec, float3 V, float3 world_pos,
                               float2 screen_position,
                               PbrMaterialParams mp,
                               inout float3 spec_out)
{
    float3 diff = float3(0.0f, 0.0f, 0.0f);
    float3 R    = reflect(-V, N_spec);
    uint3  ranges;
    uint   mask_base = clustered_light_fragment(screen_position, world_pos, ranges);
    accumulate_light_range(ranges.x, mask_base, AERON_LIGHT_KIND_SPHERE, N, N_spec, V, R, world_pos, mp, diff,
                           spec_out);
    accumulate_light_range(ranges.y, mask_base, AERON_LIGHT_KIND_SPOT, N, N_spec, V, R, world_pos, mp, diff,
                           spec_out);
    accumulate_light_range(ranges.z, mask_base, AERON_LIGHT_KIND_TUBE, N, N_spec, V, R, world_pos, mp, diff,
                           spec_out);
    return diff;
}

/* Does the same as accumulate_point_lights, for an instance that has a
 * light list (fs_light_list). It shades the near lights of the list in
 * order and doesn't look up the fragment's tile and depth bin. For those
 * lights the result is the same: a light of the list that doesn't reach the
 * fragment fails its range or cone test, exactly as it would in the cluster
 * loop. Then it shades the combined far lights (light_list.h), as lights
 * from one direction with a widened highlight.
 *
 * Two things make this fast. The list is in a uniform, so every fragment of
 * the draw reads the same indices. And each kind of light has its own loop:
 * a single loop that tests the kind of each light is slower. */
/* The light list's k-th index: two 16-bit indices in each component. */
uint light_list_index(uint k)
{
    return (fs_light_list_indices[k >> 1u] >> ((k & 1u) * 16u)) & 0xffffu;
}

float3 accumulate_listed_lights(float3 N, float3 N_spec, float3 V, float3 world_pos, PbrMaterialParams mp,
                                inout float3 spec_out)
{
    float3 diff = float3(0.0f, 0.0f, 0.0f);
    float3 R    = reflect(-V, N_spec);
    uint   k    = 0u;
    for (; k < fs_light_list.y; ++k) {
        accumulate_point_light(light_list_index(k), N, N_spec, V, world_pos, mp, diff, spec_out);
    }
    for (; k < fs_light_list.z; ++k) {
        accumulate_spot_light(light_list_index(k), N, N_spec, V, world_pos, mp, diff, spec_out);
    }
    for (; k < fs_light_list.w; ++k) {
        accumulate_tube_light(light_list_index(k), N, N_spec, V, R, world_pos, mp, diff, spec_out);
    }
    for (uint far = 0u; far < fs_light_list.x; ++far) {
        float4 direction_spread = fs_far_lights[far * 3u];
        float3 L                = direction_spread.xyz;
        diff += fs_far_lights[far * 3u + 1u].rgb * saturate(dot(N, L));
        float alpha = saturate(mp.roughness * mp.roughness + direction_spread.w);
        spec_out += local_light_spec(N_spec, V, L, alpha, mp) * fs_far_lights[far * 3u + 2u].rgb *
                    mp.spec_intensity;
    }
    return diff;
}
#endif

#endif /* AERON_SCENE_PBR_LIGHTING_INCLUDED */
