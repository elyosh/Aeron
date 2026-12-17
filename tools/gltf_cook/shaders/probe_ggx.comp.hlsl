// One level of a probe's specular cube, from level 1 up, on the GPU
// (probe_blur_gpu.c). It does what ggx_row in tools/imgbake/envmap.c does,
// with the samples that envmap_ggx_samples makes for the level. Each thread
// makes one texel: the mean of the source cube read along each sample's
// direction in the texel's tangent frame, weighted by the sample's N.L. The
// reads filter as envmap_sample does: bilinear within a face, clamped at
// its edges, and linear between two levels.

StructuredBuffer<float> g_src : register(t0, space0);      // the source cube: each level's 6 faces, RGB, top row first
StructuredBuffer<float4> g_samples : register(t1, space0); // the direction in the tangent frame, and the level to read
RWStructuredBuffer<float> g_out : register(u0, space1);    // the levels from 1: each level's 6 faces, RGB, top row first

cbuffer Params : register(b0, space2) {
	uint g_size;       // the level's face size
	uint g_count;      // the level's samples
	uint g_src_size;   // the face size of the source's level 0
	uint g_src_levels; // the source's levels
	uint g_stride;     // threads per row of the dispatch
	uint g_out_at;     // where the level starts in g_out, in floats
	uint g_samples_at; // where the level's samples start in g_samples
	uint g_pad0;
	uint4 g_level_at[4]; // where each source level starts in g_src, in floats
};

// face_direction in envmap.c.
float3 face_direction(uint face, float s, float t) {
	switch (face) {
		case 0: return float3(1.0f, -t, -s);
		case 1: return float3(-1.0f, -t, s);
		case 2: return float3(s, 1.0f, t);
		case 3: return float3(s, -1.0f, -t);
		case 4: return float3(s, -t, 1.0f);
		default: return float3(-s, -t, -1.0f);
	}
}

// normalize3 in envmap.c.
float3 normalized(float3 v) {
	float length = sqrt(dot(v, v));
	return length > 0.0f ? v / length : v;
}

// direction_to_face in envmap.c.
void direction_to_face(float3 d, out uint face, out float u, out float v) {
	float ax = abs(d.x), ay = abs(d.y), az = abs(d.z);
	float sc, tc, ma;
	if (ax >= ay && ax >= az) {
		ma = ax;
		face = d.x > 0.0f ? 0u : 1u;
		sc = d.x > 0.0f ? -d.z : d.z;
		tc = -d.y;
	} else if (ay >= az) {
		ma = ay;
		face = d.y > 0.0f ? 2u : 3u;
		sc = d.x;
		tc = d.y > 0.0f ? d.z : -d.z;
	} else {
		ma = az;
		face = d.z > 0.0f ? 4u : 5u;
		sc = d.z > 0.0f ? d.x : -d.x;
		tc = -d.y;
	}
	if (ma <= 0.0f)
		ma = 1.0f;
	u = 0.5f * (sc / ma + 1.0f);
	v = 0.5f * (tc / ma + 1.0f);
}

float3 texel(uint at) { return float3(g_src[at], g_src[at + 1u], g_src[at + 2u]); }

// sample_level in envmap.c.
float3 sample_level(uint level, uint face, float u, float v) {
	uint n = max(g_src_size >> level, 1u);
	uint base = g_level_at[level / 4u][level % 4u] + face * n * n * 3u;
	float fx = clamp(u * (float)n - 0.5f, 0.0f, (float)(n - 1u));
	float fy = clamp(v * (float)n - 0.5f, 0.0f, (float)(n - 1u));
	uint x0 = (uint)fx, y0 = (uint)fy;
	uint x1 = min(x0 + 1u, n - 1u), y1 = min(y0 + 1u, n - 1u);
	float ax = fx - (float)x0, ay = fy - (float)y0;
	float3 p00 = texel(base + (y0 * n + x0) * 3u), p10 = texel(base + (y0 * n + x1) * 3u);
	float3 p01 = texel(base + (y1 * n + x0) * 3u), p11 = texel(base + (y1 * n + x1) * 3u);
	float3 top = p00 + (p10 - p00) * ax;
	float3 bottom = p01 + (p11 - p01) * ax;
	return top + (bottom - top) * ay;
}

// envmap_sample in envmap.c.
float3 sample_cube(float3 dir, float lod) {
	uint face;
	float u, v;
	direction_to_face(dir, face, u, v);
	float max_lod = (float)(g_src_levels - 1u);
	if (!(lod > 0.0f))
		lod = 0.0f;
	lod = min(lod, max_lod);
	uint level = (uint)lod;
	float3 value = sample_level(level, face, u, v);
	float frac = lod - (float)level;
	if (frac > 0.0f && level + 1u < g_src_levels)
		value += (sample_level(level + 1u, face, u, v) - value) * frac;
	return value;
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	uint i = id.x + id.y * g_stride;
	uint face_texels = g_size * g_size;
	if (i >= 6u * face_texels)
		return;
	uint face = i / face_texels, x = i % g_size, y = (i % face_texels) / g_size;
	float s = 2.0f * ((float)x + 0.5f) / (float)g_size - 1.0f;
	float t = 2.0f * ((float)y + 0.5f) / (float)g_size - 1.0f;
	float3 normal = normalized(face_direction(face, s, t));
	float3 ref = abs(normal.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
	float3 tangent = normalized(cross(ref, normal));
	float3 bitangent = cross(normal, tangent);
	float3 sum = float3(0.0f, 0.0f, 0.0f);
	float total = 0.0f;
	for (uint k = 0; k < g_count; ++k) {
		float4 sample_ = g_samples[g_samples_at + k];
		float3 l = tangent * sample_.x + bitangent * sample_.y + normal * sample_.z;
		sum += sample_cube(l, sample_.w) * sample_.z;
		total += sample_.z;
	}
	float3 value = total > 0.0f ? sum / total : float3(0.0f, 0.0f, 0.0f);
	uint at = g_out_at + i * 3u;
	g_out[at] = value.x;
	g_out[at + 1u] = value.y;
	g_out[at + 2u] = value.z;
}
