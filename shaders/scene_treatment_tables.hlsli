/*
 * An explosion asset's colour treatment (scene_volume_treatment.hlsli) read
 * from two tables instead of its curves (colour_treatment.c,
 * AeronColourTreatment_MakeTables): the brightness curve over the
 * luminance's log, and the saturation factor over the graded luminance's log
 * and the saturation. The tables are sampled at their values' centres, so
 * between values they're linear, as the curves are between their points.
 */
#ifndef SCENE_TREATMENT_TABLES_HLSLI
#define SCENE_TREATMENT_TABLES_HLSLI

#define TREATMENT_GRADE_SIZE 256.0
#define TREATMENT_SAT_SIZE 64.0

/* The helpers below are the treatment's steps, so that tables in a texture
 * or in a layer of a texture array give the same result. `weights` xyz the
 * luminance weights, w what multiplies the result (the exposure times the
 * brightness); `range` the grade's log luminance at its first and last
 * values, then the saturation table's. */

/* Where the grade table is read for `rgb`: its u, and the luminance and its log. */
float treatment_grade_u(float3 rgb, float4 weights, float4 range, out float lum, out float x)
{
	lum = max(dot(rgb, weights.xyz), 1e-6);
	x = log(lum);
	float t = saturate((x - range.x) / (range.y - range.x));
	return (t * (TREATMENT_GRADE_SIZE - 1.0) + 0.5) / TREATMENT_GRADE_SIZE;
}

/* `rgb` at the graded luminance, from the grade table's value `grade` (a slope of 1 past the ends). */
float3 treatment_graded(float3 rgb, float lum, float x, float grade, float4 range)
{
	float g = grade + (x - clamp(x, range.x, range.y));
	return rgb * (exp(g) / lum);
}

/* Where the saturation table is read for the graded `rgb`. */
float2 treatment_saturation_uv(float3 rgb, float4 weights, float4 range)
{
	float lum2 = dot(rgb, weights.xyz);
	float mx = max(rgb.r, max(rgb.g, rgb.b)), mn = min(rgb.r, min(rgb.g, rgb.b));
	float s = (mx - mn) / max(mx, 1e-6);
	float v = saturate((log(max(lum2, 1e-6)) - range.z) / (range.w - range.z));
	return (float2(s, v) * (TREATMENT_SAT_SIZE - 1.0) + 0.5) / TREATMENT_SAT_SIZE;
}

/* The graded `rgb` with the saturation factor `k` from the table, and less saturation where a channel would go
 * below 0. */
float3 treatment_saturated(float3 rgb, float4 weights, float k)
{
	float lum2 = dot(rgb, weights.xyz);
	float3 d = rgb - lum2;
	float3 out_rgb = lum2 + k * d;
	if (min(out_rgb.r, min(out_rgb.g, out_rgb.b)) < 0.0) {
		float m = 1e30;
		[unroll] for (int c = 0; c < 3; ++c)
			if (d[c] < 0.0)
				m = min(m, lum2 / max(-d[c], 1e-9));
		out_rgb = lum2 + min(k, m * 0.999) * d;
	}
	return out_rgb;
}

/* `on` 0 to only multiply. */
float3 treatment_from_tables(float3 rgb, Texture2D<float> grade, SamplerState grade_sampler, Texture2D<float> saturation,
                             SamplerState saturation_sampler, float4 weights, float4 range, float on)
{
	if (on < 0.5)
		return rgb * weights.w;
	rgb = max(rgb, 0.0);
	float lum, x;
	float u = treatment_grade_u(rgb, weights, range, lum, x);
	rgb = treatment_graded(rgb, lum, x, grade.SampleLevel(grade_sampler, float2(u, 0.5), 0.0), range);
	float k = saturation.SampleLevel(saturation_sampler, treatment_saturation_uv(rgb, weights, range), 0.0);
	return treatment_saturated(rgb, weights, k) * weights.w;
}

/* The same, with the tables in layer `layer` of two texture arrays. */
float3 treatment_from_table_arrays(float3 rgb, Texture2DArray<float> grade, SamplerState grade_sampler,
                                   Texture2DArray<float> saturation, SamplerState saturation_sampler, float layer,
                                   float4 weights, float4 range, float on)
{
	if (on < 0.5)
		return rgb * weights.w;
	rgb = max(rgb, 0.0);
	float lum, x;
	float u = treatment_grade_u(rgb, weights, range, lum, x);
	rgb = treatment_graded(rgb, lum, x, grade.SampleLevel(grade_sampler, float3(u, 0.5, layer), 0.0), range);
	float2 uv = treatment_saturation_uv(rgb, weights, range);
	float k = saturation.SampleLevel(saturation_sampler, float3(uv, layer), 0.0);
	return treatment_saturated(rgb, weights, k) * weights.w;
}

#endif
