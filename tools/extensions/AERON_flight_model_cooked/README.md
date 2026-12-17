# AERON_flight_model_cooked

`AERON_flight_model_cooked` holds the data that `aeron_gltf_cook` adds to an
[AERON_flight_model](../AERON_flight_model/README.md) asset for the game:
texture locations, precomputed simulation and render data, levels of detail,
and baked probes. Only the cooker writes it, and only cooked files contain
it. A cooked file lists it in `extensionsRequired`, because its textures can
only be found through it, and lists both extensions in `extensionsUsed`.
Source files contain neither this extension nor its fields.

It extends:
- the model root node: `renderData`, `lodData`, `probeData`,
  `emissiveLightData` and `shipLightLooks`;
- component nodes: `simulationData`;
- textures: their atlas image and page.

Each object has a schema that describes every field:
[node](node.AERON_flight_model_cooked.schema.json) and
[texture](texture.AERON_flight_model_cooked.schema.json).

## Textures and images

Each glTF image is a KTX2 array of atlas pages, stored in a buffer view.
An image holds one channel: base colour, normal, metallic-roughness or
emissive, depending on the material slot that references it. A texture
has no `source` of its own. Its `AERON_flight_model_cooked` object gives
its image and page:

- `source`: the image index;
- `layer`: the page in that image, 0 to 4095;
- `maxLod`: optional, the deepest mip level the texture may sample (0 to
  14). A texture packed on a shared page stops at this level, so its
  neighbours do not bleed into it. A texture alone on its page has none.
  Without it, there is no limit.

`KHR_texture_transform` on the material's texture info places the texture
within its page.

A model loads an image when the material of one of its primitives
references it, or when a material variant that the model shows references
it (through `KHR_materials_variants`, for the markings values in use). In
a channel that no primitive's own material uses, every image is loaded.
The cooker packs the pages that only some variants use into separate
images, one per set of variants, so a model loads only the skins it shows.

## Simulation and render data

This is precomputed acceleration data. Loaders verify it in linear time.
When it is missing, they build it themselves and print a warning.
Malformed or stale data fails the load.

- Component `simulationData`: `{ "version": 1, "bufferView": N,
  "topologyHash": "<16 lower-case hex digits>" }`. It covers the
  component's simulation topology (the collision child's mesh, otherwise the
  render mesh) as the loader builds it: positions in metres in the Aeron
  frame, degenerate triangles dropped, triangle order preserved.
- Model root `renderData`: `{ "version": 1, "bufferView": N, "meshHash":
  "<16 lower-case hex digits>" }`. It covers the merged render triangles in
  final index order (opaque, mask, blend). Control meshes are part of it,
  at rest. The loader gives the controls their mesh-table rows, so cooking
  doesn't change them.

`topologyHash` is XXH64 (seed 0) of these little-endian values:
`position_count` (u32), every position (3 x f32), `triangle_count` (u32),
then the three position indices of every triangle (3 x u32). `meshHash`
hashes the render vertex positions the same way, with the index count (u32)
in place of the triangle count.

The buffer view contains exactly the following, little-endian:

```text
u32 version = 1, u32 face_count, u32 unique_vertex_count, u32 node_count, u32 sample_count
node[node_count]: f32 min[3], f32 max[3], f32 max_inv_dominant, u32 first_or_child, u32 count
u32 face_order[face_count]
u32 sample[sample_count]
```

The nodes form a bounding volume hierarchy over the triangles. Node 0 is
the root. An internal node (`count == 0`) has its two children at
`first_or_child` and `first_or_child + 1`, both stored after it. A leaf
covers `count` entries of `face_order`, starting at `first_or_child`.
Bounds are the raw triangle bounds. `max_inv_dominant` is the largest
`1 / max(|nx|, |ny|, |nz|)` over the node's triangles. Games expand a node
by their own plane tolerance times this value. Render data stores 0 in
`max_inv_dominant`, sets `sample_count = 0`, and stores the render vertex
count in `unique_vertex_count`.

For simulation data, the unique vertices are the topology positions with
bitwise-equal duplicates removed, keeping the first occurrence. The sample
holds up to 256 unique-vertex indices in farthest-point order. The first
one is the lexicographically smallest position. Each next one is the
vertex with the largest minimum squared distance to the vertices already
picked, with the lowest index winning ties. A game that needs fewer
samples uses a prefix.

## lodData

`lodData` holds the model's levels of detail: simpler versions of the
merged render triangles that the game draws when the model is small on
screen. The cooker generates them, unless the root's
[`lods.generate`](../AERON_flight_model/README.md) is false or the model has
fewer than 300 triangles. Without `lodData` the model is always drawn in
full. The game draws each instance at the coarsest level whose error, seen
from the camera, covers at most a set number of pixels.

The `lodData` levels can't use a ship light's lightmap. A model with a ship
light has its own lower levels in `emissiveLightData`, which can
([flight_emissive_light.h](../../../include/aeron/asset/flight_emissive_light.h),
the `LEVELS` flag). The game draws those in place of the `lodData` levels
that add no vertices, and still draws the `lodData` levels that add some.

```json
"lodData": { "version": 1, "bufferView": 244, "meshHash": "c8a2caaa99132ad6" }
```

`meshHash` is the same hash as `renderData`'s. Level data made for other
triangles is ignored with a warning, and the model is drawn in full.

The buffer view contains exactly the following, little-endian:

```text
char magic[4] = "ALOD", u32 version = 1, u32 level_count, u32 vertex_count
level[level_count]: f32 error, u32 index_count, u32 class_count[6], u32 added_vertex_count
then for each level: u32 index[index_count], added_vertex[added_vertex_count]
added_vertex: u32 source, u32 primitive, f32 uv[2], f32 normal[3], f32 tangent[4]
```

- Levels go from the most detailed to the coarsest, at most 3.
  `vertex_count` is the number of merged render vertices.
- `error` is the largest distance between the level's surface and the full
  model's, in metres.
- `class_count` gives the level's index counts in the order of the merged
  triangles: opaque, the opaque triangles with a screen material, mask, the
  mask ones with a screen material, blend, and the blend ones with a screen
  material. Each class's screen triangles end it.
- An added vertex has the position and component of merged vertex
  `source`, and its own primitive (its material), UV, normal and tangent.
  As in the merged vertices, the tangent's w is the sign of the bitangent.
  The cooker's coarsest level gives most of its triangles three added
  vertices. The triangles of its brightest emitters use merged vertices.
- The added vertices of all levels follow the merged vertices, level after
  level, and the indices number them in that order. A level uses only the
  merged vertices and the added vertices of levels up to its own.

## Ship lights

A ship light is baked without the parts that a profile hides, and with the
materials of one skin. The light in `emissiveLightData` is for the `Default`
profile and the model's own materials. A ship can also have lights for other
profiles and skins, in the array `shipLightLooks`. Each one is a reference
like `emissiveLightData`, with these fields:

- `shipLight`: the version of the bake;
- `key`: identifies the bake;
- `hidden`: the component indices of the parts that were left out of the
  bake;
- `variants`: optional, the indices of the `KHR_materials_variants` variants
  that the light is for. The light was baked with the materials of the first
  one, and the others give nearly the same light. A light without `variants`
  is for the model's own materials and for every variant that no other light
  with the same `hidden` lists.

The renderer draws a ship with the light whose `hidden` is closest to the
parts that the ship hides. When several lights are equally close, it takes
the one that lists the variant that the ship shows, or else one without
`variants`. A ship light from an older version has no `key`, and may not
have `hidden`.

```json
"emissiveLightData": { "version": 1, "bufferView": 245, "meshHash": "c8a2caaa99132ad6",
                       "shipLight": 7, "key": "82c5a2046c22a97ab5b6c3d86d602cf6",
                       "hidden": [41, 42] },
"shipLightLooks": [
  { "version": 1, "bufferView": 246, "meshHash": "c8a2caaa99132ad6", "shipLight": 7,
    "key": "a225dd153e92389caabcca18e0c86ac7", "hidden": [7, 14, 39] },
  { "version": 1, "bufferView": 247, "meshHash": "c8a2caaa99132ad6", "shipLight": 7,
    "key": "f2e7f7d6a8dc8f05385b3df66592f1c8", "hidden": [41, 42], "variants": [2, 5, 7] }
]
```

## probeData

`probeData` holds the probes that an authoring tool baked, together with
the layout used for the bake, so the images and the layout always match.
`aeron_gltf_cook --probes <dir>` writes it from a probes bake folder:
`bake.json` holds the layout, and `probes.ktx2` and `grid.ktx2` hold the
images.

```json
"probeData": {
  "version": 1, "cubes": 12, "grid": 13,
  "intensity": 1, "diffuseStrength": 1, "specularStrength": 1,
  "gridBox": { "center": [0, 173.7, -115.3], "size": [133.3, 86.3, 21.3] },
  "gridResolution": [32, 21, 4],
  "keyLightShadow": 0.7,
  "probes": [
    { "center": [53.4, 144.9, -115.3], "size": [33.3, 36.0, 26.6], "shape": "box", "falloff": 0.2,
      "parallaxCenter": [0.1, 173.7, -115.3], "parallaxSize": [133.3, 86.3, 21.3], "parallaxShape": "box" }
  ]
}
```

Positions and sizes are in metres, in the Aeron frame (the model frame:
x, y, z along the game's model axes). Boxes are aligned with the frame's axes.

- `cubes`: the buffer view of a KTX2 array of square BC6H or RGBA16F cube
  maps, one per probe (layer k is probe k), with mips for roughness;
- `grid`: the buffer view of a KTX2 image with one RGBA16F level of
  6 rx by ry rz texels. Point (x, y, z) uses column 6 x + f and row
  y + ry z, for f = 0 to 5. RGB is the irradiance / pi toward +x, -x, +y,
  -y, +z, -z (in that order of f), and A is the luminance of the mean
  radiance;
- `intensity` (0 to 64), `diffuseStrength` and `specularStrength` (0 to
  4): optional, default 1, scale the probes' light;
- `gridBox`: `center` and `size` (full extent) of the box that the grid
  lights fully. Outside the box, the grid's light fades out over one point
  spacing;
- `gridResolution`: points per axis, 2 to 64, placed at (i + 1) /
  (resolution + 1) of the box;
- `keyLightShadow`: optional, 0 to 1, default 0.7. When the scene's key
  light (such as a hangar's ceiling light) is in the bake, this is the part
  of the probe light that the key light's shadow removes;
- `probes`: 1 to 42 probes. Each has `center`, `size` (full extent, or the
  axes of an ellipsoid), `shape` (`box` or `ellipsoid`), `falloff` (above
  0, at most 1: the outer fraction of the influence volume over which the
  probe's weight falls to 0), `parallaxSize` and `parallaxShape` (the
  volume that its reflections are projected on), and optional
  `parallaxCenter` (default `center`).

Images that do not match the layout fail the load.

Unknown fields are ignored.
