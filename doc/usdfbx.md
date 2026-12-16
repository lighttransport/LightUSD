# FBX import (usdFBX)

`.fbx` files load as USD layers wherever a layer can be loaded: as the root
layer, through references and payloads, and inside packages, and through the
native import API (`lightusd_import_file` / `lightusd_import_memory` with
`LIGHTUSD_IMPORT_FBX`, or AUTO by the `.fbx` extension or the binary magic;
Python `lightusd.load(..., format="fbx")`). The reader is LightUSD's own FBX
parser (`src/reader/fbx/`, Apache-2.0, no third-party FBX code) plus the
USD authoring in `src/reader/fbx-reader.cc`, built with `LIGHTUSD_WITH_USDFBX`
(default ON; the old `LIGHTUSD_WITH_UFBX` option is honoured with a
deprecation warning).

```usda
#usda 1.0
def SkelRoot "Character" (
    references = @rig.fbx@
)
{
}
```

## Parser

- Binary FBX 7.x (7000-7999): 32-bit record offsets, and 64-bit offsets from
  7500; property types `Y C I F D L f d l i b S R`; arrays raw or
  zlib-compressed (a small bounded inflate, `fbx-inflate.cc`).
- ASCII FBX 7.x (`*N { a: ... }` arrays, quoted strings, bare words,
  base64 `Content`).
- Older (6.x and earlier) files are rejected with an error.

Every record offset, length and count is checked against the buffer before
use; arrays are decoded on demand into buffers whose size is charged to the
import memory budget first (a declared size must also be plausible for the
bytes present: at most ~1032:1 for deflate). Parsing is iterative; nesting
deeper than `max_depth` (default 64) fails. Malformed input fails with an
`FBX: ...` error; it never over-allocates. Numeric conversions saturate.

## Mapping

The layer is Y-up in meters (`upAxis = "Y"`, `metersPerUnit = 1`,
`defaultPrim = "World"`). GlobalSettings `CoordAxis` / `UpAxis` /
`FrontAxis` (with signs) and `UnitScaleFactor` become one root conversion
applied above the top-level nodes (the same result as ufbx's
`target_axes = right-handed Y-up`, `target_unit_meters = 1`,
`ADJUST_TRANSFORMS`, which the previous reader used).

Node transforms follow the FBX chain
`T * Roff * Rp * Rpre * R * Rpost^-1 * Rp^-1 * Soff * Sp * S * Sp^-1`
with `RotationOrder` (pre/post rotation and the order only when
`RotationActive`), geometric transforms for geometry, and `InheritType`
RSrs and Rrs (RrSs is approximated as RSrs and reported). Property values
come from the object's `Properties70`, then its class template in
`Definitions`.

| FBX | USD |
|---|---|
| mesh node | `/World/Geometry/<name>` Mesh: points in world space at bind time, polygons as written (faces with fewer than 3 vertices dropped), `subdivisionScheme = "none"` |
| LayerElementNormal / UV / Color | face-varying indexed primvars: `primvars:normals`, `primvars:st` (first UV set), `primvars:st1`, `st2`, ... (further sets), `primvars:displayColor` (+ `displayOpacity` when alpha is not 1). Mappings ByPolygonVertex, ByControlPoint/ByVertice, ByPolygon, AllSame; references Direct and IndexToDirect |
| LayerElementMaterial + Material | `/World/Materials/<name>` UsdPreviewSurface (the OBJ importer's material network): diffuse (DiffuseColor * DiffuseFactor), opacity (Opacity, or 1 - TransparencyFactor), emissive, metallic/roughness (Blender's ReflectionFactor / Shininess convention; Phong exponent; Maya standardSurface and 3ds Max Physical properties). A mesh with one material binds it directly; several become `GeomSubset`s `material_<i>` |
| Texture / Video | UsdUVTexture per connected slot (diffuse, normal, emissive, metallic, roughness) with UV set, translation/scale and wrap. Embedded `Content` bytes are retained with the layer under the texture's file name; external files are read through the importer's resolver hooks (relative name, then the absolute name, then its basename) |
| skin deformer + clusters | SkelBindingAPI, `skel:skeleton`, `primvars:skel:jointIndices` / `jointWeights` (sorted by weight, normalized per point) |
| bones (LimbNode/Root/Limb nodes and cluster links) | `/World/Skel` Skeleton: joints in parent-first order, `bindTransforms` from the clusters (`Transform`, or `TransformLink` when `Transform` is absent), `restTransforms` from the node hierarchy |
| animation stack (first, or the named take for OBJ sidecars) | `/World/Skel/Anim` SkelAnimation sampled at every frame between `LocalStart` and `LocalStop` (`timeCodesPerSecond` = the file's frame rate). Curves: constant (incl. "next"), linear and cubic keys (user, broken and automatic tangents, tangent weights) |
| node animation of an unskinned mesh (or its ancestors) | the mesh keeps geometry-space points and gets an `xformOp:transform` sampled per frame |
| BlendShape / BlendShapeChannel / Shape | a `BlendShape` per channel under its mesh; the full-weight shape is `offsets` / `pointIndices`, the others `inbetweens:<name>` (FullWeights; Blender's per-vertex FullWeights are applied as offset weights). `skel:blendShapes` / `blendShapeTargets` on the mesh; `blendShapes` / `blendShapeWeights` (DeformPercent, sampled or static) on the SkelAnimation |

`/World` is a SkelRoot when there are bones or blend shapes. Meshes that only
have blend shapes are bound to a Skeleton without joints, as UsdSkel requires.

### Unsupported features

Reported through the import report and `unsupported_policy` (`warn`: a
warning and feature entry; `error`: the import fails; `preserve`: a JSON
record) and listed in the layer's `customLayerData.lightusdImportUnsupported`:

| feature | meaning |
|---|---|
| `fbx.camera`, `fbx.light` | cameras and lights are not imported |
| `fbx.geometry_<type>` | NURBS, lines and other non-mesh geometry |
| `fbx.texture_property` | a texture on a material slot without a UsdPreviewSurface input (bump, specular, ...) |
| `fbx.layered_texture` | layered textures: the first layer is used (approximated) |
| `fbx.anim_layers` | animation stacks with several layers: the first is used (approximated) |
| `fbx.inherit_type` | InheritType RrSs (approximated as RSrs) |
| `fbx.left_handed_axes`, `fbx.axes` | left-handed or invalid GlobalSettings axes |
| `fbx.layer_index`, `fbx.anim_curve`, `fbx.skin_cluster`, `fbx.blend_shape` | out-of-range layer indices (clamped), and malformed curves, clusters or shapes (ignored) |

OBJ files reuse this reader for their `skel_lib` / `skel_anim` sidecars; see
[usdobj.md](usdobj.md#skeletons-skel_-lines).

## Verification

ctest label `fbx`:

- `core_test_fbx_reader` (`tests/fbx/test_fbx_reader.cc`): imports every
  fixture in `tests/fbx` (generated by `tests/fbx/make_fixtures.py` in
  Blender 5.x, plus the hand-written ASCII `ascii_pivots.fbx`) and checks
  materials, textures, UV sets, colors, node animation, unsupported-feature
  policies, budgets and cancellation; then truncates every fixture at many
  offsets, corrupts bytes and length fields, and feeds deep nesting and huge
  declared arrays, all of which must fail cleanly.
- `tests/fbx/fuzz_fbx.cc` is a libFuzzer harness (build it with
  `-fsanitize=fuzzer,address,undefined`).
- `tests/obj-skel` `skin_compare` evaluates LightUSD's deformation (UsdSkel
  blend shapes, then Tydra `EvaluateSkinnedPoints`) and compares it with
  reference points recorded from ufbx's evaluation of the same FBX nodes
  (`*.ref`): `tool-fbx-skin-ref` (a three-joint bend), `tool-fbx-blend-ref-body`
  / `-box` (blend shapes, animated and static, on a skinned column and an
  unskinned cube), and `tool-obj-skin-fbx-ref` (OBJ + FBX sidecar).
- `tests/fbx/compare_usda.py OLD.usda NEW.usda` compares two flattened
  imports attribute by attribute (used to check usdFBX against the previous
  ufbx-based reader: identical within 1e-4 on every fixture).

`tool-skel-skin-pxr` (with `OPENUSD_ROOT` and `OPENUSD_PYTHON`) checks the
skinned scenes against OpenUSD's `UsdSkel`.
