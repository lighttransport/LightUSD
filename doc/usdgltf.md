# glTF import (usdGLTF)

`.gltf` and `.glb` files (glTF 2.0) load as USD layers wherever a layer can be
loaded: as the root of a composed stage, through references, payloads and
sublayers, from memory, and as USDZ package entries. They also import through
the native import C API (`lightusd_import_file` / `lightusd_import_memory`,
format `LIGHTUSD_IMPORT_GLTF = 4`; `AUTO` picks it by the `.gltf` / `.glb`
extension or the GLB magic). The reader is `src/reader/gltf-reader.cc`, built
with `LIGHTUSD_WITH_GLTF` (default ON, needs `LIGHTUSD_WITH_USDOBJ`).

```usda
#usda 1.0
def SkelRoot "Character" (
    references = @rig.glb@
)
{
}
```

Parsing uses the vendored [tinygltf v3](https://github.com/syoyo/tinygltf)
(`src/external/tinygltf`, MIT, C11; see `UPSTREAM.txt`). Its arena allocator
is charged to the importer's memory budget (`max_memory`), index and byte
ranges are validated, and tinygltf neither touches the filesystem nor decodes
images:

- external buffers are read through the importer's `open` / `read` hooks (the
  C API's resolver, or a USDZ package's entries), relative to the source.
  Without hooks the local filesystem is used below the source's directory,
  as for OBJ. URIs are percent-decoded; absolute and `..` URIs are refused.
- images are never decoded. External images are read the same way
  (`ReadTexture`, deduplicated) and authored with their resolved identifier;
  embedded images (GLB `bufferView`, base64 `data:` URIs) become generated
  assets `textures/<source stem>_<image name>.<ext>`. Both are retained in the
  layer's `imported_assets`, so a C API stage saves them beside a USDA/USDC
  layer and packages them into a USDZ.

## Layout

The layer has `defaultPrim = "World"`, `metersPerUnit = 1` and glTF's native
`upAxis = "Y"`. With the import option `up_axis = "Z"` given explicitly (C API
`settings_json` `{"up_axis":"Z"}`, Python `up_axis="Z"`), `/World` gets
`xformOp:rotateX = 90` and the layer `upAxis = "Z"`. (The import default
`up_axis` "Z" of OBJ/URDF/MJCF does not apply to glTF.)

| Path | Content |
|---|---|
| `/World` | Xform, or SkelRoot when there is a skin or a morph target; `kind = "component"` |
| `/World/<node>/<child node>...` | Xform per scene node: `xformOp:transform` for a static `matrix`, otherwise `translate` / `orient` / `scale` (only the non-identity ones; time-sampled when animated) |
| `/World/<node>/<mesh>` (`<mesh>_<k>`) | one `Mesh` per primitive (several primitives: `_0`, `_1`, ...), bound to its material |
| `/World/<node>/<camera>`, `<light>` | Camera, DistantLight / SphereLight |
| `/World/Materials/<material>` | Material + `PreviewSurface` and its texture shaders |
| `/World/Skeletons/<skin>` | Skeleton (+ `Anim` SkelAnimation) per skin; `Morph` for unskinned morphed meshes |
| `/World/Skinned/<node>` | skinned meshes (glTF ignores a skinned mesh node's transform; joints place the vertices) |

Names are made valid identifiers and unique among siblings; the original
glTF name is kept as `displayName` when it changed. Child nodes claim their
names before the node's mesh/camera/light. A mesh used by several nodes is
converted once per node. Only the default scene (or the first) is imported.

## Mapping

| glTF | USD |
|---|---|
| primitive `TRIANGLES` / `TRIANGLE_STRIP` / `TRIANGLE_FAN` | triangles (`faceVertexCounts` all 3; strips and fans converted), `subdivisionScheme = "none"`, `extent` |
| `POSITION`, `NORMAL` | `points`, `normals` (vertex) |
| `TEXCOORD_0`, `TEXCOORD_n` | `primvars:st`, `primvars:st<n>` (texCoord2f, vertex), `v' = 1 - v` |
| `COLOR_0` | `primvars:displayColor` (+ `primvars:displayOpacity` for VEC4), vertex |
| accessors | `byteStride`, normalized and non-normalized integer components (`KHR_mesh_quantization`), sparse accessors |
| `JOINTS_n` / `WEIGHTS_n` | `primvars:skel:jointIndices` / `jointWeights` (vertex, `elementSize` 4 per set, indices remapped to the Skeleton's parent-first order, weights normalized), `skel:skeleton`, identity `geomBindTransform` |
| skin | Skeleton: `joints` from the node hierarchy, `bindTransforms` = inverse of `inverseBindMatrices`, `restTransforms` from the nodes (a root joint's rest transform includes its non-joint ancestors) |
| morph targets (`POSITION`) | one `BlendShape` per target under the mesh (non-zero offsets), `skel:blendShapes`; channel names from `mesh.extras.targetNames`, unique in the scene; default weights from `node.weights` / `mesh.weights` |
| animation (the first one) | joints: SkelAnimation translations / rotations / scales; `weights`: `blendShapeWeights`; other nodes: time-sampled xformOps |
| material `pbrMetallicRoughness` | `UsdPreviewSurface`: `diffuseColor` (factor, or texture × factor via `inputs:scale`), `metallic` / `roughness` (factors, or texture B / G channels) |
| `normalTexture` | `inputs:normal` (`scale` / `bias` map to [-1, 1], XY × `normalTexture.scale`) |
| `occlusionTexture` | `inputs:occlusion` from R (`1 + strength (R - 1)`) |
| `emissiveFactor` / `emissiveTexture`, `KHR_materials_emissive_strength` | `emissiveColor` (× strength) |
| `alphaMode` `MASK` / `BLEND` | `opacity` (baseColor alpha or texture `a`), `opacityThreshold = alphaCutoff` for MASK; OPAQUE authors no opacity |
| `doubleSided` | `doubleSided = true` on the bound meshes |
| textures | `UsdUVTexture` (`sourceColorSpace` sRGB for base color / emissive, raw otherwise; sampler wrap `repeat` / `clamp` / `mirror`) fed by `UsdPrimvarReader_float2` (`st` or `st<n>` for `texCoord`) |
| `KHR_texture_transform` | `UsdTransform2d` between reader and texture, with the transform converted to the flipped V (`translation = (ox + sin(r) sy, 1 - oy - cos(r) sy)`); its `texCoord` override is honoured |
| `KHR_materials_ior`, `KHR_materials_clearcoat` | `inputs:ior`; `inputs:clearcoat` / `clearcoatRoughness` (factors only; clearcoat textures are reported as a warning) |
| camera | `Camera`: perspective `focalLength` from `yfov` (vertical aperture 20.955, horizontal = × `aspectRatio`), orthographic apertures from `xmag` / `ymag` (tenths of a unit), `clippingRange` (`zfar` absent: 1e6) |
| `KHR_lights_punctual` | `DistantLight`; point / spot: `SphereLight` with `treatAsPoint`, spot adds `ShapingAPI` (`cone:angle` = outer angle, `cone:softness` = (outer − inner) / outer). `intensity` (cd / lux) and `color` are authored as is |

Animation is sampled at the union of the keyframe times and a 24 fps grid
(`timeCodesPerSecond = 24`, time code = seconds × 24; keys within 1e-3 of a
frame are snapped to it). LINEAR is exact at the samples (rotations are
slerped); STEP and CUBICSPLINE are evaluated exactly at the samples and USD
interpolates linearly between them (reported as feature
`animation_interpolation` = `approximated`). At most 100000 samples (and
2e8 / node count) are kept.

## Diagnostics and policies

Warnings go to the layer load warnings and the import report
(`doc/import-report.md`); `unsupported_policy` (`warn` / `error` /
`preserve`) applies to:

| Feature / code | When |
|---|---|
| `<extension name>` / `gltf.unsupported_extension` | an `extensionsUsed` entry that is not mapped (for example `KHR_materials_transmission`, `KHR_texture_basisu`, `EXT_meshopt_compression`). An unmapped `extensionsRequired` entry always fails the import |
| `primitive_mode` / `gltf.unsupported_primitive_mode` | POINTS / LINES / LINE_LOOP / LINE_STRIP primitives (skipped) |
| `animations` / `gltf.extra_animations` | animations after the first |

Other warnings: `gltf.parse_warning` (tinygltf spec-conformance warnings),
`gltf.texture_unresolved`, `gltf.no_position`, `gltf.partial_triangle`,
`gltf.joint_index`, `gltf.animation_path`, `gltf.extra_scenes`,
`gltf.clearcoat_texture`, `gltf.singular_bind`, `gltf.animation_truncated`.

Malformed input fails cleanly: GLB framing, JSON, out-of-range indices and
byte ranges (tinygltf's validation and the importer's own accessor checks),
non-finite values, node cycles or shared children, `max_input` /
`max_memory` (`LIGHTUSD_ERR_RESOURCE_LIMIT`) and cancellation through the
progress callback (`LIGHTUSD_ERR_CANCELLED`). Report counts: `nodes`,
`meshes` (Mesh prims), `materials`, `textures`, `skeletons`,
`animation_samples`.

Not imported: vertex-color multiplication in the material (displayColor is
authored but not wired), tangents, morph target normals/tangents, KTX2/WebP
texture sources, Draco/meshopt compression, material variants, animation of
non-joint ancestors of a skeleton's root (their rest transform is used),
multiple scenes, textures' min/mag filters.

## Verification

`tests/gltf` (ctest label `gltf`); `make_assets.py` regenerates the fixtures
with Blender 5.x.

- `core_test_gltf_reader`: the fixtures (hierarchy and transforms, vertex
  counts, materials and texture paths, skins, morph targets, node animation,
  camera and light), hand-written documents (interleaved quantized UVs,
  strips/fans, sparse morph targets, `KHR_texture_transform`, unsupported
  extensions under each policy), resolver hooks, malformed / truncated GLBs,
  budget and cancellation, layer-registry and USDZ package loading.
- `core_test_gltf_import_c`: the import C API (format selection, report,
  generated textures saved beside a USDA layer, policies, limits).
- `tool-gltf-skin-blender`, `tool-gltf-morph-blender`: `skin_compare` evaluates
  LightUSD's UsdSkel deformation and compares it with Blender's evaluation of
  the same scenes (`rig_ref.txt`, `morph_ref.txt`) at frames 1–24.
- `tool-gltf-blender-usd` (with `LIGHTUSD_BLENDER`): world bounds of each
  fixture vs Blender's glTF import exported to USD, both read with Blender's
  bundled `pxr`.
