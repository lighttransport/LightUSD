# Maya import (usdMaya)

`.ma` (Maya ASCII) and `.mb` (Maya Binary) files load as USD layers wherever
a layer can be loaded: as the root layer, through references and payloads,
and through the native import API (`lightusd_import_file` /
`lightusd_import_memory` with `LIGHTUSD_IMPORT_MAYA`, or AUTO by the
`.ma`/`.mb` extension, the `//Maya ASCII` header or the `FOR4`/`FOR8` `Maya`
IFF header; Python `lightusd.load(..., format="maya")`). Built with
`LIGHTUSD_WITH_USDMAYA` (default ON).

```usda
#usda 1.0
def Xform "Bike" (
    references = @RoadBike_SubDiv.mb@
)
{
}
```

The importer has two parts:

- `src/reader/maya/` (**mayaio**): a standalone, dependency-free C11 reader
  for both encodings (libc only). It builds a generic node graph (nodes,
  attributes, connections) and decodes meshes and transforms. It has no
  LightUSD dependency and can be reused elsewhere; see its
  [README](../src/reader/maya/README.md).
- `src/reader/maya-reader.cc`: the USD authoring.

Format references: the Library of Congress format description
(<https://www.loc.gov/preservation/digital/formats/fdd/fdd000605.shtml>) and
Autodesk's documentation of the Maya ASCII command set and the IFF chunk
layout. The binary polygon `MESH` chunk is not publicly documented; its
layout (in `maya-mesh.c`) was established against `.ma` exports of the same
scenes.

The scope is the frequently used subset: the DAG, polygon meshes with their
subdivision intent, cameras, lights and basic materials.

## Mapping

The layer has `defaultPrim = "World"`, `upAxis = "Y"` and `metersPerUnit`
from the file's linear unit (`currentUnit -l`; binary files store
centimeters, so 0.01). Angles are converted from the file's angle unit
(binary files store radians).

| Maya | USD |
|---|---|
| `transform` / `joint` | Xform at `/World/<dag path>`, `xformOp:transform` composed as Maya does: `SP⁻¹·S·SH·SP·ST·RP⁻¹·RA·R·RP·RT·T` with `rotateOrder` (joints add `jointOrient`). `visibility = "invisible"` when `.v` is off |
| transform holding exactly one shape | merged: the prim at the transform's path has the shape's type (Mesh, Camera, light) |
| transform with several shapes | Xform with one child prim per shape |
| shape with several DAG parents (`parent -add`, instancing) | one `class` prim under `class Scope "/World/Prototypes"`; each parent gets an `instanceable` child prim with `references = </World/Prototypes/<shape>>` |
| `mesh` | Mesh: `points` (with `.pt` vertex tweaks), `faceVertexCounts` / `faceVertexIndices` from the edge loops, `doubleSided` (`.ds`), `primvars:st` (first UV set) and `primvars:<uvSetName>` (the others), face-varying and indexed |
| smooth mesh preview (`.dsm` 1/2) | `subdivisionScheme = "catmullClark"`, otherwise `"none"` |
| edge creases (`.cd`, binary crease section) | `creaseIndices` / `creaseLengths` (2 per edge) / `creaseSharpnesses` (Maya crease level) |
| vertex creases (`.cvd`) | `cornerIndices` / `cornerSharpnesses` |
| `camera` | Camera: `focalLength` (`.fl`), `horizontalAperture` / `verticalAperture` (`.cap`/`.hfa`/`.vfa` inches → mm), offsets (`.fio`), `clippingRange` (`.ncp`, `.fcp`), `projection` (`.o`; orthographic aperture = `.ow` × 10). Maya and USD cameras both look down -Z |
| `directionalLight` | DistantLight |
| `pointLight` | SphereLight, `treatAsPoint`, radius 0 |
| `spotLight` | SphereLight `treatAsPoint` + ShapingAPI: `cone:angle` = coneAngle / 2 + penumbra, `cone:softness` = penumbra / that angle |
| `areaLight` | RectLight 2 × 2 (Maya's unit square; size from the transform's scale) |
| `ambientLight` | DomeLight |
| light color / intensity | `inputs:color` (`.cl`), `inputs:intensity` (`.in`, as written) |
| `shadingEngine` + surface shader | `/World/Materials/<shader>` UsdPreviewSurface (the OBJ/FBX import material network). The shader is the engine's `surfaceShader`, else mental ray `miMaterialShader` / `miShadowShader` |
| `lambert` / `blinn` / `phong` / `phongE` / `anisotropic` | diffuse = `color × diffuse`, opacity = 1 − mean(`transparency`), emissive = `incandescence`; roughness: blinn `eccentricity`, phong √(2 / (cosinePower + 2)), phongE `roughness`, lambert 1 |
| `aiStandardSurface` / `standardSurface` (and anything with `base_color`/`baseColor`) | diffuse = `base × base_color`, `metalness`, `specular_roughness`, `opacity`, `emission × emission_color`, `coat` / `coat_roughness` → clearcoat |
| `mia_material_x` (mental ray) | diffuse = `diffuse_weight × diffuse` (S00/S01), roughness = 1 − `refl_gloss` (S05) |
| `file` texture on the color input | UsdUVTexture on `diffuseColor` (`fileTextureName`, tried as written, by file name, and from `sourceimages/`) |
| object set membership (`instObjGroups` → `dagSetMembers`) | `material:binding` on the mesh |
| per-face membership (`objectGroups[k]` + `.gcl` component list) | `GeomSubset`s (`familyName = "materialBind"`, `elementType = "face"`) bound per material |

Skipped: startup cameras (`persp`/`top`/`front`/`side`), intermediate
objects (`.io`), locators (their transform stays an Xform), meshes without
stored geometry (construction history only, reported), face holes (dropped,
reported), file references (reported), animation, skinning and blend
shapes, NURBS and curves, and the remaining shading network.

## Verification

ctest label `maya`:

- `core_test_maya_reader` (`tests/maya/test_maya_reader.cc`): imports the
  fixtures in `tests/maya` (generated by `tests/maya/gen_fixtures.py`:
  `cube.ma` / `cube.mb` are the same scene in both encodings: pivots,
  subdivision, creases, corners, UV sets, tweaks, lambert with a texture,
  mia_material_x; `scene.ma` has cameras, the five light types, per-face
  materials, an instanced shape, millimeters and radians), then truncates
  every fixture at every offset, corrupts bytes and checks memory budgets.
  Extra `.ma`/`.mb` paths on the command line are loaded too.
- `mayaio_c11_check` compiles the reader as strict C11 with
  `-Wall -Wextra -pedantic -Werror`.
- `tests/maya/fuzz_maya.c` is a libFuzzer harness for the C reader
  (ASan/UBSan).

Real-world check: RoadBike (`RoadBike_SubDiv.mb`, `RoadBike_Combined_SubDiv.mb`,
Maya 2015) and SportsCar (`SportsCar_SubDiv.mb` and the Arnold / mental ray /
Phong `.ma` variants, Maya 2015/2018). Their meshes, point counts and the
world-space bounds of every mesh's points match the usdFBX import of the
FBX exports of the same scenes (within 1e-6 mm), and the ASCII and binary
encodings of SportsCar give identical topology for all 1077 meshes.
