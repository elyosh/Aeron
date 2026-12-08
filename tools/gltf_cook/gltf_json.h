/*
 * Reads the JSON of a glTF model file without its buffers: the whole file
 * for a .gltf, and only the header and the JSON chunk for a .glb. The tools
 * use it to read the materials and the model root of cooked models, which
 * can be large.
 */
#ifndef AERON_GLTF_JSON_H
#define AERON_GLTF_JSON_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns the JSON of the model file at `path`, 0-terminated, and sets
 * `*size` to its length without the 0. A file that starts with the GLB
 * magic is read as a GLB. Returns NULL if the file can't be read, or if it
 * is a GLB whose header or JSON chunk is malformed. Free it with free(). */
char* GltfJson_Read(const char* path, size_t* size);

#ifdef __cplusplus
}
#endif

#endif /* AERON_GLTF_JSON_H */
