/* Fog (AeronScene_SetFog): the values the shaders read. The shaders are in
 * scene_fog.hlsli; the pass over the sky is in scene3d.c. */

#include "internal.h"

#include <math.h>
#include <string.h>

/* ln(20): a surface at the visibility distance keeps 5% of its light. */
#define FOG_LN_20 2.99573227f
/* The specular cube's mip that the fog reads, as a share of its mip chain:
 * close to the end, so the fog has the sky's colours but none of its
 * detail. */
#define FOG_SKY_BLUR 0.85f

void AeronScene_SetFog(AeronScene3D* s, const AeronSceneFogDesc* fog) {
	if (!s) {
		return;
	}
	s->fog_set = 0;
	if (!fog || !(fog->visibility > 0.0f) || !isfinite(fog->visibility)) {
		return;
	}
	s->fog     = *fog;
	s->fog_set = 1;
	if (!(s->fog.sky_opacity >= 0.0f)) {
		s->fog.sky_opacity = 0.0f;
	}
	if (s->fog.sky_opacity > 1.0f) {
		s->fog.sky_opacity = 1.0f;
	}
}

void AeronSceneInternal_FogGPU(const AeronScene3D* s, AeronSceneFogGPU* out) {
	memset(out, 0, sizeof *out);
	if (!s->fog_set) {
		return;
	}
	const AeronSceneFogDesc* f = &s->fog;
	/* Without a specular cube there is no sky to read: the fog then has its
	 * own colour, as in the shaders without an environment. */
	const AeronScenePbrEnvironment* e   = &s->pbr_environment;
	const int                       sky = f->color_from_sky && f->sky_radiance_scale > 0.0f &&
						s->pbr_environment_set && e->specular && e->specular_mip_count > 0;
	out->params[0] = FOG_LN_20 / f->visibility;
	out->params[1] = f->sky_opacity;
	out->params[2] = sky ? f->sky_radiance_scale : 0.0f;
	out->params[3] = sky ? FOG_SKY_BLUR * (float)(e->specular_mip_count - 1) : 0.0f;
	memcpy(out->color, f->color, sizeof f->color);
	const float length = sqrtf(f->sun_direction[0] * f->sun_direction[0] +
							   f->sun_direction[1] * f->sun_direction[1] +
							   f->sun_direction[2] * f->sun_direction[2]);
	if (f->sun_glow > 0.0f && length > 1e-6f) {
		out->color[3] = f->sun_glow;
		for (int c = 0; c < 3; ++c) {
			out->sun_direction[c] = f->sun_direction[c] / length;
			out->sun_color[c]     = f->sun_color[c];
		}
	}
}

void AeronSceneInternal_FogCamera(const AeronScene3D* s, float out[4]) {
	memcpy(out, s->camera.pos, 3 * sizeof(float));
	out[3] = s->fog_set ? FOG_LN_20 / s->fog.visibility : 0.0f;
}

float AeronSceneInternal_SkyFogTransmittance(const AeronScene3D* s) {
	return s->fog_set ? 1.0f - s->fog.sky_opacity : 1.0f;
}
