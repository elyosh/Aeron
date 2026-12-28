#include "xwau_gltf_material.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"
#include "xwau_config.h"
#include "xwau_gltf_skins.h"
#include "xwau_mat.h"
#include "xwau_skins.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

/* ===== XWAU material bake ============================================
 *
 * Reproduces, texel by texel, how the X-Wing Alliance Upgrade "effects"
 * renderer (xwa_ddraw_d3d11, PBR deferred path) shades an OPT texture, and
 * stores the result in standard glTF inputs. Like that renderer, the math
 * works on gamma-encoded values.
 *   - Illumination: an 8bpp texel is lit when its palette row 4 equals row 8
 *     and is not near-black (D3dOptCreateTextureColorLight in
 *     XwaD3dRendererHook.cpp). A 32bpp texture uses its illumination plane.
 *     The illum branch of XwaD3dPixelShader.hlsl draws these texels unlit
 *     at 1.25x their color.
 *   - Shadeless: output = lerp(lit, color, s), stored as base color
 *     color * (1 - s) plus emissive color * s. Ambient isn't baked (see
 *     xwau_gltf_material.h).
 *   - Glass (transparent, not shadeless, no illumination): a texel with
 *     alpha below 0.95 gets coverage a^2, gloss 0.93 and metallic 0. XWAU
 *     also makes it 0.8 shadeless, so that the player can see into
 *     cockpits. As emission, this would look like glowing glass, so the
 *     glass is lit instead. The material is opaque with
 *     KHR_materials_transmission and F0 0.04. Its base colour and
 *     transmission give the same blend under the tint of the spec (see the
 *     glass bake). Its roughness is XWAU_GLASS_ROUGHNESS, not 0.135 (the
 *     roughness for gloss 0.93). XWAU blended glass, so its gloss only
 *     shaped the highlights. With the spec, roughness also blurs what shows
 *     through the glass, which would make it look frosted.
 *   - Dark-texel reflectance fade (PBRAddCommon.h "blackish"): approximated
 *     by raising roughness to 1.
 *   - Metallic, Glossiness: metallic, and roughness = 1 - min(0.93, G)^2.
 * Colors are the authored ones (palette row 8, raw 32bpp). The brightness
 * setting of XWA is a display option, not a material color. */

#define XWAU_GLASS_GLOSS 0.93f
#define XWAU_GLASS_ROUGHNESS 0.05f

static float clamp01f(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

static float lerpf(float a, float b, float t) { return a + (b - a) * t; }

/* HLSL smoothstep, also valid with edge0 > edge1. */
static float smoothstepf(float edge0, float edge1, float x) {
	const float t = clamp01f((x - edge0) / (edge1 - edge0));
	return t * t * (3.0f - 2.0f * t);
}

static uint8_t unorm8(float x) { return (uint8_t)(clamp01f(x) * 255.0f + 0.5f); }

/* Metallic as the renderer decodes it. It is stored as Metallic * 0.5 in an
 * 8-bit channel and read back as Metallic, unless the stored value reaches
 * METAL_HI (0.55). In that case it reads as 0.25. */
static float xwau_metallic(float metallic) {
	const float stored = clamp01f(metallic * 0.5f);
	return stored < 0.55f ? clamp01f(stored / 0.5f) : 0.25f;
}

/* Glossiness is stored in 8 bits and capped at 0.93. Roughness is 1 - g^2. */
static float xwau_roughness(float glossiness) {
	const float g = fminf(XWAU_GLASS_GLOSS, clamp01f(glossiness));
	return 1.0f - g * g;
}

/* F0 = 0.16 * intensity^2 = 0.04 * specularColorFactor. specularFactor 1
 * keeps F90 = 1, like the Schlick term of the renderer. The renderer stores
 * Intensity in an 8-bit channel, so a value above 1 reads as 1. */
static float xwau_specular_color(float intensity) {
	const float stored = clamp01f(intensity);
	return 4.0f * stored * stored;
}

/* The linear value of a gamma-encoded value, with the sRGB curve extended
 * above 1. */
static float xwau_linear(float c) {
	c = c < 0.0f ? 0.0f : c;
	return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}

/* The largest linear value of a projectile's unlit colour: a laser's boosted
 * colour goes up to 2, and a warhead's illumination up to
 * XWAU_GLTF_ILLUM_GAIN. Its emissive image holds the linear colour divided
 * by this value, so that no channel is clipped. */
static float xwau_projectile_range(XwauGltfProjectile projectile) {
	return xwau_linear(projectile == XWAU_GLTF_LASER ? 2.0f : XWAU_GLTF_ILLUM_GAIN);
}

float XwauGltf_EmissiveStrength(const XwauGltfMaterial* xm) {
	/* A projectile's brightest possible texel gets the strength of a
	   converted stock projectile (see XwauGltfProjectile). */
	return xm->projectile ? OPT_GLTF_PROJECTILE_STRENGTH : XWAU_GLTF_ILLUM_GAIN;
}

/* The colour that XWAU's renderer gives a laser texel: its HSV saturation
 * 1.5 times and its value 2 times higher, with the renderer's conversions
 * between RGB and HSV, on gamma-encoded values. The result goes up to 2.
 * Negative values, from a saturation above 1, become 0. */
static void xwau_laser_colour(float c[3]) {
	const float epsilon = 1e-10f;
	float p[4], q[4];
	if (c[1] < c[2]) {
		p[0] = c[2], p[1] = c[1], p[2] = -1.0f, p[3] = 2.0f / 3.0f;
	} else {
		p[0] = c[1], p[1] = c[2], p[2] = 0.0f, p[3] = -1.0f / 3.0f;
	}
	if (c[0] < p[0]) {
		q[0] = p[0], q[1] = p[1], q[2] = p[3], q[3] = c[0];
	} else {
		q[0] = c[0], q[1] = p[1], q[2] = p[2], q[3] = p[0];
	}
	const float chroma = q[0] - fminf(q[3], q[1]);
	const float h = fabsf((q[3] - q[1]) / (6.0f * chroma + epsilon) + q[2]);
	const float s = chroma / (q[0] + epsilon) * 1.5f;
	const float v = q[0] * 2.0f;
	const float hue[3] = { clamp01f(fabsf(h * 6.0f - 3.0f) - 1.0f), clamp01f(2.0f - fabsf(h * 6.0f - 2.0f)),
						   clamp01f(2.0f - fabsf(h * 6.0f - 4.0f)) };
	for (int k = 0; k < 3; ++k)
		c[k] = fmaxf(0.0f, ((hue[k] - 1.0f) * s + 1.0f) * v);
}

/* 8bpp illumination: a texel is lit when row 4 (dim) equals row 8 (base)
 * and is not near-black. */
static bool xwau_palette_lit(const uint8_t* palette, uint8_t index) {
	const uint8_t* dim = palette + ((size_t)4 * OPT_PALETTE_COLORS + index) * OPT_PALETTE_BPP;
	const uint8_t* base =
		palette + ((size_t)OPT_XWA_BASE_SHADE * OPT_PALETTE_COLORS + index) * OPT_PALETTE_BPP;
	const uint16_t c4 = (uint16_t)(dim[0] | (dim[1] << 8));
	const uint16_t c8 = (uint16_t)(base[0] | (base[1] << 8));
	if (((c4 >> 11) & 0x1F) <= 8 && ((c4 >> 5) & 0x3F) <= 16 && (c4 & 0x1F) <= 8)
		return false;
	return c4 == c8;
}

void XwauGltf_BakedFree(XwauBaked* baked) {
	free(baked->base);
	free(baked->emissive);
	free(baked->metal_rough);
	free(baked->transmission);
	memset(baked, 0, sizeof *baked);
}

float XwauGltf_Unlit(const XwauGltfMaterial* xm) {
	if (xm->projectile)
		return 1.0f;
	if (xm->lit)
		return 0.0f;
	return (xm->shadeless || xm->alpha_to_bloom) ? 1.0f : 0.0f;
}

bool XwauGltf_TextureHasIllum(const opt_texture_t* t) {
	if (t->bytes_per_texel == 4)
		return t->flag_illum;
	/* The renderer creates the light texture when any stored texel, mips
	 * included, is lit. */
	for (int32_t k = 0; k < t->mip_chain_bytes; ++k)
		if (xwau_palette_lit(t->palette, t->pixels[k]))
			return true;
	return false;
}

/* Returns a copy of `n` RGBA texels, or NULL when out of memory. */
uint8_t* XwauGltf_RgbaDup(const uint8_t* rgba, size_t n) {
	uint8_t* copy = (uint8_t*)malloc(n * 4);
	if (copy)
		memcpy(copy, rgba, n * 4);
	return copy;
}

/* Returns true when the material shows the illumination of its texture. A shadeless
 * transparent texture (cockpit glass) returns before the illumination branch
 * (XwaD3dPixelShader.hlsl:80). A transparent `lit` texture is treated the
 * same way, because the `lit` override cleared its Shadeless flag. A laser
 * returns before it too, but a warhead doesn't. */
static bool xwau_has_illum(const opt_texture_t* t, const XwauGltfMaterial* xm) {
	if (xm->projectile)
		return xm->projectile == XWAU_GLTF_WARHEAD && XwauGltf_TextureHasIllum(t);
	return XwauGltf_TextureHasIllum(t) && !(t->alpha && (xm->shadeless || xm->lit));
}

static bool xwau_is_glass(const opt_texture_t* t, const XwauGltfMaterial* xm, bool has_illum) {
	return t->alpha && !xm->projectile && !xm->lit && !xm->shadeless && !xm->alpha_isnt_glass &&
		   !xm->alpha_to_bloom && !has_illum;
}

/* Only call this for a texture that has illumination. */
static uint8_t xwau_texel_illum(const opt_texture_t* t, size_t i) {
	if (t->bytes_per_texel == 4)
		return t->illum ? t->illum[i] : 0;
	return xwau_palette_lit(t->palette, t->pixels[i]) ? 0x7F : 0;
}

/* A material's `lightSource` is a hash of the source data that its baked light
 * depends on. The baked light keys contain it instead of the converted
 * textures, because the texture restoration and the GPU encoder give different
 * textures on different computers.
 *
 * Only hash values that come directly from the mod's files. Don't hash restored
 * colours or the results of powf, because they can differ between computers.
 *
 * The bakes don't read the normal map, Intensity, or the damage and detail
 * images, so they aren't hashed. light_inputs.c hashes the flipbooks. */

static void end_light_source(XXH3_state_t* state, uint64_t hash[2]) {
	const XXH128_hash_t digest = XXH3_128bits_digest(state);
	hash[0] = digest.low64;
	hash[1] = digest.high64;
}

void XwauGltf_ImageLightSource(const uint8_t* rgba, uint32_t width, uint32_t height, uint64_t hash[2]) {
	const uint32_t values[] = { LIGHT_SOURCE_VERSION, width, height };
	XXH3_state_t state;
	XXH3_128bits_reset(&state);
	XXH3_128bits_update(&state, values, sizeof values);
	if (rgba)
		XXH3_128bits_update(&state, rgba, (size_t)width * height * 4);
	end_light_source(&state, hash);
}

/* `rgba` has the decoded colours of `t`, before the restoration. When
 * XwauGltf_BakeRgba, XwauGltf_AnimBase or xwau_lava_base starts to read a new
 * value, hash it here too. */
static void texture_light_source(const opt_texture_t* t, const uint8_t* rgba, const XwauGltfMaterial* xm,
								 const XwauGltfAnim* a, uint64_t hash[2]) {
	const size_t n = (size_t)t->width * (size_t)t->height;
	const bool has_illum = xwau_has_illum(t, xm);
	const uint32_t values[] = { LIGHT_SOURCE_VERSION,
								(uint32_t)t->width,
								(uint32_t)t->height,
								t->alpha != NULL,
								has_illum,
								xwau_is_glass(t, xm, has_illum),
								XwauGltf_Unlit(xm) != 0.0f,
								(uint32_t)xm->projectile,
								a && a->anim_base,
								a && a->always_illumination,
								a && a->lava };
	const float numbers[] = { xm->metallic, xm->glossiness, xm->specular_val };
	const char* tag = xm->surface_tag ? xm->surface_tag : "";
	XXH3_state_t state;
	XXH3_128bits_reset(&state);
	XXH3_128bits_update(&state, values, sizeof values);
	XXH3_128bits_update(&state, numbers, sizeof numbers);
	XXH3_128bits_update(&state, tag, strlen(tag) + 1);
	XXH3_128bits_update(&state, rgba, n * 4);
	uint8_t illum[1024];
	for (size_t i = 0; has_illum && i < n; i += sizeof illum) {
		const size_t count = n - i < sizeof illum ? n - i : sizeof illum;
		for (size_t k = 0; k < count; ++k)
			illum[k] = xwau_texel_illum(t, i + k);
		XXH3_128bits_update(&state, illum, count);
	}
	end_light_source(&state, hash);
}

/* When `colour` is set, it receives a copy of the decoded colours before the
 * bake, or NULL when the texture has no pixels. Sets `*restored` to false
 * when the colour restoration fails. Computes `light_source` before the
 * restoration. */
static bool xwau_bake_texture(const opt_texture_t* t, int base_shade, const OptGltfRestore* restore,
							  const XwauGltfMaterial* xm, const XwauGltfAnim* anim, XwauBaked* out,
							  uint8_t** colour, uint64_t light_source[2], bool* restored) {
	memset(out, 0, sizeof *out);
	*restored = true;
	if (colour)
		*colour = NULL;
	uint8_t* rgba = OptGltf_DecodeTexture(t, base_shade);
	if (!rgba)
		return true; /* no pixels: the caller emits the missing-image material */
	texture_light_source(t, rgba, xm, anim, light_source);
	if (!OptGltf_RestoreTexture(restore, t, rgba)) {
		free(rgba);
		*restored = false;
		return false;
	}
	if (colour) {
		*colour = XwauGltf_RgbaDup(rgba, (size_t)t->width * (size_t)t->height);
		if (!*colour) {
			free(rgba);
			return false;
		}
	}
	return XwauGltf_BakeRgba(t, xm, rgba, out);
}

static float srgb_to_linear(float c) {
	c = clamp01f(c);
	return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}

static float linear_to_srgb(float c) {
	c = clamp01f(c);
	return c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

/* Sets the base colour of a material with illumination flipbooks
 * (XwauGltfAnim.anim_base) to `*colour`, the colours before the bake. The
 * frames are applied over this base. XWAU shows these colours, lit, where
 * a frame turns off the glow of the texture. Because the base keeps them,
 * the glowing texels also receive the light of the scene when no frame
 * plays. With an `always` flipbook, the material has no emission of its
 * own, because the frames are its glow. Frees `*colour`. */
void XwauGltf_AnimBase(uint8_t** colour, uint32_t w, uint32_t h, const XwauGltfAnim* a, XwauBaked* baked) {
	if (!a || !*colour || !baked->base)
		return;
	const size_t n = (size_t)w * h;
	for (size_t i = 0; i < n; ++i)
		for (int k = 0; k < 3; ++k)
			baked->base[i * 4 + k] = (*colour)[i * 4 + k];
	if (a->always_illumination) {
		free(baked->emissive);
		baked->emissive = NULL;
	}
	free(*colour);
	*colour = NULL;
}

/* Bakes `rgba`, the decoded colors of texture `t`. The function takes
 * ownership of `rgba` and bakes it in place into out->base. `t` gives the
 * alpha, the illumination and the format. If you change the results, raise
 * LIGHT_SOURCE_VERSION. */
bool XwauGltf_BakeRgba(const opt_texture_t* t, const XwauGltfMaterial* xm, uint8_t* rgba, XwauBaked* out) {
	memset(out, 0, sizeof *out);
	out->base = rgba;
	const size_t n = (size_t)t->width * (size_t)t->height;
	const bool transparent = t->alpha != NULL;
	const bool has_illum = xwau_has_illum(t, xm);
	const bool glass = xwau_is_glass(t, xm, has_illum);
	const float metallic = xm->projectile ? 0.0f : xwau_metallic(xm->metallic);
	const float roughness = xm->projectile ? 1.0f : xwau_roughness(xm->glossiness);
	const float glass_rough = XWAU_GLASS_ROUGHNESS;
	const float shadeless = XwauGltf_Unlit(xm);

	out->transparent = transparent;
	out->emissive = (uint8_t*)malloc(n * 4);
	out->metal_rough = (uint8_t*)malloc(n * 4);
	if (!out->emissive || !out->metal_rough) {
		XwauGltf_BakedFree(out);
		return false;
	}
	bool any_emissive = false, any_glass = false, uniform = true;
	float first_rough = 0.0f, first_metal = 0.0f;
	for (size_t i = 0; i < n; ++i) {
		uint8_t* px = &out->base[i * 4];
		float c[3] = { px[0] / 255.0f, px[1] / 255.0f, px[2] / 255.0f };
		if (xm->projectile == XWAU_GLTF_LASER)
			xwau_laser_colour(c);
		const float a = px[3] / 255.0f;

		const uint8_t illum = has_illum ? xwau_texel_illum(t, i) : 0;
		const float v = fmaxf(c[0], fmaxf(c[1], c[2]));
		const float w = illum ? (transparent ? 1.0f : smoothstepf(0.75f, 0.85f, v)) *
									smoothstepf(0.2f, 0.9f, 5.0f * illum / 255.0f)
							  : 0.0f;
		const float gl = glass ? 1.0f - smoothstepf(0.95f, 1.0f, a) : 0.0f;
		const float s = lerpf(shadeless * (1.0f - gl), 1.0f, w);

		const float luma =
			0.299f * c[0] * c[0] + 0.587f * c[1] * c[1] + 0.114f * c[2] * c[2]; /* on the decoded color */
		const float blackish = smoothstepf(0.1f, 0.0f, fmaxf(luma, xm->specular_val));
		const float rough = lerpf(lerpf(roughness, 1.0f, blackish), glass_rough, gl);
		const float metal = metallic * (1.0f - fmaxf(gl, w));

		/* A projectile is fully unlit. Its emission is the light each texel
		   gives, in linear values (xwau_projectile_range): for a transparent
		   texture, the colour multiplied by the alpha twice, because with the
		   alpha applied once, the faint edges of a strong emission stay too
		   bright. The renderer adds this light without multiplying it by
		   alpha again. Mip levels then average the light itself, so a far
		   bolt keeps the colour of its core. */
		uint8_t* e = &out->emissive[i * 4];
		for (int k = 0; k < 3; ++k) {
			const float glow = c[k] * (1.0f + (XWAU_GLTF_ILLUM_GAIN - 1.0f) * w) * s;
			e[k] = xm->projectile ? unorm8(linear_to_srgb(xwau_linear(glow) * (transparent ? a * a : 1.0f) /
														  xwau_projectile_range(xm->projectile)))
								  : unorm8(glow / XWAU_GLTF_ILLUM_GAIN);
			px[k] = unorm8(c[k] * (1.0f - s));
		}
		e[3] = 255;
		px[3] = transparent ? unorm8(glass ? lerpf(a * a, a, 1.0f - gl) : a) : 255;
		any_emissive |= s > 0.0f;
		any_glass |= gl > 0.0f;

		uint8_t* mr = &out->metal_rough[i * 4];
		mr[0] = 255;
		mr[1] = unorm8(rough);
		mr[2] = unorm8(metal);
		mr[3] = 255;
		if (i == 0) {
			first_rough = rough;
			first_metal = metal;
		} else if (uniform && (mr[1] != out->metal_rough[1] || mr[2] != out->metal_rough[2])) {
			uniform = false;
		}
	}
	if (!any_emissive) {
		free(out->emissive);
		out->emissive = NULL;
	}
	out->metallic = first_metal;
	out->roughness = first_rough;
	if (uniform) {
		free(out->metal_rough);
		out->metal_rough = NULL;
	}
	/* A projectile has no specular, so only its emission shows. */
	out->specular_color = xm->projectile ? 0.0f : xwau_specular_color(xm->intensity);
	if (glass && any_glass) {
		/* Glass uses KHR_materials_transmission. It is an opaque, thin
		 * material whose base colour B tints the light it transmits, with
		 * the dielectric F0 0.04 of real glass. XWAU used reflectance 1
		 * (F0 0.16), but its glass was mostly drawn unlit. XWAU blends the
		 * colour C over the background with the coverage c from the bake:
		 * bg·(1 - c) + C·c. Here B = (1 - c) + c·C (linear), and the
		 * transmission is T = (1 - c) / Y(B). The spec formula
		 * bg·T·B + (1 - T)·B then gives both terms back for neutral glass.
		 * For tinted glass, it gives back the luminance of the background,
		 * because the runtime tints by Y(B), the Rec. 709 luminance. */
		out->transmission = (uint8_t*)malloc(n * 4);
		if (!out->transmission) {
			XwauGltf_BakedFree(out);
			return false;
		}
		for (size_t i = 0; i < n; ++i) {
			uint8_t* px = &out->base[i * 4];
			const float c = px[3] / 255.0f;
			uint8_t clear = 0;
			if (px[3] < 255) {
				float colour[3];
				for (int k = 0; k < 3; ++k)
					colour[k] = srgb_to_linear(px[k] / 255.0f);
				const float tint =
					(1.0f - c) + c * (0.2126f * colour[0] + 0.7152f * colour[1] + 0.0722f * colour[2]);
				clear = unorm8((1.0f - c) / tint);
				for (int k = 0; k < 3; ++k)
					px[k] = unorm8(linear_to_srgb((1.0f - c) + c * colour[k]));
			}
			out->transmission[i * 4 + 0] = out->transmission[i * 4 + 1] = out->transmission[i * 4 + 2] =
				clear;
			out->transmission[i * 4 + 3] = 255;
			px[3] = 255;
		}
		out->specular_color = 1.0f;
	}
	return true;
}

/* Bakes NMIntensity into a normal map. XWAU blends
 * N = lerp(N_vertex, N_mapped, k) in tangent space, which gives
 * n' = normalize(lerp((0,0,1), n, k)). The output is RGB encoded as 0..1,
 * with A = 255. */
static uint8_t* xwau_bake_normal(const OptGltfImageView* map, float k) {
	const size_t n = (size_t)map->width * (size_t)map->height;
	uint8_t* out = (uint8_t*)malloc(n * 4);
	if (!out)
		return NULL;
	for (size_t i = 0; i < n; ++i) {
		const uint8_t* s = &map->rgba[i * 4];
		double v[3] = { s[0] / 127.5 - 1.0, s[1] / 127.5 - 1.0, s[2] / 127.5 - 1.0 };
		double len = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
		double nv[3] = { 0.0, 0.0, 1.0 };
		if (len > 1e-6) {
			const double b[3] = { k * v[0] / len, k * v[1] / len, (1.0 - k) + k * v[2] / len };
			const double bl = sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
			if (bl > 1e-6) {
				for (int c = 0; c < 3; ++c)
					nv[c] = b[c] / bl;
			}
		}
		for (int c = 0; c < 3; ++c)
			out[i * 4 + c] = unorm8((float)(nv[c] * 0.5 + 0.5));
		out[i * 4 + 3] = 255;
	}
	return out;
}

/* ===== The materials ================================================== */

struct XwauGltfBakeState {
	XwauBaked* baked;  /* per texture */
	uint8_t** normals; /* per texture: the normal map it bakes, or NULL */
	char** strings;    /* image names and files */
	size_t string_count;
	XwauGltfSkins* skins;
};

/* Prints `format` into a new string that `s` keeps. Returns NULL when out of
 * memory. */
static const char* keep(struct XwauGltfBakeState* s, const char* format, ...) {
	char text[512];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof text, format, args);
	va_end(args);
	char* copy = StrDup(text);
	char** slot = copy ? ARRAY_PUSH(s->strings, s->string_count) : NULL;
	if (!slot) {
		free(copy);
		return NULL;
	}
	return *slot = copy;
}

/* Sets image `kind` of texture `i`, named Tex<i>_<kind> and written to
 * <basename>_Tex<i>_<kind>.png. */
static bool texture_image(struct XwauGltfBakeState* s, const char* basename, int32_t i, const char* kind,
						  uint8_t* rgba, const opt_texture_t* t, OptGltfImage* out) {
	out->view = (OptGltfImageView) { rgba, (uint32_t)t->width, (uint32_t)t->height };
	out->name = keep(s, "Tex%02d_%s", (int)i, kind);
	out->file = keep(s, "%s_Tex%02d_%s.png", basename, (int)i, kind);
	return out->name && out->file;
}

/* Makes a lava texture's bake black, opaque and non-reflective, without
 * emission of its own: its frames are its glow. The material's base colour
 * factor is 0 (texture_material). */
static void xwau_lava_base(XwauBaked* baked) {
	free(baked->emissive);
	free(baked->metal_rough);
	free(baked->transmission);
	baked->emissive = NULL;
	baked->metal_rough = NULL;
	baked->transmission = NULL;
	baked->metallic = 0.0f;
	baked->roughness = 1.0f;
	baked->specular_color = 0.0f;
	baked->transparent = false;
}

/* Builds the given material of texture `i` from its bake. */
static bool texture_material(struct XwauGltfBakeState* s, const opt_file_t* opt, const char* basename,
							 int32_t i, const XwauGltfMaterial* materials, const int32_t* normal_owner,
							 const XwauGltfAnim* anims, OptGltfMaterial* m) {
	const opt_texture_t* t = &opt->textures[i];
	const XwauBaked* baked = &s->baked[i];
	if (!baked->base)
		return true; /* no pixels: use the stock material */
	/* XWAU materials are keyed by texture name, so keep that name. */
	m->name = t->name[0] ? t->name : NULL;
	m->base.view = (OptGltfImageView) { baked->base, (uint32_t)t->width, (uint32_t)t->height };
	m->alpha_from_base = baked->transparent;
	m->base_color[0] = m->base_color[1] = m->base_color[2] = 1.0f;
	bool ok = true;
	if (baked->emissive) {
		ok &= texture_image(s, basename, i, "emissive", baked->emissive, t, &m->emissive);
		m->emissive_factor[0] = m->emissive_factor[1] = m->emissive_factor[2] = 1.0f;
		m->emissive_strength = XwauGltf_EmissiveStrength(&materials[i]);
	}
	if (baked->metal_rough) {
		ok &= texture_image(s, basename, i, "mr", baked->metal_rough, t, &m->metallic_roughness);
		m->metallic = m->roughness = 1.0f;
	} else {
		m->metallic = baked->metallic;
		m->roughness = baked->roughness;
	}
	if (baked->transmission)
		ok &= texture_image(s, basename, i, "transmission", baked->transmission, t, &m->transmission);
	const int32_t owner = normal_owner[i];
	if (owner >= 0) {
		const XwauGltfMaterial* o = &materials[owner];
		m->normal.view = (OptGltfImageView) { s->normals[owner], o->normal_map.width, o->normal_map.height };
		m->normal.name = keep(s, "Tex%02d_normal", (int)owner);
		m->normal.file =
			keep(s, "%s_nm_%s_k%d.png", basename, o->normal_map_name ? o->normal_map_name : "map",
				 (int)lroundf(o->nm_intensity * 1000.0f));
		ok &= m->normal.name && m->normal.file;
	}
	m->specular = true;
	m->specular_color = baked->specular_color;
	if (anims && anims[i].lava)
		m->base_color[0] = m->base_color[1] = m->base_color[2] = 0.0f;
	m->json = anims ? anims[i].json : NULL;
	m->tangents = anims && anims[i].normal_detail;
	m->tags[0] = materials[i].surface_tag;
	/* XWAU's hook_d3dinfos_textures drops the light maps of a disabled craft.
	 * Without Ambient, the emission of a material that isn't unlit comes only
	 * from its illumination, its illumination frames and its skins'
	 * illumination. Those materials get the illumination tag, which the
	 * craft's `surfaces` rule turns dark (xwau_craft.c). A Shadeless material keeps its
	 * emission, as in XWAU. */
	if (XwauGltf_Unlit(&materials[i]) == 0.0f && (baked->emissive || (anims && anims[i].anim_base)))
		m->tags[1] = XWAU_ILLUMINATION_TAG;
	return ok;
}

bool XwauGltf_Bake(const opt_file_t* opt, const char* basename, const XwauGltfMaterial* materials,
				   const XwauGltfMaterial* untextured, const XwauGltfAnim* anims,
				   const OptGltfScreen* screens, const struct XwauSkins* skins, const OptGltfRestore* restore,
				   XwauGltfMaterials* out) {
	memset(out, 0, sizeof *out);
	const size_t count = opt->texture_count ? (size_t)opt->texture_count : 1;
	struct XwauGltfBakeState* s = (struct XwauGltfBakeState*)calloc(1, sizeof *s);
	int32_t* owner = (int32_t*)malloc(count * sizeof *owner);
	out->state = s;
	out->textures = (OptGltfMaterial*)calloc(count, sizeof *out->textures);
	if (s) {
		s->baked = (XwauBaked*)calloc(count, sizeof *s->baked);
		s->normals = (uint8_t**)calloc(count, sizeof *s->normals);
	}
	bool ok = s && owner && out->textures && s->baked && s->normals;
	if (!ok)
		Report(NULL, "out of memory (xwau)");

	/* Bake each texture. Also find the first texture with the same normal
	 * map source and NMIntensity. That texture bakes the shared normal
	 * map. */
	const int base_shade = opt_palette_base_shade(opt);
	for (int32_t i = 0; ok && i < opt->texture_count; ++i) {
		const opt_texture_t* t = &opt->textures[i];
		const XwauGltfAnim* a = anims ? &anims[i] : NULL;
		uint8_t* colour = NULL;
		bool restored = true;
		if (!xwau_bake_texture(t, base_shade, restore, &materials[i], a, &s->baked[i],
							   a && a->anim_base ? &colour : NULL, out->textures[i].light_source,
							   &restored)) {
			if (restored)
				Report(NULL, "out of memory (xwau bake)");
			else
				Report(basename, "the colors of texture %s couldn't be restored", t->name);
			ok = false;
			break;
		}
		XwauGltf_AnimBase(&colour, (uint32_t)t->width, (uint32_t)t->height, a, &s->baked[i]);
		free(colour);
		if (!s->baked[i].base)
			Report(basename, "texture %s has no pixels, so it gets the material of a missing image", t->name);
		if (a && a->lava)
			xwau_lava_base(&s->baked[i]);
		owner[i] = -1;
		if (!materials[i].normal_map.rgba || !s->baked[i].base)
			continue;
		owner[i] = i;
		for (int32_t j = 0; j < i; ++j) {
			if (owner[j] == j && materials[j].normal_map.rgba == materials[i].normal_map.rgba &&
				materials[j].nm_intensity == materials[i].nm_intensity) {
				owner[i] = j;
				break;
			}
		}
	}
	for (int32_t i = 0; ok && i < opt->texture_count; ++i) {
		if (owner[i] != i)
			continue;
		if (!(s->normals[i] = xwau_bake_normal(&materials[i].normal_map, materials[i].nm_intensity))) {
			Report(NULL, "out of memory (xwau normal)");
			ok = false;
		}
	}
	for (int32_t i = 0; ok && i < opt->texture_count; ++i)
		ok = texture_material(s, opt, basename, i, materials, owner, anims, &out->textures[i]);

	/* Untextured faces are grey, split by the unlit weight of the material. */
	const float unlit = XwauGltf_Unlit(untextured);
	for (int channel = 0; ok && channel < 3; ++channel) {
		const float grey = 0.6f;
		out->untextured.base_color[channel] = grey * (1.0f - unlit);
		out->untextured.emissive_factor[channel] =
			grey * unlit /
			(untextured->projectile ? xwau_projectile_range(untextured->projectile) : XWAU_GLTF_ILLUM_GAIN);
	}
	out->untextured.emissive_strength = unlit > 0.0f ? XwauGltf_EmissiveStrength(untextured) : 0.0f;
	out->untextured.metallic = untextured->projectile ? 0.0f : xwau_metallic(untextured->metallic);
	out->untextured.roughness = untextured->projectile ? 1.0f : xwau_roughness(untextured->glossiness);
	out->untextured.specular = true;
	out->untextured.tags[0] = untextured->surface_tag;
	out->untextured.specular_color =
		untextured->projectile ? 0.0f : xwau_specular_color(untextured->intensity);

	if (ok && skins && skins->skins.variant_count) {
		s->skins = XwauGltfSkins_Build(opt, basename, &skins->skins, (const char* const*)skins->skin_names,
									   screens, base_shade, materials, anims, s->baked);
		ok = s->skins != NULL;
		if (ok)
			out->variants = *XwauGltfSkins_Variants(s->skins);
		for (int32_t i = 0; ok && i < opt->texture_count; ++i) {
			out->textures[i].skins = XwauGltfSkins_Layers(s->skins, i, &out->textures[i].skin_count);
			if (out->textures[i].skin_count && XwauGltf_Unlit(&materials[i]) == 0.0f)
				out->textures[i].tags[1] = XWAU_ILLUMINATION_TAG;
		}
	}
	free(owner);
	if (!ok)
		XwauGltf_Free(out, opt->texture_count);
	return ok;
}

void XwauGltf_ReportSkins(const XwauGltfMaterials* materials, const char* basename) {
	if (materials->state && materials->state->skins)
		XwauGltfSkins_Report(materials->state->skins, basename);
}

void XwauGltf_Free(XwauGltfMaterials* materials, int32_t texture_count) {
	struct XwauGltfBakeState* s = materials->state;
	if (s) {
		for (int32_t i = 0; s->baked && i < texture_count; ++i)
			XwauGltf_BakedFree(&s->baked[i]);
		free(s->baked);
		for (int32_t i = 0; s->normals && i < texture_count; ++i)
			free(s->normals[i]);
		free(s->normals);
		for (size_t i = 0; i < s->string_count; ++i)
			free(s->strings[i]);
		free(s->strings);
		XwauGltfSkins_Free(s->skins);
		free(s);
	}
	free(materials->textures);
	memset(materials, 0, sizeof *materials);
}
