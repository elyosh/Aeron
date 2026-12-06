#include "colour_treatment.h"

#include "aeron/log.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

static const AeronConfigNode* node_at(const AeronConfigNode* n, const char* key) {
	return n ? AeronConfigNode_MapGet(n, key) : NULL;
}

/* A list of numbers into out (at most max); the count, or -1. */
static int node_floats(const AeronConfigNode* n, float* out, int max) {
	if (!n || AeronConfigNode_Type(n) != AERON_CONFIG_SEQUENCE)
		return -1;
	const int count = (int)AeronConfigNode_SequenceCount(n);
	if (count > max)
		return -1;
	for (int i = 0; i < count; ++i)
		out[i] = (float)AeronConfigNode_Float(AeronConfigNode_SequenceGet(n, (size_t)i), 0.0);
	return count;
}

int AeronColourTreatment_Read(AeronColourTreatment* t, const AeronConfigNode* node, const char* path,
							  const char* log) {
	memset(t, 0, sizeof *t);
	t->exposure = 1.0f;
	if (!node)
		return 0;
	const AeronConfigNode* lg = node_at(node, "luminance_grade");
	const AeronConfigNode* sg = node_at(node, "saturation_grade");
	const AeronConfigNode* ex = node_at(node, "exposure");
	t->exposure = ex ? (float)AeronConfigNode_Float(ex, 1.0) : 1.0f;
	t->grade_count = node_floats(node_at(lg, "log_in"), t->grade_x, GRADE_POINTS);
	const int out_count = node_floats(node_at(lg, "log_out"), t->grade_y, GRADE_POINTS);
	t->band_count = node_floats(node_at(sg, "log_lum_centres"), t->sat_lum, SAT_BANDS);
	const AeronConfigNode* xs = node_at(sg, "sat_centres");
	const AeronConfigNode* ks = node_at(sg, "factors");
	const int wc = node_floats(node_at(sg, "luminance_weights"), t->weights, 3);
	if (t->grade_count < 2 || out_count != t->grade_count || t->band_count < 1 || wc != 3 || !xs || !ks ||
		(int)AeronConfigNode_SequenceCount(xs) != t->band_count ||
		(int)AeronConfigNode_SequenceCount(ks) != t->band_count) {
		Aeron_LogWarn(log, "%s: the colour treatment is incomplete; the explosion is drawn without it", path);
		return 0;
	}
	t->band_points = 0;
	for (int b = 0; b < t->band_count; ++b) {
		float x[16], k[16];
		const int nx = node_floats(AeronConfigNode_SequenceGet(xs, (size_t)b), x, 16);
		const int nk = node_floats(AeronConfigNode_SequenceGet(ks, (size_t)b), k, 16);
		if (nx < 1 || nx != nk || (b && nx != t->band_points) || t->band_count * nx > SAT_POINTS) {
			Aeron_LogWarn(
				log,
				"%s: the saturation grade doesn't fit; the explosion is drawn without the colour treatment",
				path);
			return 0;
		}
		t->band_points = nx;
		memcpy(t->sat_x + b * nx, x, sizeof(float) * (size_t)nx);
		memcpy(t->sat_k + b * nx, k, sizeof(float) * (size_t)nx);
	}
	const AeronConfigNode* ramp = node_at(node_at(node, "agx"), "highlight_ramp");
	if (ramp && AeronConfigNode_Bool(ramp, 0))
		Aeron_LogWarn(log, "%s: the colour treatment was fitted with AgX's highlight ramp on", path);
	t->on = 1;
	return 1;
}

void AeronColourTreatment_GPU(const AeronColourTreatment* t, float brightness, AeronColourTreatmentGPU* out) {
	memset(out, 0, sizeof *out);
	out->weights[3] = brightness;
	if (!t || !t->on)
		return;
	memcpy(out->grade_x, t->grade_x, sizeof out->grade_x);
	memcpy(out->grade_y, t->grade_y, sizeof out->grade_y);
	memcpy(out->sat_lum, t->sat_lum, sizeof out->sat_lum);
	memcpy(out->sat_x, t->sat_x, sizeof out->sat_x);
	memcpy(out->sat_k, t->sat_k, sizeof out->sat_k);
	out->weights[0] = t->weights[0], out->weights[1] = t->weights[1], out->weights[2] = t->weights[2];
	out->weights[3] = t->exposure * brightness;
	out->counts[0] = (float)t->grade_count, out->counts[1] = (float)t->band_count,
	out->counts[2] = (float)t->band_points;
	out->counts[3] = 1.0f;
}

float AeronColourTreatment_Exposure(const AeronColourTreatment* t) { return t && t->on ? t->exposure : 1.0f; }

/* ---- the tables: the treatment's curves as scene_volume_treatment.hlsli reads them ---- */

/* The brightness curve at log luminance x (numpy's interp, slope 1 past the ends). */
static float grade_log(const AeronColourTreatment* t, float x) {
	const int n = t->grade_count;
	if (x <= t->grade_x[0])
		return t->grade_y[0] + (x - t->grade_x[0]);
	if (x >= t->grade_x[n - 1])
		return t->grade_y[n - 1] + (x - t->grade_x[n - 1]);
	for (int i = 1; i < n; ++i)
		if (x <= t->grade_x[i]) {
			const float f = (x - t->grade_x[i - 1]) / fmaxf(t->grade_x[i] - t->grade_x[i - 1], 1e-9f);
			return t->grade_y[i - 1] + f * (t->grade_y[i] - t->grade_y[i - 1]);
		}
	return t->grade_y[n - 1];
}

/* Band b's factor at saturation s (numpy's interp, clamped at the ends). */
static float band_factor(const AeronColourTreatment* t, int b, float s) {
	const int m = t->band_points;
	const float* x = t->sat_x + b * m;
	const float* k = t->sat_k + b * m;
	if (s <= x[0])
		return k[0];
	for (int i = 1; i < m; ++i)
		if (s <= x[i]) {
			const float f = (s - x[i - 1]) / fmaxf(x[i] - x[i - 1], 1e-9f);
			return k[i - 1] + f * (k[i] - k[i - 1]);
		}
	return k[m - 1];
}

/* The saturation factor at log luminance lg and saturation s. */
static float saturation_factor(const AeronColourTreatment* t, float lg, float s) {
	const int n = t->band_count;
	float pos = 0.0f;
	if (lg >= t->sat_lum[n - 1])
		pos = (float)(n - 1);
	else if (lg > t->sat_lum[0])
		for (int i = 1; i < n; ++i)
			if (lg <= t->sat_lum[i]) {
				pos = (float)(i - 1) +
					  (lg - t->sat_lum[i - 1]) / fmaxf(t->sat_lum[i] - t->sat_lum[i - 1], 1e-9f);
				break;
			}
	const int i0 = pos < 0.0f ? 0 : (int)pos > n - 1 ? n - 1 : (int)pos;
	const int i1 = i0 + 1 < n ? i0 + 1 : n - 1;
	const float f = pos - (float)i0;
	return band_factor(t, i0, s) + f * (band_factor(t, i1, s) - band_factor(t, i0, s));
}

static uint16_t to_half(float v) {
	union {
		float f;
		uint32_t u;
	} in = { v };

	const uint32_t sign = (in.u >> 16) & 0x8000u;
	int exp = (int)((in.u >> 23) & 0xffu) - 127 + 15;
	uint32_t mant = in.u & 0x7fffffu;
	if (exp <= 0)
		return (uint16_t)sign; /* the tables have no values this small */
	if (exp >= 31)
		return (uint16_t)(sign | 0x7bffu);
	/* round to nearest */
	mant += 0x1000u;
	if (mant & 0x800000u) {
		mant = 0;
		if (++exp >= 31)
			return (uint16_t)(sign | 0x7bffu);
	}
	return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static AeronTexture* table_texture(int w, int h, const uint16_t* values, const char* name) {
	AeronTexture* tex = Aeron_CreateTexture(
		&(AeronTextureDesc) { .width = w,
							  .height = h,
							  .format = AERON_TEXTURE_FORMAT_R16_FLOAT,
							  .usage = AERON_TEXTURE_USAGE_SAMPLED | AERON_TEXTURE_USAGE_TRANSFER_DST,
							  .debug_name = name });
	if (tex && !Aeron_UploadTextureData(&(AeronTextureUploadDesc) { .texture = tex,
																	.width = w,
																	.height = h,
																	.raw_data = values,
																	.raw_size = (uint32_t)(w * h * 2) })) {
		Aeron_DestroyTexture(tex);
		tex = NULL;
	}
	return tex;
}

int AeronColourTreatment_MakeTables(const AeronColourTreatment* t, AeronColourTreatmentTables* out) {
	memset(out, 0, sizeof *out);
	if (!t || !t->on)
		return 1;
	out->range[0] = t->grade_x[0];
	out->range[1] = t->grade_x[t->grade_count - 1];
	out->range[2] = t->sat_lum[0];
	out->range[3] = t->sat_lum[t->band_count - 1];
	if (!(out->range[1] > out->range[0]))
		out->range[1] = out->range[0] + 1.0f;
	if (!(out->range[3] > out->range[2]))
		out->range[3] = out->range[2] + 1.0f;
	uint16_t grade[AERON_TREATMENT_GRADE_SIZE], sat[AERON_TREATMENT_SAT_SIZE * AERON_TREATMENT_SAT_SIZE];
	for (int i = 0; i < AERON_TREATMENT_GRADE_SIZE; ++i)
		grade[i] = to_half(grade_log(t, out->range[0] + (out->range[1] - out->range[0]) * (float)i /
															(AERON_TREATMENT_GRADE_SIZE - 1)));
	for (int j = 0; j < AERON_TREATMENT_SAT_SIZE; ++j) {
		const float lg =
			out->range[2] + (out->range[3] - out->range[2]) * (float)j / (AERON_TREATMENT_SAT_SIZE - 1);
		for (int i = 0; i < AERON_TREATMENT_SAT_SIZE; ++i)
			sat[j * AERON_TREATMENT_SAT_SIZE + i] =
				to_half(saturation_factor(t, lg, (float)i / (AERON_TREATMENT_SAT_SIZE - 1)));
	}
	out->grade = table_texture(AERON_TREATMENT_GRADE_SIZE, 1, grade, "colour treatment: brightness");
	out->saturation = table_texture(AERON_TREATMENT_SAT_SIZE, AERON_TREATMENT_SAT_SIZE, sat,
									"colour treatment: saturation");
	if (!out->grade || !out->saturation) {
		AeronColourTreatment_FreeTables(out);
		return 0;
	}
	return 1;
}

void AeronColourTreatment_FreeTables(AeronColourTreatmentTables* tables) {
	if (tables->grade)
		Aeron_DestroyTexture(tables->grade);
	if (tables->saturation)
		Aeron_DestroyTexture(tables->saturation);
	memset(tables, 0, sizeof *tables);
}
