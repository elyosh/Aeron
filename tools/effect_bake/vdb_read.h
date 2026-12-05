/*
 * Minimal OpenVDB reader for EmberGen's exports: reads grids into dense arrays, without the OpenVDB library.
 *
 * Supports only what EmberGen 1.2.13 writes: file version 222 or later, grids written one after another, no
 * compression (no zip, no Blosc, no masked inactive values), float or vec3s trees with the standard 5_4_3
 * layout in half or full floats, and transforms that only scale and translate. Anything else fails with an
 * error that says what. Each grid's simulation_time comes from its metadata, which EmberGen writes.
 */
#ifndef VDB_READ_H
#define VDB_READ_H

#include <stddef.h>
#include <stdint.h>

typedef struct VdbDense {
	char   name[64];
	int    channels;        /* 1 for a float grid, 3 for vec3s */
	int    lo[3], size[3];  /* index box read: lo to lo + size - 1 */
	float* values;          /* size[0] x size[1] x size[2] x channels, x slowest, like numpy's [x, y, z] */
	/* With in_halves set, the values are in `halves` instead, in the same order, and `values` isn't used
	 * (vdb_read_dense_reuse_halves). */
	uint16_t* halves;
	int       in_halves;
	double    voxel[3];        /* voxel size in world units */
	double    translation[3];  /* world position of index (0, 0, 0) */
	double    simulation_time; /* from the grid's metadata, -1 if missing */
	size_t    capacity;        /* number of floats allocated in values */
	size_t    half_capacity;   /* number of halves allocated in halves */
} VdbDense;

/* Reads the grids named names[0..count-1] from the VDB file at path into out[0..count-1], over the index box
 * lo .. lo + size - 1. Voxels outside the grid's tree get its background value. With size 0, 0, 0, the box
 * size is the grid's original_texture_resolution (EmberGen writes it). Returns 1, or 0 with a message in err.
 * Only the requested grids are read in full; for the others, only the tree structure is read, not the
 * values. */
int vdb_read_dense(const char* path, const char* const* names, int count, const int lo[3], const int size[3],
				   VdbDense* out, char* err, size_t err_size);

/* Same as vdb_read_dense, but reuses the values arrays of a previous read into out (or a zeroed out),
 * reallocating them only when too small. */
int vdb_read_dense_reuse(const char* path, const char* const* names, int count, const int lo[3],
						 const int size[3], VdbDense* out, char* err, size_t err_size);

/* Same as vdb_read_dense_reuse, but a grid whose halves[k] is set keeps its values as half floats when the
 * file stores them so, as EmberGen does: they go to out[k].halves, and out[k].in_halves is set. That takes
 * half the memory and keeps the values, except the background and the root's tiles, which the file stores in
 * full floats and which are rounded to halves. */
int vdb_read_dense_reuse_halves(const char* path, const char* const* names, const int* halves, int count,
								const int lo[3], const int size[3], VdbDense* out, char* err,
								size_t err_size);

void vdb_dense_free(VdbDense* d);

#endif
