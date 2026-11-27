#include "colour_treatment.h"

#include "aeron/log.h"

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

int AeronColourTreatment_Read(AeronColourTreatment* t, const AeronConfigNode* node, const char* path, const char* log) {
	memset(t, 0, sizeof *t);
	t->exposure = 1.0f;
	if (!node)
		return 0;
	const AeronConfigNode* lg = node_at(node, "luminance_grade");
	const AeronConfigNode* sg = node_at(node, "saturation_grade");
	const AeronConfigNode* ex = node_at(node, "exposure");
	t->exposure               = ex ? (float)AeronConfigNode_Float(ex, 1.0) : 1.0f;
	t->grade_count            = node_floats(node_at(lg, "log_in"), t->grade_x, GRADE_POINTS);
	const int out_count       = node_floats(node_at(lg, "log_out"), t->grade_y, GRADE_POINTS);
	t->band_count             = node_floats(node_at(sg, "log_lum_centres"), t->sat_lum, SAT_BANDS);
	const AeronConfigNode* xs = node_at(sg, "sat_centres");
	const AeronConfigNode* ks = node_at(sg, "factors");
	const int              wc = node_floats(node_at(sg, "luminance_weights"), t->weights, 3);
	if (t->grade_count < 2 || out_count != t->grade_count || t->band_count < 1 || wc != 3 || !xs || !ks ||
		(int)AeronConfigNode_SequenceCount(xs) != t->band_count || (int)AeronConfigNode_SequenceCount(ks) != t->band_count) {
		Aeron_LogWarn(log, "%s: the colour treatment is incomplete; the explosion is drawn without it", path);
		return 0;
	}
	t->band_points = 0;
	for (int b = 0; b < t->band_count; ++b) {
		float     x[16], k[16];
		const int nx = node_floats(AeronConfigNode_SequenceGet(xs, (size_t)b), x, 16);
		const int nk = node_floats(AeronConfigNode_SequenceGet(ks, (size_t)b), k, 16);
		if (nx < 1 || nx != nk || (b && nx != t->band_points) || t->band_count * nx > SAT_POINTS) {
			Aeron_LogWarn(log, "%s: the saturation grade doesn't fit; the explosion is drawn without the colour treatment", path);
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
	out->counts[0] = (float)t->grade_count, out->counts[1] = (float)t->band_count, out->counts[2] = (float)t->band_points;
	out->counts[3] = 1.0f;
}

float AeronColourTreatment_Exposure(const AeronColourTreatment* t) {
	return t && t->on ? t->exposure : 1.0f;
}
