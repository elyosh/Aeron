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

/* `weights` xyz the luminance weights, w what multiplies the result (the
 * exposure times the brightness); `range` the grade's log luminance at its
 * first and last values, then the saturation table's; `on` 0 to only
 * multiply. */
float3 treatment_from_tables(float3 rgb, Texture2D<float> grade, SamplerState grade_sampler, Texture2D<float> saturation,
                             SamplerState saturation_sampler, float4 weights, float4 range, float on)
{
	if (on < 0.5)
		return rgb * weights.w;
	rgb = max(rgb, 0.0);
	float lum = max(dot(rgb, weights.xyz), 1e-6);
	float x = log(lum);
	float t = saturate((x - range.x) / (range.y - range.x));
	/* a slope of 1 past the ends */
	float g = grade.SampleLevel(grade_sampler, float2((t * (TREATMENT_GRADE_SIZE - 1.0) + 0.5) / TREATMENT_GRADE_SIZE, 0.5), 0.0) +
	          (x - clamp(x, range.x, range.y));
	rgb *= exp(g) / lum;
	float lum2 = dot(rgb, weights.xyz);
	float mx = max(rgb.r, max(rgb.g, rgb.b)), mn = min(rgb.r, min(rgb.g, rgb.b));
	float s = (mx - mn) / max(mx, 1e-6);
	float v = saturate((log(max(lum2, 1e-6)) - range.z) / (range.w - range.z));
	float2 uv = (float2(s, v) * (TREATMENT_SAT_SIZE - 1.0) + 0.5) / TREATMENT_SAT_SIZE;
	float k = saturation.SampleLevel(saturation_sampler, uv, 0.0);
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
	return out_rgb * weights.w;
}

#endif
