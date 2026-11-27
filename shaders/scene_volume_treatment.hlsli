/*
 * An asset's colour treatment (src/scene/volume_effect.c), applied by the
 * march to each explosion's colour before it is blended with the others,
 * as it was fitted on the explosion over black:
 *   - a brightness curve: the luminance's log mapped through grade_x to
 *     grade_y (natural logs), with a slope of 1 past the ends;
 *   - a saturation factor, from the graded luminance's log and the colour's
 *     saturation (max - min) / max: per band of luminance, a curve over
 *     saturation; between bands, linear;
 *   - then times `exposure` (weights.w), which puts the fitted look's
 *     values in the scene's.
 */
#ifndef SCENE_VOLUME_TREATMENT_HLSLI
#define SCENE_VOLUME_TREATMENT_HLSLI

#define GRADE_POINTS 32 /* at most */
#define SAT_BANDS 12
#define SAT_POINTS 64 /* bands times points per band, at most */

/* VolumeTreatmentUniforms in volume_effect.c, the asset's. Arrays of
 * scalars are packed four to a float4. */
/* in a fragment shader's uniform space, unless the includer sets another
 * (a compute shader's is space2) */
#ifndef VOLUME_TREATMENT_SPACE
#define VOLUME_TREATMENT_SPACE space3
#endif
cbuffer Treatment : register(b1, VOLUME_TREATMENT_SPACE)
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
	 * w 1 to apply the colour treatment, 0 to keep the march's colour */
	float4 counts;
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

/* The treated colour, in the scene's values. */
float3 volume_treated(float3 rgb)
{
	return (counts.w > 0.5 ? colour_treatment(max(rgb, 0.0)) : rgb) * weights.w;
}

#endif
