/*
 * An explosion asset's colour treatment (scene_volume_treatment.hlsli), read
 * from its YAML file's colour_treatment (OpenXWA's effect_bake writes it from
 * the look study's look_params.json). The volume effects and the six-way
 * effects apply it the same way.
 */
#ifndef AERON_SCENE_COLOUR_TREATMENT_H
#define AERON_SCENE_COLOUR_TREATMENT_H

#include "aeron/config_file.h"
#include "aeron/render.h"

#define GRADE_POINTS 32
#define SAT_BANDS 12
#define SAT_POINTS 64

typedef struct AeronColourTreatment {
	int   on; /* 0: no treatment, only the brightness */
	int   grade_count, band_count, band_points;
	float grade_x[GRADE_POINTS], grade_y[GRADE_POINTS], sat_lum[SAT_BANDS], sat_x[SAT_POINTS], sat_k[SAT_POINTS];
	float weights[3], exposure;
} AeronColourTreatment;

/* The shaders' Treatment block. Arrays of scalars are packed four to a
 * float4. */
typedef struct AeronColourTreatmentGPU {
	float grade_x[GRADE_POINTS], grade_y[GRADE_POINTS], sat_lum[SAT_BANDS], sat_x[SAT_POINTS], sat_k[SAT_POINTS];
	float weights[4], counts[4];
} AeronColourTreatmentGPU;

/* Reads `node` (NULL: no treatment) into `t`. Returns t->on; when the
 * treatment is there but doesn't fit, logs a warning that names `path`. */
int AeronColourTreatment_Read(AeronColourTreatment* t, const AeronConfigNode* node, const char* path, const char* log);

/* The block for `t`, with the scene's brightness for explosions. */
void AeronColourTreatment_GPU(const AeronColourTreatment* t, float brightness, AeronColourTreatmentGPU* out);

/* What turns the asset's fire into the units it's drawn in: the exposure
 * with a treatment, else 1. */
float AeronColourTreatment_Exposure(const AeronColourTreatment* t);

/* The treatment as two tables, for shaders that apply it often
 * (scene_treatment_tables.hlsli): the brightness curve over the luminance's
 * log, AERON_TREATMENT_GRADE_SIZE values from range[0] to range[1] (a slope
 * of 1 past the ends), and the saturation factor over the graded
 * luminance's log, from range[2] to range[3], and the saturation, from 0 to
 * 1, AERON_TREATMENT_SAT_SIZE values each way. 16-bit floats, filtered
 * linearly. */
#define AERON_TREATMENT_GRADE_SIZE 256
#define AERON_TREATMENT_SAT_SIZE 64

typedef struct AeronColourTreatmentTables {
	AeronTexture *grade, *saturation;
	float         range[4];
} AeronColourTreatmentTables;

/* Makes `t`'s tables (nothing without a treatment). Needs the render
 * device. Returns 0 when the textures can't be made. */
int  AeronColourTreatment_MakeTables(const AeronColourTreatment* t, AeronColourTreatmentTables* out);
void AeronColourTreatment_FreeTables(AeronColourTreatmentTables* tables);

#endif
