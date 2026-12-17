// Finds where the rays of the lightmap's texels start, and the texels that no
// light can reach (emissive_light_gpu_points.c). Each thread does one texel:
// - It drops the points that are inside other geometry.
// - It moves the other points, and the texel's centre, out of walls.
// - It tests whether the texel is sealed.

// Each texel takes 3 elements, an EmissiveGpuPointsTexel
// (emissive_light_gpu_points.h).
StructuredBuffer<float4> g_texels : register(t0, space0);
// emissive_light_trace.hlsli describes the BVH.
StructuredBuffer<float4> g_bvh : register(t1, space0);
// Each texel takes POINTS elements. The points that it has come first.
StructuredBuffer<float4> g_points : register(t2, space0);
// Each texel takes 1 + POINTS elements, an EmissiveGpuPointsResult.
RWStructuredBuffer<uint4> g_out : register(u0, space1);

cbuffer Params : register(b0, space2) {
	uint g_texel_count; // counts the texels of the batch
	// The triangles, the masked triangles and the alpha bytes start at these
	// elements of g_bvh.
	uint g_tris_at, g_masked_at, g_alpha_at;
	// A row of the dispatch has this many threads.
	uint g_stride;
	uint g_pad0, g_pad1, g_pad2;
};

#include "emissive_light_trace.hlsli"

#define TWO_PI 6.28318530717958647693f
// This must match EMISSIVE_GPU_TEXEL_POINTS.
#define POINTS 16u

// A point is inside a wall when one of this many rays, in the plane of its
// triangle, first hits the back of a triangle.
#define WALL_RAYS 8u
static const float2 WALL_DIRECTIONS[WALL_RAYS] = {
	float2(1.0f, 0.0f),  float2(0.70710678f, 0.70710678f),   float2(0.0f, 1.0f),  float2(-0.70710678f, 0.70710678f),
	float2(-1.0f, 0.0f), float2(-0.70710678f, -0.70710678f), float2(0.0f, -1.0f), float2(0.70710678f, -0.70710678f),
};
// The longest ray straight out from a point is this many texels long.
#define COVER_TEXELS 4.0f

// A texel is sealed when more than SEALED_SHARE of SEALED_RAYS rays first hit
// the back of a triangle.
#define SEALED_RAYS 32u
#define SEALED_SHARE 0.9f
#define SEALED_LENGTH 1000000.0f
// Each ray turns by this share of a circle from the one before (the golden
// angle).
#define SEALED_TURN 0.38196601f

#define SEALED_BIT 0x100u
#define RAYS_SHIFT 16u

// ray_box gets NaN, and can miss a box, when a component of the direction is
// 0 and the origin is exactly on a side of the box. The rays here often run
// along a floor or a wall, so this makes the component a tiny number instead.
float no_zero(float x) { return x == 0.0f ? 1e-30f : x; }

// Returns whether the ray first hits the back of a triangle other than
// `triangle_`, the texel's own.
bool hits_back(float3 origin, float3 direction, float length, uint shown, uint triangle_, out float distance) {
	direction = float3(no_zero(direction.x), no_zero(direction.y), no_zero(direction.z));
	uint record;
	float2 weights;
	if (!closest_hit(origin, direction, length, shown, record, weights, distance))
		return false;
	float4 ab = g_bvh[g_tris_at + 3u * record + 1u], ac = g_bvh[g_tris_at + 3u * record + 2u];
	if (asuint(ac.w) == triangle_)
		return false;
	uint flags = asuint(g_bvh[g_tris_at + 3u * record].w);
	float3 hit_front = cross(ab.xyz, ac.xyz) * ((flags & FLAG_FLIPPED) != 0u ? -1.0f : 1.0f);
	return dot(direction, hit_front) > 0.0f;
}

// Returns p, moved a little past the nearest wall that it is inside. `u` and
// `v` are the axes of its triangle's plane.
float3 leave_walls(float3 p, float3 u, float3 v, float texel, uint shown, uint triangle_) {
	float best = texel;
	float3 best_direction = float3(0.0f, 0.0f, 0.0f);
	bool inside = false;
	for (uint r = 0u; r < WALL_RAYS; ++r) {
		float3 direction = WALL_DIRECTIONS[r].x * u + WALL_DIRECTIONS[r].y * v;
		float distance;
		if (hits_back(p, direction, texel, shown, triangle_, distance) && distance < best) {
			best = distance;
			best_direction = direction;
			inside = true;
		}
	}
	return inside ? p + (best + lift_at(p)) * best_direction : p;
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint texel = id.x + id.y * g_stride;
	if (texel >= g_texel_count)
		return;
	float4 t0 = g_texels[3u * texel], t1 = g_texels[3u * texel + 1u];
	uint4 t2 = asuint(g_texels[3u * texel + 2u]);
	uint out_at = texel * (1u + POINTS);
	if (t2.w == 0u) {
		g_out[out_at] = uint4(0u, 0u, 0u, 0u);
		return;
	}
	float3 front = t1.xyz;
	float size = t0.w;
	uint shown = asuint(t1.w), triangle_ = t2.x, count = t2.y;
	float3 axis = abs(front.x) < 0.9f ? float3(1.0f, 0.0f, 0.0f) : float3(0.0f, 1.0f, 0.0f);
	float3 u = normalize(cross(front, axis));
	float3 v = cross(front, u);
	float distance;

	float3 centre = leave_walls(t0.xyz, u, v, size, shown, triangle_);
	uint rays = WALL_RAYS, kept = 0u;
	for (uint j = 0u; j < count; ++j) {
		float3 p = g_points[texel * POINTS + j].xyz;
		++rays;
		if (hits_back(p + lift_at(p) * front, front, COVER_TEXELS * size, shown, triangle_, distance))
			continue;
		rays += WALL_RAYS;
		g_out[out_at + 1u + kept] = uint4(asuint(leave_walls(p, u, v, size, shown, triangle_)), 0u);
		++kept;
	}

	// The rays of the sealed test start from the points in turn, or from the
	// centre, and follow the cosine around the triangle's front.
	float turn = (float)t2.z * (1.0f / 65536.0f);
	uint back = 0u;
	for (uint r = 0u; r < SEALED_RAYS; ++r) {
		// Stop when the rays left can't take it above the share.
		if ((float)(back + SEALED_RAYS - r) <= SEALED_SHARE * (float)SEALED_RAYS)
			break;
		float3 p = kept > 0u ? asfloat(g_out[out_at + 1u + r % kept].xyz) : centre;
		float q = ((float)r + 0.5f) / (float)SEALED_RAYS;
		float phi = TWO_PI * (frac((float)r * SEALED_TURN + turn) - 0.5f);
		// The half turn taken from phi changes the sign of both.
		float cs = -cos(phi), sn = -sin(phi);
		float3 direction = sqrt(q) * (cs * u + sn * v) + sqrt(1.0f - q) * front;
		++rays;
		if (hits_back(p + 2.0f * lift_at(p) * front, direction, SEALED_LENGTH, shown, triangle_, distance))
			++back;
	}
	bool sealed = (float)back > SEALED_SHARE * (float)SEALED_RAYS;
	g_out[out_at] = uint4(asuint(centre), kept | (sealed ? SEALED_BIT : 0u) | rays << RAYS_SHIFT);
}
