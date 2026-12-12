#ifndef AERON_GLTF_COOK_INTERIOR_PROBES_H
#define AERON_GLTF_COOK_INTERIOR_PROBES_H

/* Places the irradiance grid and the reflection probes of the interior light
 * bake (docs/interior_light_bake_plan.md, 4.6 and 4.7), and bakes their
 * light.
 *
 * - The grid fills the interior's box, with points about 4 m apart.
 * - The reflection probes tile the box's floor plan: about 25 m wide, at
 *   most 16, as the Blender add-on's Fill with Probes does. Each one is
 *   captured inside the interior that the search found.
 * - A grid point gets the emitters' light from the light step, and the
 *   light that the surfaces reflect from 1024 rays, which read the surface
 *   light (interior_light.h) where they hit.
 * - Each probe face gets the light that leaves the surfaces its rays hit,
 *   including their emission.
 *
 * The result is ready for EnvBake_ProbesFromMemory, which blurs and
 * compresses it. It doesn't depend on the number of threads. */

#include "interior_light.h"

#include "aeron/asset/flight_model.h"

#include <stdbool.h>
#include <stdint.h>

/* The face size of the probes' cubes, in texels. */
#define INTERIOR_PROBE_SIZE 256

typedef struct InteriorProbesInput {
	const AeronFlightModel* model;
	/* Over the model's level-0 triangles, with no optional part. */
	const EmissiveTracer* tracer;
	const Interior* interior;
	/* The surface light, with the emitters that it was baked from. */
	const InteriorSurface* surface;
	/* The model's atlases, decoded (interior_decode_pages). */
	ModelTexels* texels;
	/* The layout's intensity: the light strength from the settings file. */
	float intensity;
	int jobs;
	AeronEmissiveLightGpu* gpu;
} InteriorProbesInput;

typedef struct InteriorProbes {
	/* The grid and the probes, in the model frame. */
	AeronFlightProbeLayout layout;
	/* Level 0 of each probe's radiance cube: face f of probe k is
	 * faces + (6 k + f) * size * size * 3, in RGB, as
	 * EnvBakeProbesInput.probe_faces wants it. */
	float* faces;
	int size;
	/* Per grid point, x fastest, then y, then z: the irradiance / pi toward
	 * the model's +x, -x, +y, -y, +z and -z, then the mean radiance, in
	 * RGB. */
	float (*grid_light)[7][3];
	/* 1 for the grid points inside geometry. */
	uint8_t* grid_invalid;
	uint32_t grid_count;
} InteriorProbes;

typedef struct InteriorProbesReport {
	uint32_t grid_points, grid_invalid;
	uint32_t probes, probes_moved;
	uint64_t direct_rays, grid_rays, probe_rays;
	double direct_seconds, grid_seconds, probe_seconds;
} InteriorProbesReport;

/* Places the grid and the probes, and bakes their light. Returns false on
 * failure, with a message in the tool log. */
bool interior_probes_bake(const InteriorProbesInput* in, InteriorProbes* out, InteriorProbesReport* report);
void interior_probes_free(InteriorProbes* probes);

#endif
