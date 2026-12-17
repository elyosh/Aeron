// Ray queries of the emissive light bake's shaders over the triangles of
// emissive_trace_gpu_scene. The shader that includes this declares g_bvh
// and the params g_tris_at, g_masked_at and g_alpha_at.
//
// The BVH's nodes are 2 float4: min, first child or triangle; max, triangle
// count (0 for an inner node, whose children are next to each other). A
// triangle is 3 float4: a, kind | part << 8 | FLAG_FLIPPED; b - a, its masked
// triangle; c - a, its index in the model. A masked triangle is 4 float4: the
// corners' UVs; the base colour transform's offset and scale, the alpha
// factor and the alpha cutoff; and its alpha page: first byte, width,
// height. See emissive_trace_gpu_scene.

// A ray leaves a surface from a little in front of it, so that it doesn't
// hit that surface. The least distance is LIFT, in metres. It is much smaller
// than the lamps' sides, which can be 0.25 mm tall and light the surface next
// to them. Far from the model's origin, floats can't hold such a small step:
// 4 km away they are 0.5 mm apart, and half of the rays of a slanted surface
// would start behind it. So the distance grows with the point's largest
// coordinate, to at least LIFT_STEPS times the gap between the floats there.
// That passes LIFT at 26 m from the origin.
#define LIFT 0.00005f
#define LIFT_STEPS 16.0f
float lift_at(float3 p) {
	float largest = max(abs(p.x), max(abs(p.y), abs(p.z)));
	return max(LIFT, LIFT_STEPS * 1.1920929e-7f * largest);
}

#define TRACE_STACK 64
#define KIND_MASKED 1u
#define NO_PART 0xFFu
#define NO_HIT 0xFFFFFFFFu
// Bit of a triangle's flags: its front face is the side that ac x ab points
// to, not ab x ac.
#define FLAG_FLIPPED 0x10000u

// The slab test of ray_box in emissive_light_trace.c.
bool ray_box(uint node, float3 origin, float3 inverse, float length, out float enter) {
	float3 a = (g_bvh[2 * node].xyz - origin) * inverse;
	float3 b = (g_bvh[2 * node + 1].xyz - origin) * inverse;
	float3 lo = min(a, b);
	float3 hi = max(a, b) * 1.0000003576f;
	float near_ = max(max(lo.x, lo.y), max(lo.z, 0.0f));
	float far_ = min(min(hi.x, hi.y), min(hi.z, length));
	enter = near_;
	return near_ <= far_;
}

// Returns whether masked triangle m is solid where the ray meets it, at
// corner weights u and v, as masked_solid in emissive_light_trace.c does.
bool masked_solid(uint m, float u, float v) {
	float4 uv01 = g_bvh[g_masked_at + 4 * m], uv2_offset = g_bvh[g_masked_at + 4 * m + 1];
	float4 scale_alpha = g_bvh[g_masked_at + 4 * m + 2], page = g_bvh[g_masked_at + 4 * m + 3];
	float alpha = scale_alpha.z;
	uint width = asuint(page.y), height = asuint(page.z);
	if (width != 0u) {
		float w = 1.0f - u - v;
		float s = w * uv01.x + u * uv01.z + v * uv2_offset.x;
		float t = w * uv01.y + u * uv01.w + v * uv2_offset.y;
		float ax = uv2_offset.z + (s - floor(s)) * scale_alpha.x;
		float ay = uv2_offset.w + (t - floor(t)) * scale_alpha.y;
		int tx = clamp((int)(ax * (float)width), 0, (int)width - 1);
		int ty = clamp((int)(ay * (float)height), 0, (int)height - 1);
		uint at = asuint(page.x) + (uint)ty * width + (uint)tx;
		uint word = asuint(g_bvh[g_alpha_at + at / 16u][(at / 4u) % 4u]);
		alpha *= (float)((word >> (8u * (at % 4u))) & 0xFFu) / 255.0f;
	}
	return !(alpha < scale_alpha.w);
}

// Returns whether a shadow ray hits a triangle between 0 and `length`, both
// excluded. It skips and tests triangles as closest does.
bool occluded(float3 origin, float3 direction, float length, uint shown) {
	float3 inverse = 1.0f / direction;
	uint stack[TRACE_STACK];
	int depth = 0;
	float enter;
	if (ray_box(0, origin, inverse, length, enter))
		stack[depth++] = 0;
	while (depth > 0) {
		uint node = stack[--depth];
		float4 lo = g_bvh[2 * node], hi = g_bvh[2 * node + 1];
		uint first = asuint(lo.w), count = asuint(hi.w);
		if (count == 0) {
			// The nearer child goes on top, so that it is visited first.
			uint left = first, right = first + 1;
			float left_enter, right_enter;
			bool left_hit = ray_box(left, origin, inverse, length, left_enter);
			bool right_hit = ray_box(right, origin, inverse, length, right_enter);
			if (left_hit && right_hit) {
				bool left_first = left_enter <= right_enter;
				stack[depth++] = left_first ? right : left;
				stack[depth++] = left_first ? left : right;
			} else if (left_hit) {
				stack[depth++] = left;
			} else if (right_hit) {
				stack[depth++] = right;
			}
			continue;
		}
		for (uint k = first; k < first + count; ++k) {
			float4 t0 = g_bvh[g_tris_at + 3 * k];
			uint flags = asuint(t0.w);
			uint part = (flags >> 8) & 0xFFu;
			if (part != NO_PART && !(shown & (1u << part)))
				continue;
			float4 ab = g_bvh[g_tris_at + 3 * k + 1];
			float3 ac = g_bvh[g_tris_at + 3 * k + 2].xyz;
			// Möller-Trumbore, both faces, as ray_triangle.
			float3 pv = cross(direction, ac);
			float determinant = dot(ab.xyz, pv);
			if (abs(determinant) < 1e-20f)
				continue;
			float3 from_a = origin - t0.xyz;
			float wb = dot(from_a, pv) / determinant;
			if (wb < 0.0f || wb > 1.0f)
				continue;
			float3 q = cross(from_a, ab.xyz);
			float wc = dot(direction, q) / determinant;
			if (wc < 0.0f || wb + wc > 1.0f)
				continue;
			float distance = dot(ac, q) / determinant;
			if (!(distance > 0.0f) || !(distance < length))
				continue;
			if ((flags & 0xFFu) == KIND_MASKED && !masked_solid(asuint(ab.w), wb, wc))
				continue;
			return true;
		}
	}
	return false;
}

// Finds the closest hit at a distance in (0, length), as
// emissive_trace_closest does: the index of its triangle in g_bvh's
// triangles, the weights of the triangle's second and third corners, and
// the distance in multiples of `direction`. Of two hits at the same
// distance, the one on the triangle with the lower index in the model wins.
// Returns false when the ray hits nothing.
bool closest_hit(float3 origin, float3 direction, float length, uint shown, out uint record,
                 out float2 weights, out float hit_distance) {
	float3 inverse = 1.0f / direction;
	uint stack[TRACE_STACK];
	int depth = 0;
	float enter;
	uint model_index = NO_HIT;
	float distance = length;
	record = 0u;
	weights = float2(0.0f, 0.0f);
	if (ray_box(0, origin, inverse, length, enter))
		stack[depth++] = 0;
	while (depth > 0) {
		uint node = stack[--depth];
		if (!ray_box(node, origin, inverse, distance, enter))
			continue;
		float4 lo = g_bvh[2 * node], hi = g_bvh[2 * node + 1];
		uint first = asuint(lo.w), count = asuint(hi.w);
		if (count == 0) {
			uint left = first, right = first + 1;
			float left_enter, right_enter;
			bool left_hit = ray_box(left, origin, inverse, distance, left_enter);
			bool right_hit = ray_box(right, origin, inverse, distance, right_enter);
			if (left_hit && right_hit) {
				bool left_first = left_enter <= right_enter;
				stack[depth++] = left_first ? right : left;
				stack[depth++] = left_first ? left : right;
			} else if (left_hit) {
				stack[depth++] = left;
			} else if (right_hit) {
				stack[depth++] = right;
			}
			continue;
		}
		for (uint k = first; k < first + count; ++k) {
			float4 t0 = g_bvh[g_tris_at + 3 * k];
			uint flags = asuint(t0.w);
			uint part = (flags >> 8) & 0xFFu;
			if (part != NO_PART && !(shown & (1u << part)))
				continue;
			float4 ab = g_bvh[g_tris_at + 3 * k + 1];
			float4 ac = g_bvh[g_tris_at + 3 * k + 2];
			float3 pv = cross(direction, ac.xyz);
			float determinant = dot(ab.xyz, pv);
			if (abs(determinant) < 1e-20f)
				continue;
			float3 from_a = origin - t0.xyz;
			float wb = dot(from_a, pv) / determinant;
			if (wb < 0.0f || wb > 1.0f)
				continue;
			float3 q = cross(from_a, ab.xyz);
			float wc = dot(direction, q) / determinant;
			if (wc < 0.0f || wb + wc > 1.0f)
				continue;
			float d = dot(ac.xyz, q) / determinant;
			uint index = asuint(ac.w);
			bool nearer = d < distance || (d == distance && model_index != NO_HIT && index < model_index);
			if (!(d > 0.0f) || !nearer)
				continue;
			if ((flags & 0xFFu) == KIND_MASKED && !masked_solid(asuint(ab.w), wb, wc))
				continue;
			model_index = index;
			distance = d;
			record = k;
			weights = float2(wb, wc);
		}
	}
	hit_distance = distance;
	return model_index != NO_HIT;
}

// closest_hit without the distance.
bool closest(float3 origin, float3 direction, float length, uint shown, out uint record, out float2 weights) {
	float hit_distance;
	return closest_hit(origin, direction, length, shown, record, weights, hit_distance);
}
