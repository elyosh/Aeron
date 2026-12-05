/*
 * Motion-blur reconstruct — velocity-weighted gather (McGuire-style),
 * shared by both tiers.
 *
 * For each pixel we adaptively gather samples of color_rt along a
 * "gather" velocity and weight each tap by a cone of the TAP's own
 * velocity magnitude: a tap only contributes if its object moves enough
 * to have swept over this pixel. The crucial consequence is that
 * off-streak background taps (≈ zero velocity) get ~zero weight, so a
 * bright coherent feature (a laser bolt) keeps its brightness instead of
 * being box-averaged into the dark background — it still crosses the
 * bloom threshold.
 *
 * The tiers differ in the gather velocity source (t2):
 *   Low  — velocity_rt itself (the pixel's own velocity). Keeps moving
 *          features bright; cannot streak onto static background.
 *   High — the NeighborMax velocity (dominant motion in the tile
 *          neighbourhood), so a static pixel next to a fast object
 *          gathers along that object's motion and the object streaks
 *          onto the background.
 *
 * Where this pixel moves much less than the gathered motion (a still
 * cockpit strut beside a passing bolt), taps are also classified by depth
 * against it (McGuire 2012): a tap in front streaks over it by its own
 * motion, but one behind contributes only by this pixel's own motion, so
 * the strut does not take the streak of what passes behind it. Pixels
 * moving with their surroundings (and Low, which gathers along each
 * pixel's own motion) keep the plain weighting and skip the depth reads.
 * The sky has nothing behind it, so it skips them too.
 *
 * On High, a pixel whose own motion differs from the NeighborMax motion
 * (the sky around a ship that crosses it while the camera turns) gets two
 * gathers, as in Jimenez 2014 (Call of Duty: Advanced Warfare). With one
 * gather, its background would be blurred along the ship's motion instead
 * of its own, which swirls the sky's streaks in a block of tiles around
 * the ship.
 *   - Background: taps along the pixel's own motion, over its own blur
 *     length, weighted as above. This is the blur the pixel would get
 *     with nothing else nearby.
 *   - Foreground: taps along the NeighborMax motion, as with one gather,
 *     but only taps that move differently from the pixel and aren't
 *     behind it. Their colour goes over the background by coverage.
 * The background taps have the same spacing as the foreground taps, so
 * the split adds taps in proportion to the pixel's own blur length, and
 * none for a still pixel.
 *
 * Most of the screen usually moves as one (the sky as the camera turns).
 * There, NeighborMax's spread (t2's z: how far any motion in the
 * neighbourhood can be from the gather motion) is small, every tap moves
 * like the pixel, and the gather weighs taps by the pixel's motion instead
 * of reading each tap's velocity. That halves its texture reads.
 *
 * Inputs:
 *   t0 color_rt, t1 velocity_rt (per-tap), t2 gather velocity, t3 noise,
 *   t4 scene depth (reverse-Z, render resolution; sampled by UV).
 * Velocity textures store UV displacement; lengths use output pixels.
 * FSR's motion (direct_velocity, direct_gather) is at render resolution
 * and negated; the host binds a point sampler for it, which picks the
 * texel under each output pixel without per-tap integer arithmetic.
 * All inputs have one mip level; explicit LOD retains the sampler filtering
 * without requesting implicit derivatives inside the adaptive gather loops.
 */

cbuffer MbReconstructUniforms : register(b0, space3)
{
    float shutter_scale;
    float tap_count;
    float max_length_pixels;
    uint low_quality;
    float2 output_size;
    float2 _pad1;
    uint2 _pad2;
    uint direct_velocity;
    uint direct_gather;
};

Texture2D    g_color   : register(t0, space2);
SamplerState g_color_s : register(s0, space2);
Texture2D    g_velocity: register(t1, space2);
SamplerState g_vel_s   : register(s1, space2);
Texture2D    g_gather  : register(t2, space2);
SamplerState g_gath_s  : register(s2, space2);
Texture2D    g_noise   : register(t3, space2);
SamplerState g_noise_s : register(s3, space2);
Texture2D    g_depth   : register(t4, space2);
SamplerState g_depth_s : register(s4, space2);

struct VSOut
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

/* How much a sample at `dist` is covered by motion of length `vlen`
 * (both in pixels). 1 at the centre, ramping to 0 at the motion's reach. */
static float cone(float dist, float vlen)
{
    return saturate(1.0f - dist / max(vlen, 1e-5f));
}

static float2 load_velocity(float2 uv)
{
    float2 v = g_velocity.SampleLevel(g_vel_s, uv, 0.0f).rg;
    return direct_velocity != 0u ? -v : v;
}

/* xy: the gather motion. z, on High only: how far any motion in the tile
 * neighbourhood can be from it, in output pixels. */
static float3 load_gather(float2 uv)
{
    float3 g = g_gather.SampleLevel(g_gath_s, uv, 0.0f).rgb;
    return direct_gather != 0u ? float3(-g.xy, g.z) : g;
}

/* Relative depth band over which a tap goes from in front of the pixel to
 * behind it, so surfaces at nearly the same depth do not flicker. */
#define MB_SOFT_DEPTH 0.05f

/* How far behind the pixel a tap lies, 0 (in front or level) to 1. Depth is
 * reverse-Z with view depth near/depth, so the depth ratio is the inverse
 * view-depth ratio; the sky (depth 0) lies behind everything. */
static float behind(float pixel_depth, float tap_depth)
{
    if (tap_depth <= 0.0f)
        return pixel_depth > 0.0f ? 1.0f : 0.0f;
    return saturate((pixel_depth / tap_depth - 1.0f) / MB_SOFT_DEPTH);
}

/* How much motion `a` differs from motion `b`, 0 (the same) to 1. Both are
 * in output pixels, clamped to the blur length, with their lengths. A
 * difference under a quarter of the longer motion counts as the same, so
 * the sky's slowly changing motion across the screen stays one motion; a
 * difference over half of it counts fully. */
static float motion_differs(float2 a, float alen, float2 b, float blen)
{
    float longer = max(max(alen, blen), 1.0f);
    return saturate(4.0f * length(a - b) / longer - 1.0f);
}

/* Scale a motion in output pixels down to the blur length. */
static float2 clamp_motion(float2 v_px, float vlen_raw, float vlen)
{
    return vlen < vlen_raw ? v_px * (vlen / vlen_raw) : v_px;
}

struct MbPixel
{
    float2 uv;
    float  depth;   /* reverse-Z; only read for depth-aware gathers */
    float2 v_px;    /* own motion in output pixels, clamped */
    float  vlen;    /* its length */
};

/* Keep the sampling and weighting identical for full groups and the tail.
 * `depth_aware` and `foreground` are literals at every call, so each gather
 * loop compiles without a per-tap branch.
 *
 * A foreground tap only counts when it moves differently from the pixel and
 * isn't behind it: the pixel's own motion and what lies behind it belong to
 * the background gather. */
static void accumulate_tap(MbPixel px, float2 dir, float dir_len, float t, bool depth_aware, bool foreground,
                           inout float3 mov, inout float wsum)
{
    float2 suv = px.uv + dir * t;
    float2 vt_px = load_velocity(suv) * shutter_scale * output_size;
    float vtlen_raw = length(vt_px);
    float vtlen = min(vtlen_raw, max_length_pixels);
    float dist = abs(t) * dir_len;
    float w = cone(dist, vtlen);
    if (depth_aware) {
        float back = behind(px.depth, g_depth.SampleLevel(g_depth_s, suv, 0.0f).r);
        w = lerp(w, foreground ? 0.0f : cone(dist, px.vlen), back);
    }
    if (foreground)
        w *= motion_differs(clamp_motion(vt_px, vtlen_raw, vtlen), vtlen, px.v_px, px.vlen);
    mov += g_color.SampleLevel(g_color_s, suv, 0.0f).rgb * w;
    wsum += w;
}

/* Gather N taps along `dir` (UV displacement, `dir_len` output pixels long),
 * centred on the pixel. Call with a constant group size, depth_aware and
 * foreground so each path unrolls at compile time. Complete groups expose
 * independent fetches; the tail keeps every adaptive tap. */
static void gather_samples(MbPixel px, float2 dir, float dir_len, float jitter, int N, int group_size,
                           bool depth_aware, bool foreground, inout float3 mov, inout float wsum)
{
    int full_taps = N - N % group_size;
    [loop] for (int base = 0; base < full_taps; base += group_size) {
        [unroll] for (int tap = 0; tap < group_size; ++tap) {
            int k = base + tap;
            float  t   = ((float)k + jitter) / (float)N - 0.5f;
            accumulate_tap(px, dir, dir_len, t, depth_aware, foreground, mov, wsum);
        }
    }
    [loop] for (int k = full_taps; k < N; ++k) {
        float  t   = ((float)k + jitter) / (float)N - 0.5f;
        accumulate_tap(px, dir, dir_len, t, depth_aware, foreground, mov, wsum);
    }
}

/* A neighbourhood whose motions all lie within this fraction of the gather
 * length, or within MB_UNIFORM_MIN_SPREAD pixels, moves as one. Within it,
 * the motion lengths that set the tap weights differ by at most twice that,
 * and the split's test (a quarter of the longer motion) never passes. */
#define MB_UNIFORM_SPREAD     0.2f
#define MB_UNIFORM_MIN_SPREAD 0.5f

/* The gather of a neighbourhood that moves as one: each tap moves like the
 * pixel, so its weight only depends on its distance, and only its colour
 * is read. Four-tap groups keep more reads in flight. */
static void gather_uniform(float2 uv, float2 dir, float dir_len, float vlen, float jitter, int N,
                           inout float3 mov, inout float wsum)
{
    int full_taps = N - N % 4;
    [loop] for (int base = 0; base < full_taps; base += 4) {
        [unroll] for (int tap = 0; tap < 4; ++tap) {
            float t = ((float)(base + tap) + jitter) / (float)N - 0.5f;
            float w = cone(abs(t) * dir_len, vlen);
            mov += g_color.SampleLevel(g_color_s, uv + dir * t, 0.0f).rgb * w;
            wsum += w;
        }
    }
    [loop] for (int k = full_taps; k < N; ++k) {
        float t = ((float)k + jitter) / (float)N - 0.5f;
        float w = cone(abs(t) * dir_len, vlen);
        mov += g_color.SampleLevel(g_color_s, uv + dir * t, 0.0f).rgb * w;
        wsum += w;
    }
}

/* Composite gathered colour OVER `under` by coverage, so a streak fades
 * into what lies under it instead of ending as a hard-edged block. A pixel
 * only sees moving samples across about half the gather (one side), so
 * coverage is normalised by N/2: a fully swept interior reaches 1
 * (opaque), a trail edge tapers. */
static float3 composite(float3 under, float3 mov, float wsum, int N)
{
    if (wsum < 1e-4f)
        return under;                           /* nothing moving reached here */
    return lerp(under, mov / wsum, saturate(wsum / (0.5f * (float)N)));
}

float4 main(VSOut i) : SV_Target0
{
    float3 center = g_color.SampleLevel(g_color_s, i.uv, 0.0f).rgb;

    float3 gather = load_gather(i.uv) * shutter_scale;
    float2 vg     = gather.xy;
    float  vglen  = length(vg * output_size);
    float  spread = gather.z;
    if (vglen > max_length_pixels) {
        float scale = max_length_pixels / vglen;
        vg *= scale;
        spread *= scale;
        vglen = max_length_pixels;
    }
    if (vglen < 1e-3f)
        return float4(center, 1.0f);            /* no motion here */

    float jitter = g_noise.SampleLevel(g_noise_s, frac(i.position.xy * 0.25f), 0.0f).r
                 * 0.5f + 0.5f;

    /* The host supplies resolution-scaled limits and High's budget floor.
     * Adapt to streak length and round up, retaining at least four samples. */
    int N = max(4, (int)ceil(tap_count * (vglen / max_length_pixels)));

    /* Gather the MOVING contribution: each tap is weighted by whether its
     * OWN motion reaches this pixel (background taps ≈ 0). `wsum` is the
     * accumulated coverage — how much moving geometry swept over this
     * pixel during the shutter. A trail pixel near a silhouette hits many
     * source taps (high coverage); further out it hits fewer (low coverage).
     * Low uses four-tap groups for its smaller sample budget. */
    float3 mov  = 0.0f.xxx;   /* moving-geometry colour (weighted) */
    float  wsum = 0.0f;       /* weight that fed `mov` (for its average) */
    MbPixel px;
    px.uv = i.uv;
    px.depth = 0.0f;
    if (low_quality != 0u) {
        px.v_px = 0.0f.xx;
        px.vlen = 0.0f;
        gather_samples(px, vg, vglen, jitter, N, 4, false, false, mov, wsum);
        return float4(composite(center, mov, wsum, N), 1.0f);
    }

    float2 vc_px     = load_velocity(i.uv) * shutter_scale * output_size;
    float  vclen_raw = length(vc_px);
    px.vlen = min(vclen_raw, max_length_pixels);
    px.v_px = clamp_motion(vc_px, vclen_raw, px.vlen);

    /* Where everything in the neighbourhood moves the same way, every tap
     * moves like this pixel: weigh the taps by its motion and skip their
     * velocity reads. Such a pixel never splits or needs depth. */
    if (spread <= max(MB_UNIFORM_SPREAD * vglen, MB_UNIFORM_MIN_SPREAD)) {
        gather_uniform(i.uv, vg, vglen, px.vlen, jitter, N, mov, wsum);
        return float4(composite(center, mov, wsum, N), 1.0f);
    }

    /* Only a pixel in front of something can have taps behind it, so the
     * sky (depth 0) skips the depth reads: behind() is 0 for all its taps. */
    bool depth_aware = false;
    if (px.vlen < 0.5f * vglen) {
        px.depth = g_depth.SampleLevel(g_depth_s, i.uv, 0.0f).r;
        depth_aware = px.depth > 0.0f;
    }

    /* High gathers in pairs. A pixel that moves with the NeighborMax motion
     * gathers along it alone, as above. */
    if (motion_differs(vg * output_size, vglen, px.v_px, px.vlen) <= 0.0f) {
        if (depth_aware)
            gather_samples(px, vg, vglen, jitter, N, 2, true, false, mov, wsum);
        else
            gather_samples(px, vg, vglen, jitter, N, 2, false, false, mov, wsum);
        return float4(composite(center, mov, wsum, N), 1.0f);
    }

    /* Split: first blur the pixel's background along its own motion, with
     * taps at the foreground's spacing. A still pixel keeps its colour. */
    float3 under = center;
    if (px.vlen >= 0.5f) {
        float2 vc  = px.v_px / output_size;
        int    Nc  = clamp((int)ceil((float)N * px.vlen / vglen), 2, N);
        float3 bg  = 0.0f.xxx;
        float  bgw = 0.0f;
        if (depth_aware)
            gather_samples(px, vc, px.vlen, jitter, Nc, 2, true, false, bg, bgw);
        else
            gather_samples(px, vc, px.vlen, jitter, Nc, 2, false, false, bg, bgw);
        under = composite(center, bg, bgw, Nc);
    }

    /* Then streak what moves differently over it, along the NeighborMax
     * motion. */
    if (depth_aware)
        gather_samples(px, vg, vglen, jitter, N, 2, true, true, mov, wsum);
    else
        gather_samples(px, vg, vglen, jitter, N, 2, false, true, mov, wsum);
    return float4(composite(under, mov, wsum, N), 1.0f);
}
