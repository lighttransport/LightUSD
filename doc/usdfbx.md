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

- Binary FBX 6.x and 7.x (6000-7999): 32-bit record offsets, and 64-bit
  offsets from 7500; property types `Y C I F D L f d l i b S R`; arrays raw
  or zlib-compressed (a small bounded inflate, `fbx-inflate.cc`).
- ASCII FBX 6.x and 7.x (`*N { a: ... }` arrays, 6.x plain value lists,
  quoted strings, bare words, base64 `Content`).
- Older (5.x and earlier) files are rejected with an error.

FBX 6.x files use the same record layer with a different object model:
objects are named `Class::Name` (binary `Name\0\1Class`) instead of having
ids, properties are `Properties60` / `Property` records, mesh data and
camera/light properties live on the Model node, connections are `Connect`
records by name (`Model::Scene` is the root), and `GlobalSettings` is inside
`Objects`. The scene builder maps these onto the 7.x model, so 6.x scenes
import as static scenes (hierarchy, meshes, materials, skins, cameras,
lights). Their animation (`Takes` with per-model `Channel` curves, a
separate encoding) is not read: `fbx.legacy_takes`.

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
| Mesh geometry shared by several models (none skinned or with blend shapes, all with the same materials) | one prototype `class Mesh` under `class Scope "/World/Prototypes"` (geometry-space points, primvars, material subsets); each model is `/World/Geometry/<name>`, `instanceable = true`, `references = </World/Prototypes/<geometry>>`, with its geometry -> world `xformOp:transform` |
| LayerElementNormal / UV / Color | face-varying indexed primvars: `primvars:normals`, `primvars:st` (first UV set), `primvars:st1`, `st2`, ... (further sets), `primvars:displayColor` (+ `displayOpacity` when alpha is not 1) for the first color set and `primvars:color1`, `color2`, ... (+ `color1Opacity`, ...) for the others. Mappings ByPolygonVertex, ByControlPoint/ByVertice, ByPolygon, AllSame; references Direct and IndexToDirect |
| LayerElementMaterial + Material | `/World/Materials/<name>` UsdPreviewSurface (the OBJ importer's material network): diffuse (DiffuseColor * DiffuseFactor), opacity (Opacity, or 1 - TransparentColor * TransparencyFactor, or 1 - TransparencyFactor), emissive (EmissiveColor * EmissiveFactor), metallic/roughness (Blender's ReflectionFactor / Shininess convention; Phong exponent). Maya Standard Surface: `base * baseColor`, `metalness`, `specularRoughness`, `emission * emissionColor`, `opacity`, `coat`/`coatRoughness` -> clearcoat, `specularIOR` -> ior. Maya Stingray PBS: `base_color`, `metallic`, `roughness`, `emissive * emissive_intensity`. 3ds Max Physical: `base_weight * base_color`, `metalness`, `roughness`, `emission * emit_color`, `transparency`, `coating`/`coat_roughness`, `trans_ior`. A mesh with one material binds it directly; several become `GeomSubset`s `material_<i>` |
| Texture / Video | UsdUVTexture per connected slot with UV set, translation/scale and wrap: diffuse/base color, normal (NormalMap, Maya normalCamera, Stingray normal map, 3ds Max bump_map as a normal map), emissive, metallic, roughness, opacity (TransparentColor / TransparencyFactor read from the alpha channel, Maya opacity, 3ds Max cutout), occlusion (Stingray / 3ds Max AO). Embedded `Content` bytes are retained with the layer under the texture's file name; external files are read through the importer's resolver hooks (relative name, then the absolute name, then its basename) |
| Camera node attribute | `/World/Cameras/<name>` Camera: `focalLength` (FocalLength, or from FieldOfView/X/Y per ApertureMode), `horizontalAperture` / `verticalAperture` (FilmWidth/FilmHeight inches -> mm, fitted to the render aspect AspectWidth/AspectHeight by GateFit), aperture offsets, `clippingRange` (NearPlane/FarPlane in meters), `projection` (CameraProjectionType; orthographic extent from OrthoZoom: Blender's ortho scale in meters, otherwise OrthoZoom * 30 scene units, in tenths of meters). FBX cameras look down +X with +Y up; the prim's `xformOp:transform` is the node's world transform (scale removed) with that axis turned to USD's -Z |
| Light node attribute | `/World/Lights/<name>`: point -> SphereLight `treatAsPoint`, spot -> SphereLight `treatAsPoint` + ShapingAPI (`shaping:cone:angle` = OuterAngle / 2, `softness` = (Outer - Inner) / Outer), directional -> DistantLight, area -> RectLight (AreaLightShape rectangle) or SphereLight (sphere); `inputs:intensity` = Intensity / 100 (0 when CastLight is off), `inputs:color`, `inputs:shadow:enable` (CastShadows). FBX lights shine down -Y; the prim's transform turns that to USD's -Z |
| skin deformer + clusters | SkelBindingAPI, `skel:skeleton`, `primvars:skel:jointIndices` / `jointWeights` (sorted by weight, normalized per point) |
| bones (LimbNode/Root/Limb nodes and cluster links) | `/World/Skel` Skeleton: joints in parent-first order, `bindTransforms` from the clusters (`Transform`, or `TransformLink` when `Transform` is absent), `restTransforms` from the node hierarchy |
| animation stack (first, or the named take for OBJ sidecars) | `/World/Skel/Anim` SkelAnimation sampled at every frame between `LocalStart` and `LocalStop` (`timeCodesPerSecond` = the file's frame rate). Curves: constant (incl. "next"), linear and cubic keys (user, broken and automatic tangents, tangent weights) |
| animation layers of a stack | blended bottom to top: the first layer replaces the static values, BlendMode Override / Override Passthrough layers replace, Additive layers add translation and (by channel) rotation angles, compose rotation (RotationAccumulationMode by layer, in the node's rotation order) and multiply scale (ScaleAccumulationMode multiply; add otherwise). Only full-weight (100%) layers are blended; muted, partial or animated-weight layers are skipped (`fbx.anim_layer_muted`, `fbx.anim_layer_weight`); Solo flags are ignored (`fbx.anim_layer_solo`) |
| further animation stacks (layer import) | a SkelAnimation each, `/World/Skel/Anim_<stack>`, next to the bound `Anim`. When node transforms are animated, `/World` gets a `take` variant set with one variant per stack (the first selected) holding the animated prims' `xformOp:transform` samples and the Skeleton's `skel:animationSource`; the animated prims then author only `xformOpOrder` locally. The layer's time range covers every stack |
| node animation of an unskinned mesh, camera or light (or its ancestors) | the prim gets an `xformOp:transform` sampled per frame (the full FBX transform chain per sample: pivots, offsets, pre/post rotation, rotation order, inherit type); meshes keep geometry-space points |
| BlendShape / BlendShapeChannel / Shape | a `BlendShape` per channel under its mesh; the full-weight shape is `offsets` / `pointIndices`, the others `inbetweens:<name>` (FullWeights; Blender's per-vertex FullWeights are applied as offset weights). `skel:blendShapes` / `blendShapeTargets` on the mesh; `blendShapes` / `blendShapeWeights` (DeformPercent, sampled or static) on the SkelAnimation |

`/World` is a SkelRoot when there are bones or blend shapes. Meshes that only
have blend shapes are bound to a Skeleton without joints, as UsdSkel requires.

Instances and take variants are composition arcs: they resolve when the
layer is composed (opened through a stage, referenced, flattened with
`lightusd_stage_flatten`, or saved and reopened). The stage returned by
`lightusd_import_*` holds the imported layer as authored.

### Unsupported features

Reported through the import report and `unsupported_policy` (`warn`: a
warning and feature entry; `error`: the import fails; `preserve`: a JSON
record) and listed in the layer's `customLayerData.lightusdImportUnsupported`:

| feature | meaning |
|---|---|
| `fbx.geometry_<type>` | NURBS, lines and other non-mesh geometry |
| `fbx.light_volume` | volume lights are not imported |
| `fbx.light_area_size` | area lights: FBX stores no size, USD defaults are used (approximated) |
| `fbx.light_decay` | non-quadratic DecayType: UsdLux falloff is physical (approximated) |
| `fbx.camera_ortho_extent`, `fbx.camera_gate_fit` | FBX SDK OrthoZoom convention, unknown gate fit (approximated) |
| `fbx.attribute_animation` | animated camera/light properties (focal length, intensity, color, ...): the static value is used |
| `fbx.texture_property` | a texture on a material slot without a UsdPreviewSurface input (specular, shininess, reflection, ...), or a second texture for the same input |
| `fbx.bump_map` | height (bump) maps: UsdPreviewSurface has only a normal input |
| `fbx.material_property` | enabled Standard Surface / Physical lobes without a UsdPreviewSurface input (transmission, subsurface, sheen, thin film) |
| `fbx.material_approx` | approximated maps: transparency map alpha as opacity, 3ds Max bump map as a normal map |
| `fbx.layered_texture` | layered textures: the first layer is used (approximated) |
| `fbx.anim_layer_muted`, `fbx.anim_layer_weight`, `fbx.anim_layer_blend`, `fbx.anim_layer_solo` | skipped animation layers (muted, partial or animated weight), unknown blend modes (treated as override), ignored solo flags |
| `fbx.legacy_takes`, `fbx.legacy_texture` | FBX 6.x take animation and textures attached to models (not read) |
| `fbx.inherit_type` | InheritType RrSs (approximated as RSrs) |
| `fbx.left_handed_axes`, `fbx.axes` | left-handed or invalid GlobalSettings axes |
| `fbx.layer_index`, `fbx.anim_curve`, `fbx.skin_cluster`, `fbx.blend_shape` | out-of-range layer indices (clamped), and malformed curves, clusters or shapes (ignored) |

OBJ files reuse this reader for their `skel_lib` / `skel_anim` sidecars; see
[usdobj.md](usdobj.md#skeletons-skel_-lines).

## Verification

ctest label `fbx`:

- `core_test_fbx_reader` (`tests/fbx/test_fbx_reader.cc`): imports every
  fixture in `tests/fbx` (generated by `tests/fbx/make_fixtures.py` in
  Blender 5.x: textures, materials, hierarchy, cameras/lights, several
  actions, linked duplicates; the hand-written ASCII `ascii_pivots.fbx`,
  `layers.fbx` (animation layers, takes, FBX SDK camera/light conventions,
  color sets) and `materials.fbx` (Standard Surface, Stingray, Phong
  transparency); and the FBX 6.1 `legacy61*.fbx` from
  `tests/fbx/make_legacy.py`) and checks materials, textures, UV and color
  sets, cameras, lights, node animation values, layer blending, take
  variants and instancing (composed), unsupported-feature policies, budgets
  and cancellation; then truncates every fixture at many offsets, corrupts
  bytes and length fields, and feeds deep nesting, huge declared arrays and
  hostile camera/light/layer/6.x values, all of which must fail (or load)
  cleanly.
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
