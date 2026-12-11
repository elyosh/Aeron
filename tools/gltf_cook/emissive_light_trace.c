#include "emissive_light_trace.h"

#include "emissive_light_gpu_bvh.h"
#include "emissive_light_model.h"

#include "aeron/scene/ktx2_reader.h"
#include "tool_log.h"

#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "bcdec.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* What a ray does at a triangle. */
enum { TRACE_SOLID, TRACE_MASKED, TRACE_PASS };

/* The traversal keeps one node per level of the tree, plus one. The render
 * BVH splits at the median, so 64 levels hold far more triangles than a
 * model can have. */
#define TRACE_STACK 64

/* Masked materials are tested on the first level of their page that is at
 * most this wide. */
#define ALPHA_LEVEL_WIDTH 1024

typedef struct TraceTriangle {
	float a[3], ab[3], ac[3];
	uint32_t triangle;
	uint8_t kind;
	uint8_t part;
	uint16_t reserved;
} TraceTriangle;

typedef struct AlphaPage {
	uint8_t* alpha;
	int width, height;
} AlphaPage;

struct EmissiveTracer {
	const AeronGltfModel* model;
	AeronFaceBvh* bvh; /* in leaf order */
	TraceTriangle* triangles;
	uint32_t part_count;
	/* The base colour pages, decoded for the alpha test of masked
	 * materials. Pages that no masked material uses stay NULL. */
	AlphaPage* pages;
	uint32_t page_count;
};

static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

static void cross3(const float a[3], const float b[3], float out[3]) {
	out[0] = a[1] * b[2] - a[2] * b[1];
	out[1] = a[2] * b[0] - a[0] * b[2];
	out[2] = a[0] * b[1] - a[1] * b[0];
}

static uint32_t triangle_material(const AeronGltfModel* model, uint32_t triangle) {
	const uint32_t prim = model->vertices[model->indices[3 * (size_t)triangle]].prim_id;
	if (prim >= model->total_prim_count || !model->prim_variant_material)
		return AERON_GLTF_NO_MATERIAL;
	const uint32_t material = model->prim_variant_material[(size_t)prim * model->variant_columns];
	return material < model->material_count ? material : AERON_GLTF_NO_MATERIAL;
}

static bool material_masked_texture(const AeronGltfMaterial* m) {
	return m->alpha_mode == AERON_GLTF_ALPHA_MASK && m->uv_xform[AERON_GLTF_CHANNEL_BASE_COLOR][2] != 0.0f &&
		   m->uv_xform[AERON_GLTF_CHANNEL_BASE_COLOR][3] != 0.0f;
}

/* Decodes the alpha of one page. Returns 1 when done, 0 when the page can't
 * be read and -1 when out of memory. */
static int decode_alpha_page(Ktx2* ktx2, int level, int page, AlphaPage* out) {
	const Ktx2Level l = ktx2_level_face(ktx2, level, page);
	const AeronTextureFormat format = ktx2_format(ktx2);
	const bool bc7 =
		format == AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB || format == AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM;
	const int w = l.width, h = l.height;
	if (!l.data || w <= 0 || h <= 0)
		return 0;
	const size_t needed =
		bc7 ? (size_t)((w + 3) / 4) * (size_t)((h + 3) / 4) * 16 : (size_t)w * (size_t)h * 4;
	if (l.size < needed)
		return 0;
	out->alpha = malloc((size_t)w * (size_t)h);
	if (!out->alpha)
		return -1;
	out->width = w;
	out->height = h;
	if (!bc7) {
		for (size_t k = 0; k < (size_t)w * (size_t)h; ++k)
			out->alpha[k] = l.data[4 * k + 3];
		return 1;
	}
	const int blocks_x = (w + 3) / 4;
	for (int by = 0; by < (h + 3) / 4; ++by)
		for (int bx = 0; bx < blocks_x; ++bx) {
			uint8_t rgba[4 * 4 * 4];
			bcdec_bc7(l.data + 16 * ((size_t)by * (size_t)blocks_x + (size_t)bx), rgba, 16);
			for (int y = 0; y < 4 && 4 * by + y < h; ++y)
				for (int x = 0; x < 4 && 4 * bx + x < w; ++x)
					out->alpha[(size_t)(4 * by + y) * (size_t)w + (size_t)(4 * bx + x)] =
						rgba[16 * y + 4 * x + 3];
		}
	return 1;
}

/* Decodes the pages that masked materials use. When a page can't be read,
 * its materials count as solid. Returns false when out of memory. */
static bool decode_alpha_pages(EmissiveTracer* tracer) {
	const AeronGltfModel* model = tracer->model;
	const AeronGltfChannelKtx2* source = &model->channels[AERON_GLTF_CHANNEL_BASE_COLOR];
	bool any = false;
	for (uint32_t m = 0; m < model->material_count; ++m)
		any = any || material_masked_texture(&model->materials[m]);
	if (!any)
		return true;
	Ktx2* ktx2 =
		source->data && source->size ? ktx2_open_mem(source->data, source->size, "emissive light") : NULL;
	const AeronTextureFormat format = ktx2 ? ktx2_format(ktx2) : AERON_TEXTURE_FORMAT_UNKNOWN;
	if (format != AERON_TEXTURE_FORMAT_BC7_RGBA_SRGB && format != AERON_TEXTURE_FORMAT_BC7_RGBA_UNORM &&
		format != AERON_TEXTURE_FORMAT_RGBA8_SRGB && format != AERON_TEXTURE_FORMAT_RGBA8_UNORM) {
		ToolLog_Write(TOOL_LOG_WARNING,
					  "[aeron_gltf_cook] emissive light: can't read the base colour textures, so rays don't "
					  "go through the holes of masked materials");
		if (ktx2)
			ktx2_close(ktx2);
		return true;
	}
	int level = 0;
	while (level + 1 < ktx2_level_count(ktx2) && ktx2_level(ktx2, level).width > ALPHA_LEVEL_WIDTH)
		++level;
	tracer->page_count = ktx2_layer_count(ktx2) > 0 ? (uint32_t)ktx2_layer_count(ktx2) : 1u;
	tracer->pages = calloc(tracer->page_count, sizeof *tracer->pages);
	uint8_t* tried = calloc(tracer->page_count, 1);
	bool ok = tracer->pages && tried;
	for (uint32_t m = 0; ok && m < model->material_count; ++m) {
		const AeronGltfMaterial* material = &model->materials[m];
		const uint32_t page = material->atlas_page[AERON_GLTF_CHANNEL_BASE_COLOR];
		if (!material_masked_texture(material) || page >= tracer->page_count || tried[page])
			continue;
		tried[page] = 1;
		const int decoded = decode_alpha_page(ktx2, level, (int)page, &tracer->pages[page]);
		if (decoded == 0)
			ToolLog_Write(
				TOOL_LOG_WARNING,
				"[aeron_gltf_cook] emissive light: can't read base colour page %u, so rays don't go "
				"through the holes of its masked materials",
				page);
		ok = decoded >= 0;
	}
	free(tried);
	ktx2_close(ktx2);
	return ok;
}

/* True when the masked triangle is solid at the hit: its base colour's alpha
 * is at least its alphaCutoff. The texel is found the way the shader samples
 * the atlas (offset + frac(uv) * scale), at the nearest texel. */
static bool masked_solid(const EmissiveTracer* tracer, uint32_t triangle, float u, float v) {
	const AeronGltfModel* model = tracer->model;
	const uint32_t material = triangle_material(model, triangle);
	if (material == AERON_GLTF_NO_MATERIAL)
		return true;
	const AeronGltfMaterial* m = &model->materials[material];
	float alpha = m->base_color_factor[3];
	const uint32_t page = m->atlas_page[AERON_GLTF_CHANNEL_BASE_COLOR];
	if (material_masked_texture(m) && page < tracer->page_count && tracer->pages[page].alpha) {
		const AlphaPage* p = &tracer->pages[page];
		const AeronGltfVertex* c0 = &model->vertices[model->indices[3 * (size_t)triangle]];
		const AeronGltfVertex* c1 = &model->vertices[model->indices[3 * (size_t)triangle + 1]];
		const AeronGltfVertex* c2 = &model->vertices[model->indices[3 * (size_t)triangle + 2]];
		const float w = 1.0f - u - v;
		const float s = w * c0->uv[0] + u * c1->uv[0] + v * c2->uv[0];
		const float t = w * c0->uv[1] + u * c1->uv[1] + v * c2->uv[1];
		const float* x = m->uv_xform[AERON_GLTF_CHANNEL_BASE_COLOR];
		const float ax = x[0] + (s - floorf(s)) * x[2];
		const float ay = x[1] + (t - floorf(t)) * x[3];
		int tx = (int)(ax * (float)p->width);
		int ty = (int)(ay * (float)p->height);
		tx = tx < 0 ? 0 : tx >= p->width ? p->width - 1 : tx;
		ty = ty < 0 ? 0 : ty >= p->height ? p->height - 1 : ty;
		alpha *= (float)p->alpha[(size_t)ty * (size_t)p->width + (size_t)tx] / 255.0f;
	}
	return !(alpha < m->alpha_cutoff);
}

static int tree_depth(const AeronFaceBvh* bvh, uint32_t node) {
	const AeronFaceBvhNode* n = &bvh->nodes[node];
	if (n->count)
		return 1;
	const int left = tree_depth(bvh, n->first_or_child);
	const int right = tree_depth(bvh, n->first_or_child + 1);
	return 1 + (left > right ? left : right);
}

static EmissiveTracer* create(const AeronGltfModel* model, const AeronFaceBvh* bvh, const uint8_t* parts,
							  bool solid) {
	const uint32_t triangle_count = model->index_count / 3;
	EmissiveTracer* tracer = calloc(1, sizeof *tracer);
	bool too_deep = false;
	if (!tracer)
		goto fail;
	tracer->model = model;
	tracer->bvh = AeronFaceBvh_Clone(bvh);
	tracer->triangles = malloc((size_t)triangle_count * sizeof *tracer->triangles);
	if (!tracer->bvh || !tracer->triangles)
		goto fail;
	if (tree_depth(tracer->bvh, 0) >= TRACE_STACK) {
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] emissive light: the render BVH is too deep");
		too_deep = true;
		goto fail;
	}
	for (uint32_t k = 0; k < triangle_count; ++k) {
		TraceTriangle* t = &tracer->triangles[k];
		const float* a = model->vertices[model->indices[3 * (size_t)k]].pos;
		const float* b = model->vertices[model->indices[3 * (size_t)k + 1]].pos;
		const float* c = model->vertices[model->indices[3 * (size_t)k + 2]].pos;
		for (int i = 0; i < 3; ++i) {
			t->a[i] = a[i];
			t->ab[i] = b[i] - a[i];
			t->ac[i] = c[i] - a[i];
		}
		const uint32_t material = triangle_material(model, k);
		const AeronGltfAlphaMode mode = material == AERON_GLTF_NO_MATERIAL
											? AERON_GLTF_ALPHA_OPAQUE
											: model->materials[material].alpha_mode;
		t->triangle = k;
		t->kind = solid                            ? TRACE_SOLID
				  : mode == AERON_GLTF_ALPHA_BLEND ? TRACE_PASS
				  : mode == AERON_GLTF_ALPHA_MASK  ? TRACE_MASKED
												   : TRACE_SOLID;
		t->part = parts ? parts[k] : (uint8_t)EMISSIVE_TRACE_NO_PART;
		t->reserved = 0;
		if (t->part != EMISSIVE_TRACE_NO_PART && t->part + 1u > tracer->part_count)
			tracer->part_count = t->part + 1u;
	}
	/* A solid tracer never tests alpha, so it doesn't need the pages. */
	if (!AeronFaceBvh_ReorderToLeafOrder(tracer->bvh, tracer->triangles, sizeof *tracer->triangles, NULL) ||
		(!solid && !decode_alpha_pages(tracer)))
		goto fail;
	return tracer;
fail:
	if (!too_deep)
		ToolLog_Write(TOOL_LOG_ERROR, "[aeron_gltf_cook] emissive light: out of memory");
	emissive_trace_free(tracer);
	return NULL;
}

EmissiveTracer* emissive_trace_create(const AeronGltfModel* model, const AeronFaceBvh* bvh,
									  const uint8_t* parts) {
	return create(model, bvh, parts, false);
}

EmissiveTracer* emissive_trace_create_solid(const AeronGltfModel* model, const AeronFaceBvh* bvh) {
	return create(model, bvh, NULL, true);
}

void emissive_trace_free(EmissiveTracer* tracer) {
	if (!tracer)
		return;
	for (uint32_t k = 0; tracer->pages && k < tracer->page_count; ++k)
		free(tracer->pages[k].alpha);
	free(tracer->pages);
	AeronFaceBvh_Free(tracer->bvh);
	free(tracer->triangles);
	free(tracer);
}

uint32_t emissive_trace_part_count(const EmissiveTracer* tracer) { return tracer->part_count; }

/* Writes the masked triangle's material: its corners' UVs, its base colour
 * transform, alpha factor and cutoff, and its alpha page (first byte, width
 * and height, or a width of 0 to test the alpha factor alone). masked_solid
 * on the GPU reads it. */
static void gpu_masked(const EmissiveTracer* tracer, const TraceTriangle* t, const uint32_t* page_first,
					   float out[16]) {
	const AeronGltfModel* model = tracer->model;
	const uint32_t material = triangle_material(model, t->triangle);
	memset(out, 0, 16 * sizeof *out);
	if (material == AERON_GLTF_NO_MATERIAL) {
		out[10] = 1.0f; /* solid: an alpha of 1 and a cutoff of 0 */
		return;
	}
	const AeronGltfMaterial* m = &model->materials[material];
	for (int c = 0; c < 3; ++c) {
		const AeronGltfVertex* v = &model->vertices[model->indices[3 * (size_t)t->triangle + c]];
		out[2 * c] = v->uv[0];
		out[2 * c + 1] = v->uv[1];
	}
	const float* x = m->uv_xform[AERON_GLTF_CHANNEL_BASE_COLOR];
	out[6] = x[0];
	out[7] = x[1];
	out[8] = x[2];
	out[9] = x[3];
	out[10] = m->base_color_factor[3];
	out[11] = m->alpha_cutoff;
	const uint32_t page = m->atlas_page[AERON_GLTF_CHANNEL_BASE_COLOR];
	if (material_masked_texture(m) && page < tracer->page_count && tracer->pages[page].alpha) {
		const uint32_t width = (uint32_t)tracer->pages[page].width,
					   height = (uint32_t)tracer->pages[page].height;
		memcpy(&out[12], &page_first[page], 4);
		memcpy(&out[13], &width, 4);
		memcpy(&out[14], &height, 4);
	}
}

bool emissive_trace_gpu_scene(const EmissiveTracer* tracer, EmissiveTraceGpuScene* out) {
	memset(out, 0, sizeof *out);
	const uint32_t triangle_count = tracer->model->index_count / 3;
	/* The triangles that block rays, and their boxes. */
	uint32_t* kept = malloc(((size_t)triangle_count + 1) * sizeof *kept);
	float* boxes = malloc(((size_t)triangle_count + 1) * 6 * sizeof *boxes);
	uint32_t* page_first = calloc((size_t)tracer->page_count + 1, sizeof *page_first);
	EmissiveGpuBvh bvh = { 0 };
	bool ok = kept && boxes && page_first;
	uint32_t count = 0, masked = 0;
	for (uint32_t k = 0; ok && k < triangle_count; ++k) {
		const TraceTriangle* t = &tracer->triangles[k];
		if (t->kind == TRACE_PASS)
			continue;
		masked += t->kind == TRACE_MASKED;
		float* box = &boxes[6 * (size_t)count];
		for (int i = 0; i < 3; ++i) {
			const float a = t->a[i], b = a + t->ab[i], c = a + t->ac[i];
			box[i] = fminf(a, fminf(b, c));
			box[3 + i] = fmaxf(a, fmaxf(b, c));
		}
		kept[count++] = k;
	}
	uint64_t alpha_bytes = 0;
	for (uint32_t p = 0; ok && p < tracer->page_count; ++p) {
		page_first[p] = (uint32_t)alpha_bytes;
		if (tracer->pages[p].alpha)
			alpha_bytes += (uint64_t)tracer->pages[p].width * (uint64_t)tracer->pages[p].height;
	}
	ok = ok && alpha_bytes < UINT32_MAX && emissive_gpu_bvh_build(boxes, count, &bvh);
	if (ok) {
		/* An empty tree gets a leaf with one triangle that no ray can hit. */
		const uint32_t nodes = count ? bvh.node_count : 1, triangles = count ? count : 1;
		out->tris_at = 2 * nodes;
		out->masked_at = out->tris_at + 3 * triangles;
		out->alpha_at = out->masked_at + 4 * masked;
		out->size = out->alpha_at + (alpha_bytes + 15) / 16;
		out->data = calloc(out->size, 4 * sizeof *out->data);
		ok = out->data != NULL;
		if (ok && !count) {
			const EmissiveGpuBvhNode leaf = { { 0.0f, 0.0f, 0.0f }, 0, { 0.0f, 0.0f, 0.0f }, 1 };
			memcpy(out->data, &leaf, sizeof leaf);
			const uint32_t flags = TRACE_SOLID | EMISSIVE_TRACE_NO_PART << 8;
			memcpy(&out->data[4 * out->tris_at + 3], &flags, 4);
		}
	}
	if (ok && count) {
		memcpy(out->data, bvh.nodes, (size_t)bvh.node_count * sizeof *bvh.nodes);
		uint32_t next_masked = 0;
		for (uint32_t i = 0; i < count; ++i) {
			const TraceTriangle* t = &tracer->triangles[kept[bvh.order[i]]];
			float* d = &out->data[4 * ((size_t)out->tris_at + 3 * (size_t)i)];
			float front[3], n[3];
			emissive_triangle_front(tracer->model, t->triangle, front);
			cross3(t->ab, t->ac, n);
			const uint32_t flags = (uint32_t)t->kind | (uint32_t)t->part << 8 |
								   (dot3(n, front) < 0.0f ? EMISSIVE_TRACE_GPU_FLIPPED : 0u);
			memcpy(d, t->a, 3 * sizeof *d);
			memcpy(&d[3], &flags, 4);
			memcpy(&d[4], t->ab, 3 * sizeof *d);
			memcpy(&d[8], t->ac, 3 * sizeof *d);
			memcpy(&d[11], &t->triangle, 4);
			if (t->kind != TRACE_MASKED)
				continue;
			memcpy(&d[7], &next_masked, 4);
			gpu_masked(tracer, t, page_first,
					   &out->data[4 * ((size_t)out->masked_at + 4 * (size_t)next_masked)]);
			++next_masked;
		}
		uint8_t* alpha = (uint8_t*)&out->data[4 * (size_t)out->alpha_at];
		for (uint32_t p = 0; p < tracer->page_count; ++p)
			if (tracer->pages[p].alpha)
				memcpy(alpha + page_first[p], tracer->pages[p].alpha,
					   (size_t)tracer->pages[p].width * (size_t)tracer->pages[p].height);
	}
	free(kept);
	free(boxes);
	free(page_first);
	emissive_gpu_bvh_free(&bvh);
	if (!ok) {
		free(out->data);
		memset(out, 0, sizeof *out);
	}
	return ok;
}

typedef struct Ray {
	float origin[3], direction[3], inverse[3];
} Ray;

static void ray_init(Ray* ray, const float origin[3], const float direction[3]) {
	for (int i = 0; i < 3; ++i) {
		ray->origin[i] = origin[i];
		ray->direction[i] = direction[i];
		ray->inverse[i] = 1.0f / direction[i];
	}
}

/* Slab test. The far distance grows by 2 gamma(3), as in PBRT, so rounding
 * can't drop a triangle that touches the box's side. NaN, from 0 * inf on a
 * side the ray runs along, leaves the range as it is. */
static bool ray_box(const Ray* ray, const AeronFaceBvhNode* node, float max_distance, float* enter) {
	float near = 0.0f, far = max_distance;
	for (int i = 0; i < 3; ++i) {
		float a = (node->min[i] - ray->origin[i]) * ray->inverse[i];
		float b = (node->max[i] - ray->origin[i]) * ray->inverse[i];
		if (a > b) {
			const float swap = a;
			a = b;
			b = swap;
		}
		b *= 1.0000003576f;
		if (a > near)
			near = a;
		if (b < far)
			far = b;
		if (near > far)
			return false;
	}
	*enter = near;
	return true;
}

/* Möller-Trumbore, both faces, as mesh_pick.c tests rays. */
static bool ray_triangle(const Ray* ray, const TraceTriangle* t, float* distance, float* u, float* v) {
	float p[3], q[3];
	cross3(ray->direction, t->ac, p);
	const float determinant = dot3(t->ab, p);
	if (fabsf(determinant) < 1e-20f)
		return false;
	const float from_a[3] = { ray->origin[0] - t->a[0], ray->origin[1] - t->a[1], ray->origin[2] - t->a[2] };
	const float weight_b = dot3(from_a, p) / determinant;
	if (weight_b < 0.0f || weight_b > 1.0f)
		return false;
	cross3(from_a, t->ab, q);
	const float weight_c = dot3(ray->direction, q) / determinant;
	if (weight_c < 0.0f || weight_b + weight_c > 1.0f)
		return false;
	*distance = dot3(t->ac, q) / determinant;
	*u = weight_b;
	*v = weight_c;
	return true;
}

/* True when a hit at `distance` on `triangle` comes before `best`. */
static bool closer(float distance, uint32_t triangle, const EmissiveHit* best) {
	return distance < best->distance ||
		   (distance == best->distance && best->triangle != EMISSIVE_TRACE_NO_HIT &&
			triangle < best->triangle);
}

/* Pushes the children of an inner node that the ray meets, the nearer one
 * last so that it is visited first. */
static void push_children(const AeronFaceBvh* bvh, const Ray* ray, const AeronFaceBvhNode* node,
						  float max_distance, uint32_t* stack, int* depth) {
	const uint32_t left = node->first_or_child, right = left + 1;
	float left_enter = 0.0f, right_enter = 0.0f;
	const bool left_hit = ray_box(ray, &bvh->nodes[left], max_distance, &left_enter);
	const bool right_hit = ray_box(ray, &bvh->nodes[right], max_distance, &right_enter);
	if (left_hit && right_hit) {
		const bool left_first = left_enter <= right_enter;
		stack[(*depth)++] = left_first ? right : left;
		stack[(*depth)++] = left_first ? left : right;
	} else if (left_hit) {
		stack[(*depth)++] = left;
	} else if (right_hit) {
		stack[(*depth)++] = right;
	}
}

/* Tests the triangles of a leaf that the ray meets, and keeps the closest
 * hit in *hit. */
static void closest_in_leaf(const EmissiveTracer* tracer, const Ray* ray, const AeronFaceBvhNode* node,
							uint32_t shown_parts, EmissiveHit* hit) {
	for (uint32_t k = node->first_or_child; k < node->first_or_child + node->count; ++k) {
		const TraceTriangle* t = &tracer->triangles[k];
		float distance, u, v;
		if (t->kind == TRACE_PASS ||
			(t->part != EMISSIVE_TRACE_NO_PART && !(shown_parts & (1u << t->part))) ||
			!ray_triangle(ray, t, &distance, &u, &v) || !(distance > 0.0f) ||
			!closer(distance, t->triangle, hit) ||
			(t->kind == TRACE_MASKED && !masked_solid(tracer, t->triangle, u, v)))
			continue;
		*hit = (EmissiveHit) { t->triangle, distance, u, v };
	}
}

bool emissive_trace_closest(const EmissiveTracer* tracer, const float origin[3], const float direction[3],
							float max_distance, uint32_t shown_parts, EmissiveHit* hit) {
	const AeronFaceBvh* bvh = tracer->bvh;
	Ray ray;
	ray_init(&ray, origin, direction);
	hit->triangle = EMISSIVE_TRACE_NO_HIT;
	hit->distance = max_distance;
	hit->u = hit->v = 0.0f;
	uint32_t stack[TRACE_STACK];
	int depth = 0;
	float enter = 0.0f;
	if (ray_box(&ray, &bvh->nodes[0], max_distance, &enter))
		stack[depth++] = 0;
	while (depth) {
		const AeronFaceBvhNode* node = &bvh->nodes[stack[--depth]];
		if (!ray_box(&ray, node, hit->distance, &enter))
			continue;
		if (!node->count) {
			push_children(bvh, &ray, node, hit->distance, stack, &depth);
			continue;
		}
		closest_in_leaf(tracer, &ray, node, shown_parts, hit);
	}
	return hit->triangle != EMISSIVE_TRACE_NO_HIT;
}

void emissive_trace_nearby(const EmissiveTracer* tracer, const float min[3], const float max[3],
						   EmissiveNearby* nearby) {
	const AeronFaceBvh* bvh = tracer->bvh;
	nearby->count = 0;
	nearby->all = false;
	uint32_t stack[TRACE_STACK];
	int depth = 0;
	stack[depth++] = 0;
	while (depth) {
		const AeronFaceBvhNode* node = &bvh->nodes[stack[--depth]];
		if (node->min[0] > max[0] || node->max[0] < min[0] || node->min[1] > max[1] ||
			node->max[1] < min[1] || node->min[2] > max[2] || node->max[2] < min[2])
			continue;
		if (!node->count) {
			if (depth + 2 > TRACE_STACK) {
				nearby->all = true;
				return;
			}
			stack[depth++] = node->first_or_child;
			stack[depth++] = node->first_or_child + 1;
			continue;
		}
		if (nearby->count == EMISSIVE_NEARBY_LEAVES) {
			nearby->all = true;
			return;
		}
		nearby->leaves[nearby->count++] = (uint32_t)(node - bvh->nodes);
	}
}

/* A ray that stays inside the box can only hit triangles of the box's
 * leaves. emissive_trace_closest tests a leaf's triangles when the ray
 * meets the boxes of the leaf and of the nodes above it. The ray meets a
 * node's box whenever it meets the box of a leaf under it, so testing each
 * leaf's box alone finds the same triangles.
 *
 * The hit can still be another one when two triangles are hit at the same
 * distance, within rounding. Both functions skip a leaf whose box is
 * farther than the closest hit so far, and rounding can put the box of the
 * other triangle just past that hit. The leaf visited first then wins, and
 * the two functions visit the leaves in different orders. In the X-wing's
 * cockpit this changes 51 of the 257 million rays of the texels' points. */
bool emissive_trace_closest_nearby(const EmissiveTracer* tracer, const EmissiveNearby* nearby,
								   const float origin[3], const float direction[3], float max_distance,
								   uint32_t shown_parts, EmissiveHit* hit) {
	if (nearby->all)
		return emissive_trace_closest(tracer, origin, direction, max_distance, shown_parts, hit);
	Ray ray;
	ray_init(&ray, origin, direction);
	hit->triangle = EMISSIVE_TRACE_NO_HIT;
	hit->distance = max_distance;
	hit->u = hit->v = 0.0f;
	for (uint32_t i = 0; i < nearby->count; ++i) {
		const AeronFaceBvhNode* node = &tracer->bvh->nodes[nearby->leaves[i]];
		float enter = 0.0f;
		if (ray_box(&ray, node, hit->distance, &enter))
			closest_in_leaf(tracer, &ray, node, shown_parts, hit);
	}
	return hit->triangle != EMISSIVE_TRACE_NO_HIT;
}

void emissive_trace_sight(const EmissiveTracer* tracer, const float origin[3], const float direction[3],
						  EmissiveHit* hit, EmissiveHit part_hits[EMISSIVE_TRACE_MAX_PARTS]) {
	const AeronFaceBvh* bvh = tracer->bvh;
	const EmissiveHit none = { EMISSIVE_TRACE_NO_HIT, INFINITY, 0.0f, 0.0f };
	Ray ray;
	ray_init(&ray, origin, direction);
	*hit = none;
	for (uint32_t p = 0; p < tracer->part_count; ++p)
		part_hits[p] = none;
	uint32_t stack[TRACE_STACK];
	int depth = 0;
	float enter = 0.0f;
	if (ray_box(&ray, &bvh->nodes[0], INFINITY, &enter))
		stack[depth++] = 0;
	while (depth) {
		const AeronFaceBvhNode* node = &bvh->nodes[stack[--depth]];
		if (!ray_box(&ray, node, hit->distance, &enter))
			continue;
		if (!node->count) {
			push_children(bvh, &ray, node, hit->distance, stack, &depth);
			continue;
		}
		for (uint32_t k = node->first_or_child; k < node->first_or_child + node->count; ++k) {
			const TraceTriangle* t = &tracer->triangles[k];
			float distance, u, v;
			if (t->kind == TRACE_PASS || !ray_triangle(&ray, t, &distance, &u, &v) || !(distance > 0.0f))
				continue;
			EmissiveHit* best = t->part == EMISSIVE_TRACE_NO_PART ? hit : &part_hits[t->part];
			if (!closer(distance, t->triangle, best) || (best != hit && !(distance < hit->distance)) ||
				(t->kind == TRACE_MASKED && !masked_solid(tracer, t->triangle, u, v)))
				continue;
			*best = (EmissiveHit) { t->triangle, distance, u, v };
		}
	}
	for (uint32_t p = 0; p < tracer->part_count; ++p)
		if (!(part_hits[p].distance < hit->distance))
			part_hits[p] = none;
}
