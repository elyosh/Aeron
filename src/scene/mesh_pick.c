/* Hit tests for the buttons of a mesh's materials. AeronSceneMesh_Pick finds
 * where a ray first hits the mesh. AeronSceneMesh_Nearest finds the nearest
 * point on a material that has buttons. */

#include <math.h>
#include <string.h>

#include "aeron/collision/face_bvh.h"
#include "aeron/scene/mesh.h"
#include "aeron/scene/scene3d.h"

static const float kIdentityRow[3][4] = { { 1.0f, 0.0f, 0.0f, 0.0f },
										  { 0.0f, 1.0f, 0.0f, 0.0f },
										  { 0.0f, 0.0f, 1.0f, 0.0f } };

static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

static void cross3(const float a[3], const float b[3], float out[3]) {
	out[0] = a[1] * b[2] - a[2] * b[1];
	out[1] = a[2] * b[0] - a[0] * b[2];
	out[2] = a[0] * b[1] - a[1] * b[0];
}

/* Brings the ray into the frame that a mesh table row moves: the row's
 * triangles can then be tested at rest. The direction isn't normalised, so a
 * distance along the ray is the same in both frames. Returns 0 for a row
 * that can't be inverted. */
static int ray_to_row(const float row[3][4], const float origin[3], const float direction[3],
					  float out_origin[3], float out_direction[3]) {
	float inverse[3][3];
	cross3(row[1], row[2], inverse[0]);
	cross3(row[2], row[0], inverse[1]);
	cross3(row[0], row[1], inverse[2]);
	const float determinant = dot3(row[0], inverse[0]);
	if (!(fabsf(determinant) > 1e-12f))
		return 0;
	const float moved[3] = { origin[0] - row[0][3], origin[1] - row[1][3], origin[2] - row[2][3] };
	for (int axis = 0; axis < 3; axis++) {
		/* The inverse's rows are the cross products' components. */
		const float column[3] = { inverse[0][axis], inverse[1][axis], inverse[2][axis] };
		out_origin[axis]      = dot3(column, moved) / determinant;
		out_direction[axis]   = dot3(column, direction) / determinant;
	}
	return 1;
}

/* The slabs that hold the ray's segment, for the tree of boxes. */
static void ray_slabs(const float origin[3], const float direction[3], float max_distance,
					  AeronFaceBvhSlab slabs[3]) {
	const float length = sqrtf(dot3(direction, direction));
	float       along[3], side[3], up[3];
	for (int axis = 0; axis < 3; axis++)
		along[axis] = direction[axis] / length;
	/* Any axis that isn't near the ray gives the two directions across it. */
	const float helper[3] = { fabsf(along[0]) < 0.6f ? 1.0f : 0.0f, fabsf(along[0]) < 0.6f ? 0.0f : 1.0f,
							  0.0f };
	cross3(along, helper, side);
	const float side_length = sqrtf(dot3(side, side));
	for (int axis = 0; axis < 3; axis++)
		side[axis] /= side_length;
	cross3(along, side, up);
	memcpy(slabs[0].normal, side, sizeof side);
	slabs[0].min = slabs[0].max = dot3(origin, side);
	memcpy(slabs[1].normal, up, sizeof up);
	slabs[1].min = slabs[1].max = dot3(origin, up);
	memcpy(slabs[2].normal, along, sizeof along);
	slabs[2].min = dot3(origin, along);
	slabs[2].max = slabs[2].min + max_distance * length;
}

/* Tests the ray against one triangle (Möller-Trumbore), both faces. Returns
 * the distance and the weights of the second and third corners. */
static int ray_triangle(const float origin[3], const float direction[3], const float a[3], const float b[3],
						const float c[3], float* distance, float* u, float* v) {
	const float ab[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
	const float ac[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
	float       p[3], q[3];
	cross3(direction, ac, p);
	const float determinant = dot3(ab, p);
	if (fabsf(determinant) < 1e-20f)
		return 0;
	const float from_a[3] = { origin[0] - a[0], origin[1] - a[1], origin[2] - a[2] };
	const float weight_b  = dot3(from_a, p) / determinant;
	if (weight_b < 0.0f || weight_b > 1.0f)
		return 0;
	cross3(from_a, ab, q);
	const float weight_c = dot3(direction, q) / determinant;
	if (weight_c < 0.0f || weight_b + weight_c > 1.0f)
		return 0;
	*distance = dot3(ac, q) / determinant;
	*u        = weight_b;
	*v        = weight_c;
	return 1;
}

/* The mesh table rows for one query: which rows share a transform, and which
 * are hidden. */
typedef struct PickRows {
	uint32_t        rows;
	uint32_t        table_rows;
	const uint32_t* materials; /* each primitive's material for the instance's variant */
	int             use_tree;
	/* The rows that share a transform are tested together: `group` gives each
	 * row the first row with its transform. Most rows have the identity. */
	uint16_t group[AERON_MAX_MESH_COMPONENTS];
	uint8_t  hidden[AERON_MAX_MESH_COMPONENTS];
} PickRows;

static void pick_rows(const AeronSceneMesh* mesh, const AeronSceneMeshTable* table, uint32_t variant,
					  PickRows* out) {
	const uint32_t triangle_count = mesh->index_count / 3u;
	out->rows = mesh->row_count < AERON_MAX_MESH_COMPONENTS ? mesh->row_count : AERON_MAX_MESH_COMPONENTS;
	out->table_rows = table && table->component_count && table->component_count < AERON_MAX_MESH_COMPONENTS
						  ? table->component_count
						  : AERON_MAX_MESH_COMPONENTS;
	/* An index past the last variant index uses the last. */
	const uint32_t variant_rows  = mesh->variant_rows ? mesh->variant_rows : 1u;
	const uint32_t variant_index = variant < variant_rows ? variant : variant_rows - 1u;
	out->materials               = mesh->cpu_prim_materials + (size_t)variant_index * mesh->total_prim_count;
	out->use_tree                = mesh->render_bvh && mesh->render_bvh->face_count == triangle_count;
	for (uint32_t row = 0; row < out->rows; row++) {
		const uint32_t table_row    = row < out->table_rows ? row : out->table_rows - 1u;
		out->hidden[row]            = table && table->visibility_packed[table_row >> 2][table_row & 3] < 0.5f;
		out->group[row]             = (uint16_t)row;
		const float (*transform)[4] = table ? table->rows[table_row] : kIdentityRow;
		for (uint32_t earlier = 0; earlier < row; earlier++) {
			const uint32_t earlier_row = earlier < out->table_rows ? earlier : out->table_rows - 1u;
			const float (*other)[4]    = table ? table->rows[earlier_row] : kIdentityRow;
			if (out->group[earlier] == earlier && memcmp(transform, other, sizeof kIdentityRow) == 0) {
				out->group[row] = (uint16_t)earlier;
				break;
			}
		}
	}
}

static const float (*pick_row_transform(const AeronSceneMeshTable* table, const PickRows* rows,
										uint32_t row))[4] {
	return table ? table->rows[row < rows->table_rows ? row : rows->table_rows - 1u] : kIdentityRow;
}

/* Returns the triangle's material, or AERON_GLTF_NO_MATERIAL when the
 * triangle is skipped: its row isn't in the group that `leader` leads, its
 * row is hidden, or its material has a tag in `hidden_tag_groups`. */
static uint32_t pick_triangle_material(const AeronSceneMesh* mesh, const PickRows* rows, uint32_t leader,
									   uint32_t hidden_tag_groups, uint32_t triangle) {
	const uint32_t* corner = &mesh->cpu_indices[3u * triangle];
	const int       row    = (int)floorf(mesh->cpu_vertices[corner[0]].component + 0.5f);
	if (row < 0 || row >= (int)rows->rows || rows->group[row] != leader || rows->hidden[row])
		return AERON_GLTF_NO_MATERIAL;
	const uint32_t primitive = mesh->cpu_prims[corner[0]];
	const uint32_t material =
		primitive < mesh->total_prim_count ? rows->materials[primitive] : AERON_GLTF_NO_MATERIAL;
	if (material >= mesh->material_count || (mesh->cpu_materials[material].tag_groups & hidden_tag_groups))
		return AERON_GLTF_NO_MATERIAL;
	return material;
}

/* Fills the UV, the material and the button of `out` for a point on
 * `triangle`. `u` and `v` are the barycentric weights of its second and
 * third corners. */
static void pick_finish(const AeronSceneMesh* mesh, const PickRows* rows, uint32_t triangle, float u, float v,
						AeronSceneMeshPick* out) {
	const uint32_t* corner = &mesh->cpu_indices[3u * triangle];
	out->material          = rows->materials[mesh->cpu_prims[corner[0]]];
	out->button            = -1;
	for (int axis = 0; axis < 2; axis++) {
		const float value = (1.0f - u - v) * mesh->cpu_uvs[corner[0]][axis] +
							u * mesh->cpu_uvs[corner[1]][axis] + v * mesh->cpu_uvs[corner[2]][axis];
		/* Like XWAU, only wrap coordinates outside 0..1. A point exactly on
		 * the texture's edge, such as the nearest point to a fingertip past
		 * the edge, must stay on that edge. */
		out->uv[axis] = value >= 0.0f && value <= 1.0f ? value : value - floorf(value);
	}
	const AeronSceneMeshPickMaterial* material = &mesh->cpu_materials[out->material];
	out->has_buttons                           = material->button_count > 0;
	for (uint32_t b = 0; b < material->button_count; b++) {
		const AeronGltfButton* button = &mesh->buttons[material->button_first + b];
		if (out->uv[0] >= button->rect[0] && out->uv[0] <= button->rect[2] && out->uv[1] >= button->rect[1] &&
			out->uv[1] <= button->rect[3]) {
			out->button = (int)(material->button_first + b);
			break;
		}
	}
}

static int pick_ready(const AeronSceneMesh* mesh) {
	return mesh && mesh->button_count && mesh->cpu_vertices && mesh->cpu_indices && mesh->cpu_uvs &&
		   mesh->row_count != 0;
}

int AeronSceneMesh_Pick(const AeronSceneMesh* mesh, const AeronSceneMeshTable* table, uint32_t variant,
						uint32_t hidden_tag_groups, const float origin[3], const float direction[3],
						float max_distance, AeronSceneMeshPick* out) {
	/* One scratch for the tree's queries: the picking runs on one thread. */
	static AeronFaceBvhScratch scratch;
	if (!pick_ready(mesh) || !out || !(dot3(direction, direction) > 0.0f) || !(max_distance > 0.0f))
		return 0;
	const uint32_t triangle_count = mesh->index_count / 3u;
	PickRows       rows;
	pick_rows(mesh, table, variant, &rows);

	float    best          = max_distance;
	uint32_t best_triangle = UINT32_MAX;
	float    best_u = 0.0f, best_v = 0.0f;
	for (uint32_t leader = 0; leader < rows.rows; leader++) {
		if (rows.group[leader] != leader)
			continue;
		float local_origin[3], local_direction[3];
		if (!ray_to_row(pick_row_transform(table, &rows, leader), origin, direction, local_origin,
						local_direction))
			continue;
		const uint32_t* candidates      = NULL;
		uint32_t        candidate_count = triangle_count;
		if (rows.use_tree) {
			AeronFaceBvhSlab slabs[3];
			ray_slabs(local_origin, local_direction, best, slabs);
			const uint32_t count = AeronFaceBvh_CollectSlabs(mesh->render_bvh, slabs, 3, &scratch);
			if (count != UINT32_MAX) {
				candidates      = scratch.indices;
				candidate_count = count;
			}
		}
		for (uint32_t c = 0; c < candidate_count; c++) {
			const uint32_t triangle = candidates ? candidates[c] : c;
			const uint32_t material =
				pick_triangle_material(mesh, &rows, leader, hidden_tag_groups, triangle);
			if (material == AERON_GLTF_NO_MATERIAL || mesh->cpu_materials[material].see_through)
				continue;
			const uint32_t* corner = &mesh->cpu_indices[3u * triangle];
			float           distance, u, v;
			if (ray_triangle(local_origin, local_direction, mesh->cpu_vertices[corner[0]].pos,
							 mesh->cpu_vertices[corner[1]].pos, mesh->cpu_vertices[corner[2]].pos, &distance,
							 &u, &v) &&
				distance >= 0.0f && distance < best) {
				best          = distance;
				best_triangle = triangle;
				best_u        = u;
				best_v        = v;
			}
		}
	}
	if (best_triangle == UINT32_MAX)
		return 0;

	memset(out, 0, sizeof *out);
	out->distance = best;
	for (int axis = 0; axis < 3; axis++)
		out->point[axis] = origin[axis] + direction[axis] * best;
	pick_finish(mesh, &rows, best_triangle, best_u, best_v, out);
	return 1;
}

/* Moves a point into the local frame of a mesh table row. `inverse_size`
 * gets an upper bound on how much the row's inverse can stretch a distance:
 * the Frobenius norm of its 3x3 part. Returns 0 when the row can't be
 * inverted. */
static int point_to_row(const float row[3][4], const float point[3], float out[3], float* inverse_size) {
	float inverse[3][3];
	cross3(row[1], row[2], inverse[0]);
	cross3(row[2], row[0], inverse[1]);
	cross3(row[0], row[1], inverse[2]);
	const float determinant = dot3(row[0], inverse[0]);
	if (!(fabsf(determinant) > 1e-12f))
		return 0;
	const float moved[3] = { point[0] - row[0][3], point[1] - row[1][3], point[2] - row[2][3] };
	float       size     = 0.0f;
	for (int axis = 0; axis < 3; axis++) {
		const float column[3] = { inverse[0][axis], inverse[1][axis], inverse[2][axis] };
		out[axis]             = dot3(column, moved) / determinant;
		size += dot3(column, column);
	}
	*inverse_size = sqrtf(size) / fabsf(determinant);
	return 1;
}

/* Finds the point of triangle abc nearest to p, as the barycentric weights
 * of b and c (Ericson, Real-Time Collision Detection, 5.1.5). */
static void nearest_on_triangle(const float p[3], const float a[3], const float b[3], const float c[3],
								float* u, float* v) {
	const float ab[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
	const float ac[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
	const float ap[3] = { p[0] - a[0], p[1] - a[1], p[2] - a[2] };
	const float d1 = dot3(ab, ap), d2 = dot3(ac, ap);
	*u = *v = 0.0f;
	if (d1 <= 0.0f && d2 <= 0.0f)
		return;
	const float bp[3] = { p[0] - b[0], p[1] - b[1], p[2] - b[2] };
	const float d3 = dot3(ab, bp), d4 = dot3(ac, bp);
	if (d3 >= 0.0f && d4 <= d3) {
		*u = 1.0f;
		return;
	}
	const float vc = d1 * d4 - d3 * d2;
	if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
		*u = d1 / (d1 - d3);
		return;
	}
	const float cp[3] = { p[0] - c[0], p[1] - c[1], p[2] - c[2] };
	const float d5 = dot3(ab, cp), d6 = dot3(ac, cp);
	if (d6 >= 0.0f && d5 <= d6) {
		*v = 1.0f;
		return;
	}
	const float vb = d5 * d2 - d1 * d6;
	if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
		*v = d2 / (d2 - d6);
		return;
	}
	const float va = d3 * d6 - d5 * d4;
	if (va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f) {
		const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
		*u            = 1.0f - w;
		*v            = w;
		return;
	}
	const float sum = va + vb + vc;
	/* A degenerate triangle: use its first corner. */
	if (!(fabsf(sum) > 1e-30f))
		return;
	*u = vb / sum;
	*v = vc / sum;
}

int AeronSceneMesh_Nearest(const AeronSceneMesh* mesh, const AeronSceneMeshTable* table, uint32_t variant,
						   uint32_t hidden_tag_groups, const float point[3], float max_distance,
						   AeronSceneMeshPick* out) {
	static AeronFaceBvhScratch scratch;
	if (!pick_ready(mesh) || !out || !(max_distance > 0.0f))
		return 0;
	const uint32_t triangle_count = mesh->index_count / 3u;
	PickRows       rows;
	pick_rows(mesh, table, variant, &rows);

	float    best          = max_distance;
	uint32_t best_triangle = UINT32_MAX;
	float    best_u = 0.0f, best_v = 0.0f, best_point[3] = { 0.0f, 0.0f, 0.0f };
	for (uint32_t leader = 0; leader < rows.rows; leader++) {
		if (rows.group[leader] != leader)
			continue;
		const float (*transform)[4] = pick_row_transform(table, &rows, leader);
		float local[3], inverse_size;
		if (!point_to_row(transform, point, local, &inverse_size))
			continue;
		const uint32_t* candidates      = NULL;
		uint32_t        candidate_count = triangle_count;
		if (rows.use_tree) {
			/* A box in the row's frame that holds every point within `best`
			 * of the query point. */
			const float      reach    = best * inverse_size;
			AeronFaceBvhSlab slabs[3] = { { { 1.0f, 0.0f, 0.0f }, local[0] - reach, local[0] + reach },
										  { { 0.0f, 1.0f, 0.0f }, local[1] - reach, local[1] + reach },
										  { { 0.0f, 0.0f, 1.0f }, local[2] - reach, local[2] + reach } };
			const uint32_t   count    = AeronFaceBvh_CollectSlabs(mesh->render_bvh, slabs, 3, &scratch);
			if (count != UINT32_MAX) {
				candidates      = scratch.indices;
				candidate_count = count;
			}
		}
		for (uint32_t c = 0; c < candidate_count; c++) {
			const uint32_t triangle = candidates ? candidates[c] : c;
			const uint32_t material =
				pick_triangle_material(mesh, &rows, leader, hidden_tag_groups, triangle);
			if (material == AERON_GLTF_NO_MATERIAL || !mesh->cpu_materials[material].button_count)
				continue;
			const uint32_t* corner = &mesh->cpu_indices[3u * triangle];
			const float*    a      = mesh->cpu_vertices[corner[0]].pos;
			const float*    b      = mesh->cpu_vertices[corner[1]].pos;
			const float*    cc     = mesh->cpu_vertices[corner[2]].pos;
			float           u, v, at[3], moved[3];
			nearest_on_triangle(local, a, b, cc, &u, &v);
			for (int axis = 0; axis < 3; axis++)
				at[axis] = a[axis] + u * (b[axis] - a[axis]) + v * (cc[axis] - a[axis]);
			/* Measure the distance in the model's frame, in case the row
			 * scales. */
			for (int axis = 0; axis < 3; axis++)
				moved[axis] = transform[axis][0] * at[0] + transform[axis][1] * at[1] +
							  transform[axis][2] * at[2] + transform[axis][3] - point[axis];
			const float distance = sqrtf(dot3(moved, moved));
			if (distance < best) {
				best          = distance;
				best_triangle = triangle;
				best_u        = u;
				best_v        = v;
				for (int axis = 0; axis < 3; axis++)
					best_point[axis] = point[axis] + moved[axis];
			}
		}
	}
	if (best_triangle == UINT32_MAX)
		return 0;

	memset(out, 0, sizeof *out);
	out->distance = best;
	memcpy(out->point, best_point, sizeof best_point);
	pick_finish(mesh, &rows, best_triangle, best_u, best_v, out);
	return 1;
}
