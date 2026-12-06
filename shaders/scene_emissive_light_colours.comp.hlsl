/* The emissive light's colour pass (emissive_light.c). It computes the
 * colour of each emitter for this frame, and the lightmap pass multiplies
 * the baked light by it. It runs as one group, with one thread per emitter.
 * It also finds the emitters whose colour changed since its last run, so
 * that the lightmap pass only updates the tiles that they reach. The colours
 * follow what the PBR shader draws:
 * - a static emitter gets the emissive scale;
 * - a lamp group gets the light in its material's frame table for the
 *   frame that plays;
 * - a screen gets the mean of the light that it shows at its colour points.
 * An emitter gives no light while its tag groups are dark or hidden, or
 * while its optional part is hidden. Holograms aren't emitters. */

#define AERON_PBR_SCREEN_SPACE space0
#define AERON_PBR_SCREEN_GRAPHICS_TEXTURE_REGISTER t2
#define AERON_PBR_SCREEN_GRAPHICS_SAMPLER_REGISTER s2
#define AERON_PBR_SCREEN_TEXT_TEXTURE_REGISTER t3
#define AERON_PBR_SCREEN_TEXT_SAMPLER_REGISTER s3
#define AERON_PBR_SCREEN_RECT_REGISTER t8
#define AERON_PBR_SCREEN_FRAME_REGISTER t9

#include "srgb.hlsli"
#include "scene_pbr_atlas_sample.hlsli"
#include "scene_pbr_material.hlsli"
#include "scene_pbr_screen.hlsli"

/* Emitter kinds and flags, as in aeron/asset/flight_emissive_light.h. */
static const uint EMITTER_STATIC = 0u;
static const uint EMITTER_LAMP_GROUP = 1u;
static const uint EMITTER_SCREEN = 2u;
static const uint NO_PART = 0xFFu;
static const uint ROW_COLOUR_FRAME = 0x1u;

cbuffer EmissiveLightColours : register(b0, space2)
{
    float4 anim_time; /* x: animation time (seconds), y: effect page size (texels), z: 1 when flipbooks play */
    uint4  state;     /* x: state mask, y: dark tag groups, z: hidden tag groups, w: shown optional parts */
    float4 emission;  /* x: emissive scale, y: image radiance, as the PBR shader's fs_emission */
    uint4  counts;    /* x: emitters, y: the first record row in g_tables */
    float4 onsets[8]; /* state onsets (seconds), 4 per float4 */
};

Texture2DArray g_base_color : register(t0, space0);
SamplerState g_base_sampler : register(s0, space0);
Texture2DArray g_effect_layer : register(t1, space0);
SamplerState g_effect_layer_sampler : register(s1, space0);
/* Two per emitter (AeronEmissiveLightSet.emitters), then the colour
 * points. */
StructuredBuffer<uint4> g_emitters : register(t4, space0);
/* The frame tables, then the table row of each animation record. */
StructuredBuffer<uint> g_tables : register(t5, space0);
StructuredBuffer<GltfMaterial> g_materials : register(t6, space0);
StructuredBuffer<uint4> g_anim_records : register(t7, space0);
/* rgb: the colour, w: 0. It holds the colours of the last run until this
 * one writes them. */
RWStructuredBuffer<float4> g_colours : register(u0, space1);
/* 8 words: bit e is set when emitter e's colour changed. */
RWStructuredBuffer<uint> g_changed : register(u1, space1);

groupshared uint s_changed[8];

#define AERON_ANIM_RECORD(i) g_anim_records[i]
#define AERON_ANIM_ONSET(s) onsets[(s) >> 2u][(s) & 3u]
#include "material_anim.hlsli"
#include "material_anim_frame.hlsli"

/* Returns the row of animation record `record` in its material's frame
 * table. */
uint record_row(uint record)
{
    return g_tables[counts.y + record];
}

/* Returns the light of a lamp group, read from row `row` of its frame
 * table. A row past the end of the table, such as
 * AERON_FLIGHT_EMISSIVE_LIGHT_NONE, falls back to row 0, the static
 * emission. Colour frames are images, so their rows are multiplied by the
 * image radiance. */
float3 table_light(uint4 a, uint4 b, uint row)
{
    if (row >= b.z)
        row = 0u;
    uint word = a.w + row * b.x;
    float3 rgb = asfloat(uint3(g_tables[word + b.y], g_tables[word + b.y + 1u], g_tables[word + b.y + 2u]));
    return (g_tables[word] & ROW_COLOUR_FRAME) != 0u ? rgb * emission.y : rgb;
}

/* Returns the colour of a lamp group. The frame that gives the light is
 * picked as in the PBR shader: the playing illumination frame if there is
 * one, else the playing colour frame of a flipbook drawn partly unlit,
 * else the static emission. */
float3 lamp_colour(uint4 a, uint4 b)
{
    uint4 anim  = g_materials[a.y].anim;
    uint  row   = 0u;
    uint  next  = 0u;
    float blend = 0.0f;
    if (anim_time.z != 0.0f && anim.y != 0u) {
        uint  colour_book, colour_next, lit_book, lit_next;
        float colour_blend, lit_blend;
        uint colour = material_anim_layer_frame(anim, AERON_ANIM_LAYER_COLOUR, state.x, anim_time.x, colour_book,
                                                colour_next, colour_blend);
        uint lit = material_anim_layer_frame(anim, AERON_ANIM_LAYER_ILLUMINATION, state.x, anim_time.x, lit_book,
                                             lit_next, lit_blend);
        uint unlit = colour != 0u ? (g_anim_records[colour_book].x >> AERON_ANIM_FLIPBOOK_UNLIT_SHIFT) & 0xFFu : 0u;
        if (lit != 0u) {
            row   = record_row(lit);
            next  = record_row(lit_next);
            blend = lit_blend;
        } else if (unlit != 0u) {
            row   = record_row(colour);
            next  = record_row(colour_next);
            blend = colour_blend;
        }
    }
    float3 light = table_light(a, b, row);
    if (blend > 0.0f)
        light = lerp(light, table_light(a, b, next), blend);
    return light * emission.x;
}

/* Samples the image of colour frame record `record` at `uv`. */
float4 colour_frame(uint record, float2 uv)
{
    uint4 frame = g_anim_records[record];
    float4 rect = float4(frame.y & 0xFFFFu, frame.y >> 16, frame.z & 0xFFFFu, frame.z >> 16) / anim_time.y;
    return atlas_sample_level(g_effect_layer, g_effect_layer_sampler, uv, rect, frame.x & 0xFFFu, 0.0f);
}

/* Returns the colour of a screen: the mean of the light that its material
 * shows at the emitter's colour points, weighted by their power. The light
 * is computed as in the PBR shader:
 * - an opaque screen shows its display where the cover is open;
 * - a transparent screen shows its cover and display, with an alpha that
 *   grows with the display's brightness. The static emitters already hold
 *   the cover's own glow.
 * A playing colour frame covers the display. */
float3 screen_colour(uint4 a, uint4 b)
{
    GltfMaterial m = g_materials[a.y];
    ScreenFrame  f = screen_load_frame();
    bool transparent = (m.screen_flags & SCREEN_TRANSPARENT) != 0u;
    if (transparent && (f.flags & SCREEN_FRAME_HIDE_TRANSPARENT) != 0u &&
        (m.screen_flags & SCREEN_ALWAYS_VISIBLE) == 0u)
        return float3(0.0f, 0.0f, 0.0f);
    bool  cover = (m.screen_flags & SCREEN_COVER) != 0u;
    bool  base  = m.base_rect.z > 0.0f && m.base_rect.w > 0.0f;
    uint  frame = 0u;
    uint  next  = 0u;
    float blend = 0.0f;
    if (anim_time.z != 0.0f && m.anim.y != 0u) {
        uint book;
        frame = material_anim_layer_frame(m.anim, AERON_ANIM_LAYER_COLOUR, state.x, anim_time.x, book, next,
                                          blend);
    }
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    [loop]
    for (uint k = 0u; k < b.x; ++k) {
        float4 p = asfloat(g_emitters[a.w + k]);
        float3 screen = screen_evaluate(m, p.xy, f);
        float4 albedo = base ? atlas_sample_level(g_base_color, g_base_sampler, p.xy, m.base_rect,
                                                  m.atlas[GLTF_ATLAS_BASE] & 0xFFFu, 0.0f)
                             : float4(1.0f, 1.0f, 1.0f, 1.0f);
        float  open    = cover ? 1.0f - albedo.a : 1.0f;
        bool   surface = cover;
        float3 c       = albedo.rgb * m.base_color_factor.rgb;
        if (frame != 0u) {
            float4 shown = colour_frame(frame, p.xy);
            if (blend > 0.0f)
                shown = lerp(shown, colour_frame(next, p.xy), blend);
            c       = lerp(c, shown.rgb, shown.a);
            surface = true;
            open    = cover ? open * (1.0f - shown.a) : 0.0f;
        }
        float3 light = screen * (open * emission.y);
        if (transparent) {
            float3 image = (surface ? c : float3(0.0f, 0.0f, 0.0f)) + screen * open;
            float  luma  = dot(AeronLinearToSrgb(saturate(image)), float3(0.333f, 0.333f, 0.333f));
            light = image * (emission.y * saturate(4.0f * luma));
        }
        sum += p.z * light;
    }
    return sum * (asfloat(b.y) * emission.x);
}

/* The colour of emitter e. */
float3 emitter_colour(uint e)
{
    uint4 a    = g_emitters[2u * e];
    uint4 b    = g_emitters[2u * e + 1u];
    uint  kind = a.x & 0xFFu;
    uint  part = (a.x >> 16) & 0xFFu;
    float3 c   = float3(0.0f, 0.0f, 0.0f);
    bool shown = part == NO_PART || ((state.w >> part) & 1u) != 0u;
    if (shown && (a.z & (state.y | state.z)) == 0u) {
        if (kind == EMITTER_STATIC)
            c = emission.xxx;
        else if (kind == EMITTER_LAMP_GROUP)
            c = lamp_colour(a, b);
        else if (kind == EMITTER_SCREEN)
            c = screen_colour(a, b);
    }
    return c;
}

/* 256 threads: AERON_FLIGHT_EMISSIVE_LIGHT_MAX_EMITTERS. */
[numthreads(256, 1, 1)]
void main(uint e : SV_GroupIndex)
{
    if (e < 8u)
        s_changed[e] = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (e < counts.x) {
        float3 c = emitter_colour(e);
        if (any(c != g_colours[e].rgb))
            InterlockedOr(s_changed[e >> 5], 1u << (e & 31u));
        g_colours[e] = float4(c, 0.0f);
    }
    GroupMemoryBarrierWithGroupSync();
    if (e < 8u)
        g_changed[e] = s_changed[e];
}
