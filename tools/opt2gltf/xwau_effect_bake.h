#ifndef AERON_XWAU_EFFECT_BAKE_H
#define AERON_XWAU_EFFECT_BAKE_H

/*
 * Bakes XWAU animation frames into effect library images. The source is a
 * decoded DAT image with sRGB-encoded R, G, B and linear A, and rows in file
 * order. `tint` and `alpha_mode` come from the sequence. Each kind is computed
 * in linear light and stored sRGB-encoded, with linear alpha.
 *
 *   illumination  layer:    RGB layer_rgb = L'·a·(1 − s), A k = (1 − a)(1 − s)
 *                 emissive: RGB L'·a·s, A 255
 *   colour        layer:    RGB the tinted colour, A its coverage
 *   multiply      layer:    RGB the damage factor m, A m.r (linear, for gloss,
 *                           metallic and specular)
 *   energy        emissive: RGB rgb·a, A 255
 *   mark          layer:    RGB premultiplied rgb·a, A a
 *   detail        layer:    the image as it is (a greeble's colour)
 *   detail_normal layer:    the image as it is (a greeble's tangent-space
 *                           normal, R, G, B as 0..1, +Y toward the first row)
 *
 * L' and s are computed as in PixelShaderAnim.hlsl, on the tinted sRGB values.
 * L' = saturate(1.25·L) is the gain on the HSV value.
 * s = smoothstep(0.75, 0.85, V)·smoothstep(0.45, 0.55, a), where V = max(L).
 * With alpha mode 1, a = V.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum XwauFxKind {
	XWAU_FX_ILLUMINATION = 0,
	XWAU_FX_COLOUR,
	XWAU_FX_MULTIPLY,
	XWAU_FX_ENERGY,
	XWAU_FX_MARK,
	XWAU_FX_DETAIL,
	XWAU_FX_DETAIL_NORMAL,
} XwauFxKind;

/* Returns the kind name used in library keys ("illumination", ...), or NULL
 * if `kind` is invalid. */
const char* XwauFx_KindName(XwauFxKind kind);

/* Whether `kind` writes the layer and the emissive image. */
bool XwauFx_HasLayer(XwauFxKind kind);
bool XwauFx_HasEmissive(XwauFxKind kind);

/* Bakes `n` texels of `src` (RGBA). `layer` and `emissive` receive n RGBA
 * texels each when the kind writes them (otherwise they may be NULL). If you
 * change the results, raise LIGHT_SOURCE_VERSION (xwau_gltf_material.h). */
void XwauFx_Bake(XwauFxKind kind, const uint8_t* src, size_t n, const float tint[3], int alpha_mode,
				 uint8_t* layer, uint8_t* emissive);

/* Writes the library key of an image. The key is "G-I:kind", followed by ":a1"
 * for alpha mode 1 and by ":t<r>_<g>_<b>" for a tint other than white. Each
 * tint component is written with the fewest digits, from 6 up (as %g), that
 * read back as the same float. */
void XwauFx_Key(char* out, size_t cap, int group, int image, XwauFxKind kind, const float tint[3],
				int alpha_mode);

/* The inverse of XwauFx_Key. Returns false when `key` is not exactly what
 * XwauFx_Key writes. */
bool XwauFx_ParseKey(const char* key, int* group, int* image, XwauFxKind* kind, float tint[3],
					 int* alpha_mode);

/* Converts an sRGB value in [0, 1] to linear. */
float XwauFx_ToLinear(float srgb);

#endif /* AERON_XWAU_EFFECT_BAKE_H */
