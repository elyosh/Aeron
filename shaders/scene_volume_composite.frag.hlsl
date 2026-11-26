/*
 * Blends the volume effects (src/scene/volume_effect.c) over the scene,
 * right after the opaque meshes: the march's image (premultiplied alpha, at
 * a reduced resolution) scaled up with bilinear filtering, then the asset's
 * colour treatment, as it was fitted on the explosion over black:
 *   - a brightness curve: the luminance's log mapped through grade_x to
 *     grade_y (natural logs), with a slope of 1 past the ends;
 *   - a saturation factor, from the graded luminance's log and the colour's
 *     saturation (max - min) / max: per band of luminance, a curve over
 *     saturation; between bands, linear;
 *   - times `exposure`, which puts the fitted look's values in the scene's.
 * Drawn with the scene's full-screen vertex shader.
 */

Texture2D<float4> g_march : register(t0, space2);
SamplerState g_march_sampler : register(s0, space2);

#define GRADE_POINTS 32 /* at most */
#define SAT_BANDS 12
#define SAT_POINTS 64 /* bands times points per band, at most */

/* VolumeCompositeUniforms in volume_effect.c. Arrays of scalars are packed
 * four to a float4. */
cbuffer Composite : register(b0, space3)
{
	float4 grade_x[GRADE_POINTS / 4];
	float4 grade_y[GRADE_POINTS / 4];
	/* the bands' luminance logs */
	float4 sat_lum[SAT_BANDS / 4];
	/* per band, counts.z saturations and their factors */
	float4 sat_x[SAT_POINTS / 4];
	float4 sat_k[SAT_POINTS / 4];
	/* xyz the luminance weights, w the exposure */
	float4 weights;
	/* x the brightness curve's points, y the bands, z the points per band;
	 * w 1 to apply the colour treatment, 0 to blend the march's colour as it
	 * is */
	float4 counts;
	/* xy the viewport's uv to the march target's, which is rounded up to
	 * whole blocks of pixels */
	float4 uv_scale;
};

float gx(int i) { return grade_x[i >> 2][i & 3]; }
float gy(int i) { return grade_y[i >> 2][i & 3]; }
float band_lum(int i) { return sat_lum[i >> 2][i & 3]; }
float sx(int i) { return sat_x[i >> 2][i & 3]; }
float sk(int i) { return sat_k[i >> 2][i & 3]; }

/* The brightness curve at log luminance x (numpy's interp, slope 1 past the
 * ends). */
float grade_log(float x)
{
	int n = (int)counts.x;
	float x0 = gx(0), xn = gx(n - 1);
	if (x <= x0)
		return gy(0) + (x - x0);
	if (x >= xn)
		return gy(n - 1) + (x - xn);
	for (int i = 1; i < GRADE_POINTS; ++i) {
		if (i >= n)
			break;
		float xa = gx(i - 1), xb = gx(i);
		if (x <= xb) {
			float f = (x - xa) / max(xb - xa, 1e-9);
			return lerp(gy(i - 1), gy(i), f);
		}
	}
	return gy(n - 1);
}

/* Band b's factor at saturation s (numpy's interp, clamped at the ends). */
float band_factor(int b, float s)
{
	int m = (int)counts.z;
	int first = b * m;
	if (s <= sx(first))
		return sk(first);
	for (int i = 1; i < 16; ++i) {
		if (i >= m)
			break;
		float xa = sx(first + i - 1), xb = sx(first + i);
		if (s <= xb) {
			float f = (s - xa) / max(xb - xa, 1e-9);
			return lerp(sk(first + i - 1), sk(first + i), f);
		}
	}
	return sk(first + m - 1);
}

/* The saturation factor at log luminance lg and saturation s. */
float saturation_factor(float lg, float s)
{
	int n = (int)counts.y;
	/* the band position: numpy's interp of lg over the bands' logs, clamped */
	float pos = 0.0;
	if (lg >= band_lum(n - 1))
		pos = n - 1;
	else if (lg > band_lum(0)) {
		for (int i = 1; i < SAT_BANDS; ++i) {
			if (i >= n)
				break;
			float xa = band_lum(i - 1), xb = band_lum(i);
			if (lg <= xb) {
				pos = (i - 1) + (lg - xa) / max(xb - xa, 1e-9);
				break;
			}
		}
	}
	int i0 = clamp((int)floor(pos), 0, n - 1);
	int i1 = min(i0 + 1, n - 1);
	float f = pos - i0;
	return lerp(band_factor(i0, s), band_factor(i1, s), f);
}

float3 colour_treatment(float3 rgb)
{
	float3 w = weights.xyz;
	float lum = max(dot(rgb, w), 1e-6);
	rgb *= exp(grade_log(log(lum))) / lum;
	float lum2 = dot(rgb, w);
	float mx = max(rgb.r, max(rgb.g, rgb.b)), mn = min(rgb.r, min(rgb.g, rgb.b));
	float s = (mx - mn) / max(mx, 1e-6);
	float k = saturation_factor(log(max(lum2, 1e-6)), s);
	float3 d = rgb - lum2;
	float3 out_rgb = lum2 + k * d;
	if (min(out_rgb.r, min(out_rgb.g, out_rgb.b)) < 0.0) {
		/* less saturation, so no channel goes below 0 */
		float m = 1e30;
		[unroll] for (int c = 0; c < 3; ++c)
			if (d[c] < 0.0)
				m = min(m, lum2 / max(-d[c], 1e-9));
		out_rgb = lum2 + min(k, m * 0.999) * d;
	}
	return out_rgb;
}

struct PSIn
{
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
};

float4 main(PSIn input) : SV_Target0
{
	float4 c = g_march.SampleLevel(g_march_sampler, input.uv * uv_scale.xy, 0);
	if (c.a <= 0.0 && max(c.r, max(c.g, c.b)) <= 0.0)
		discard;
	float3 rgb = counts.w > 0.5 ? colour_treatment(max(c.rgb, 0.0)) : c.rgb;
	return float4(rgb * weights.w, c.a);
}
