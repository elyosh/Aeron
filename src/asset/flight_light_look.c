#include "aeron/asset/flight_light_look.h"

#include <math.h>
#include <string.h>

void Aeron_FlightComponentAreas(const AeronGltfModel* render, float* areas, uint32_t count) {
	memset(areas, 0, count * sizeof *areas);
	for (uint32_t i = 0; i + 2 < render->index_count; i += 3) {
		const AeronGltfVertex* a = &render->vertices[render->indices[i]];
		const float* b = render->vertices[render->indices[i + 1]].pos;
		const float* c = render->vertices[render->indices[i + 2]].pos;
		if (!(a->component >= 0.0f) || a->component >= (float)count)
			continue;
		const float u[3] = { b[0] - a->pos[0], b[1] - a->pos[1], b[2] - a->pos[2] };
		const float v[3] = { c[0] - a->pos[0], c[1] - a->pos[1], c[2] - a->pos[2] };
		const float n[3] = { u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2],
							 u[0] * v[1] - u[1] * v[0] };
		areas[(uint32_t)a->component] += 0.5f * sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
	}
}

uint32_t Aeron_FlightNearestLook(const uint32_t (*looks)[8], uint32_t look_count, const float* areas,
								 uint32_t area_count, const uint32_t hidden[8]) {
	uint32_t nearest = 0;
	float least = INFINITY;
	for (uint32_t look = 0; look < look_count; ++look) {
		float difference = 0.0f;
		for (uint32_t word = 0; word < 8; ++word) {
			const uint32_t differing = looks[look][word] ^ hidden[word];
			for (uint32_t bit = 0; differing && bit < 32u; ++bit)
				if ((differing >> bit & 1u) && word * 32u + bit < area_count)
					difference += areas[word * 32u + bit];
		}
		if (difference < least) {
			least = difference;
			nearest = look;
		}
	}
	return nearest;
}
