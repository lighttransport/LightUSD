# lusdchecker

`lusdchecker` validates USDA, USDC, USDZ, and MaterialX `.mtlx` documents using
LightUSD's dependency-free core library. It runs AOUSD Core 1.1.0 semantic checks and the
available structural schema checks for UsdGeom/UsdSkel, UsdShade/MaterialX,
UsdLux, and UsdPhysics (including the supported physics extensions).

```sh
cmake -S . -B build_ninja -G Ninja -DLIGHTUSD_BUILD_TOOLS=ON
cmake --build build_ninja --target lusdchecker

build_ninja/lusdchecker scene.usdz
build_ninja/lusdchecker --core-only scene.usda
build_ninja/lusdchecker --groups core,geom,physics --strict scene.usdc
build_ninja/lusdchecker --composed scene.usda
build_ninja/lusdchecker --groups package,crate scene.usdz
build_ninja/lusdchecker --arkit scene.usdz
build_ninja/lusdchecker --require-all-groups --all scene.usdz
build_ninja/lusdchecker --list-groups
build_ninja/lusdchecker --json -o report.json scene.usdz
build_ninja/lusdchecker material.mtlx
build_ninja/lusdchecker --dump-rules
build_ninja/lusdchecker --usdchecker-compat --composed scene.usda
build_ninja/lusdchecker --composed scene.usda                 # all variant combos
build_ninja/lusdchecker --composed --skip-variants scene.usda # authored selections
build_ninja/lusdchecker --variants shape:sphere,lod:high scene.usda
build_ninja/lusdchecker --variant-sets shape scene.usda
```

The default is equivalent to `--all`. `--arkit` adds the opt-in ARKit /
RealityKit delivery profile (`arkit` group + `core,geom,shade,package`), the
lightusd counterpart of `usdchecker --arkit`: Y-up stage metadata, the
ARKit prim-type whitelist, `id`-based UsdPreviewSurface / UsdUVTexture shading,
portable texture formats, normal-map scale/bias, resolvable material bindings,
and a `.usdc`-rooted package containing only layers and exr/jpg/jpeg/png
textures. See `doc/openusd-usdz.md` for the full rule mapping. `arkit` is a
delivery profile rather than a defect class, so it is *not* part of `--all`.
Reports use stable rule identifiers such
as `core.layer.defaultPrim`, `geom.mesh.topology.index`, and
`physics.joint.limit`. `--strict` makes warnings fail validation. Normal parsing
accepts safely-readable implementation extensions; `--strict-parse` additionally
rejects non-conforming or unsupported format data before semantic validation.
MaterialX checks cover XML parsing, material-to-shader references, terminal
connections, `MaterialXConfigAPI`, version/source metadata, and shader outputs.

Exit status is `0` for valid input, `1` for validation failure, and `2` for a
command-line, I/O, or parse error.

## usdchecker parity

`lusdchecker` supports OpenUSD `usdchecker` CLI aliases and built-in validation families. The pxr flag
spellings are accepted as aliases (`--dumpRules`, `--includeKeywords`,
`--skipVariants`, `--rootPackageOnly`, `--noAssetChecks`,
`--disableVariantValidationLimit`), and pxr validator-keyword names map onto
rule groups in `-g`/`--include-keywords` (for example `UsdGeomValidators` →
`geom`, `UsdzValidators` → `package,crate`).

- `--dump-rules` prints every rule id with its group and a one-line doc
  (the counterpart of `usdchecker --dumpRules`).
- With `--composed`, every combination of authored variant selections is
  composed and validated (like usdchecker's default), deduplicating repeated
  findings; the sweep is capped at 1000 combinations unless
  `--disable-variant-validation-limit` is given, and truncation is always
  reported. `--skip-variants` validates only the authored selections;
  `--variants set:variant,...` pins explicit selections (implies `--composed`);
  `--variant-sets a,b` restricts the sweep to the named sets.
- `--no-asset-checks` disables the defaultPrim presence rule
  (`core.layer.defaultPrim.missing`), matching `usdchecker --noAssetChecks`;
  the upAxis/metersPerUnit presence rules stay on, also matching pxr.
- `--root-package-only` skips dependency-following checks (nested layer type
  audits and `core.dependency.unresolvable`).
- Severity defaults are lusdchecker's own; `--usdchecker-compat` raises the
  rules usdchecker reports as errors (missing stage metadata, MaterialBindingAPI,
  unresolvable dependencies, encapsulation, sdr type mismatches, ...) to error
  severity so exit codes line up with pxr's.

`tests/run-lusdchecker-vs-usdchecker.sh` is the differential parity harness: it
runs both checkers over the fixture corpus and fails on missing or unexpected
findings. It runs in ctest as `lusdchecker_vs_usdchecker` and skips when the
reference is unavailable.

Of the OpenUSD builds next to the repository (`../OpenUSD/dist*`), it uses the one
that registers most of the validators in `reference-errors.json`, because an older
build misses findings that newer ones report. Pass `--usdchecker` to choose one.
Findings that only appear because the reference cannot resolve MaterialX are
skipped and counted.

## Current scope

Validation is performed on the authored layer by default. `--composed`
uses the same PCP composition engine as `lusdcat -f`, validates the composed
result, and reports composition
errors and cross-arc attribute/property-kind type conflicts, and enumerates
every combination of authored variant selections (see "usdchecker parity"
above). Schema checks are structural and cover the schemas known to
LightUSD; they are not a plugin registry. The `package` group checks USDZ root
ordering, store mode, encryption/data-descriptor policy, 64-byte alignment,
CRC-32, central-directory consistency, safe/unique paths, portable extensions,
and authored dependency containment, including dictionary, clip, property
metadata, and time-sampled asset values.
The `crate` group performs a bounded decode plus token/path/field/fieldset/spec
cross-table checks on direct USDC files and USDC entries in USDZ packages.
Automatic fixers and OpenUSD's dynamically discovered validator plugins remain
out of scope. `--require-all-groups` turns a requested but inapplicable group
into an error; JSON reports requested, checked, and skipped groups separately.

## Strict and AOUSD Core profiles

```sh
build_ninja/lusdchecker --profile strict --json scene.usdz
build_ninja/lusdchecker --profile aousd-core-1.1.0 --sarif scene.usda
build_ninja/lusdchecker --all-time-samples --max-samples 10000 scene.usda
```

`--profile strict` enables strict parsing, composition, all applicable built-in
rule groups, reachable variants, numeric samples, and failure on warnings.
Missing schema/shader definitions, unavailable resolvers, evaluation failures,
and exhausted coverage limits fail the gate with `complete: false`. Coverage
findings cannot be suppressed by a baseline. `--strict` retains its original,
smaller meaning: fail on warnings in the selected checks.

`--profile aousd-core-1.1.0` runs the implemented normative document constraints
for the pinned Core version. It accepts valid layer fragments without requiring
asset-delivery metadata such as defaultPrim, upAxis, or metersPerUnit. It excludes
schema recommendations and the ARKit profile. A passing result is scoped to the
implemented checks; it is not certification of every requirement of the spec.
Newer USDA header versions are reported as outside the pinned Core coverage.
Both full profiles reject flags that reduce coverage, regardless of argument
order. Package and crate checks apply only to applicable containers.

Time validation includes DefaultTime plus the union of authored time samples,
spline knots, clip boundaries, and mapped clip samples. Related attributes are
evaluated at the same time. This is sample validation, not continuous-time proof
of spline extrema. The sample cap defaults to 10,000; exceeding it is an explicit
incomplete result. Layer loading uses the memory budget and a run-local cache.
Reachable variants include sets introduced by references and selected nested
variants. Traversal defaults to at most 1,000 composition passes.

JSON report version 2 adds `profile`, `complete`, `executionSuccessful`,
`conformance`, and `conformanceScope`. Each issue includes its category,
reference error identifiers, source asset, variant selections, and numeric time
when applicable. `conformance` describes the implemented Core constraints;
`valid` describes the selected validation policy, and `gatePassed` includes the
baseline decision. A schema error can therefore fail `valid` while Core
`conformance` passes. Composed findings use the stage root as their source;
authored-layer and container findings identify the inspected asset.
`compatibility` issues describe OpenUSD-specific policies rather than literal
Core predicates. They can fail `valid` in the default policy but are excluded
by the normative-only Core profile. Relocate cross-entry target/source conflicts
use this category (LEAN-514); source-root and per-entry ancestor/descendant
violations remain normative. Root-prim targets are intentionally accepted under
the documented LEAN-515 compatibility policy, reflected by `OkRootOpenUsd`.
Relocate authoring rules inspect each local authored field, not the winning
opinions after sublayer strength selection. Each `leanRef` identifies a component
predicate; it does not claim equivalence of the entire native composer and the
literal name-list checker.

Baseline identities include source, variants, and time. Recreate older baselines
to use these identities. Parse, I/O, and usage failures produce structured
JSON/SARIF with exit 2; validation or incomplete coverage uses exit 1.

## Declarative schema and shader definitions

```sh
build_ninja/lusdchecker --profile strict \
  --schema-definitions vendor-schemas.json \
  --shader-definitions vendor-shaders.json scene.usda
```

Both flags are repeatable. Manifests are JSON with `formatVersion: 1`; each file
is limited to 16 MiB. Imports are transactional and reject inheritance cycles,
unknown ancestors, invalid property types, and conflicting duplicates. Identical
imports are idempotent. The schema format is the same as
`doc/generated/openusd-schema-26.08.json`:

```json
{"formatVersion":1,"schemas":[
  {"name":"VendorSphere","inherits":"Sphere","kind":"concrete",
   "properties":[{"name":"weight","kind":"attribute","type":"double"}]}
]}
```

Supported schema kinds are `concrete`, `abstract`, `singleApply`,
`multipleApply`, and `nonApplied`. Multiple-apply schemas declare
`propertyNamespacePrefix`; their property names are relative to the instance
namespace. Relationship definitions use `kind: "relationship", type: "rel"`.
Schema definitions provide inheritance, applied-schema placement, and declared
property-type checks. They do not implement custom schema behavior.

```json
{"formatVersion":1,"shaders":[
  {"identifier":"VendorNode","sourceType":"vendor",
   "inputs":{"gain":"float"},"outputs":{"out":"color3f"}}
]}
```

Shader identifiers are explicit; an `ND_` prefix alone does not establish a
known shader. The shipped data covers UsdPreview shaders and the exported
MaterialX standard library, standard surface, and OpenPBR definitions. A source
shader needs a matching exported identifier/source type for complete strict
validation. Arbitrary renderer code and asset resolvers are not loaded.

Convert declarative source files outside the checker:

```sh
python3 scripts/export-checker-shaders.py shaderDefs.usda library_defs.mtlx \
  --output vendor-shaders.json
python3 scripts/generate-openusd-schema-manifest.py --help
python3 scripts/generate-checker-definitions.py --check
```

The shader exporter handles local NodeDef inheritance and rejects unsupported
MaterialX types and DTD/entity declarations. Resolve external library includes
before exporting; it does not run Sdr, renderer plugins, or shader code.

## Compiled validators

Link a custom executable to `lusdchecker_lib`, construct a caller-owned
`lightusd::ValidationRegistry`, register callbacks, then call
`lusdchecker::RunChecker(argc, argv, registry)`. See
[custom-checker-example.cc](custom-checker-example.cc) and
[validation-context.hh](../../src/validation/validation-context.hh).
The stock executable loads no dynamic plugins.

Callbacks select Layer, Stage, or Prim scope, keywords, optional prim schema
filters, and rule metadata. The synchronous context borrows the layer/stage and
carries variants, time, resource limits, and options. Schema filters include
inheritance and applied APIs. Register before sharing the registry as const;
registries and imported definitions are isolated between runs. Return an
`expected` error to report incomplete validation. Custom findings participate in
JSON, SARIF, baselines, strict gates, `--dumpRules`, and `--includeKeywords`.

## Reference coverage and regression

The checked-in mapping pins OpenUSD commit
`96c1989167d2aaab5bd34627f32a321a6b79866b`. The harness compares mapped IDs and
severity at the rule's prim, subtree, or layer scope. Multiple findings can
match at the same mapped site. The report lists unexercised reference IDs and
reverse findings whose mapped validators are absent from the reference build.

Review unexpected findings against both tools before updating
[`tests/checker-parity-exceptions.json`](../../tests/checker-parity-exceptions.json).
Record deliberate LightUSD-only checks by exact unmapped rule ID. For an
existing discrepancy in a mapped rule, record the exact fixture, rule,
location, and severity. Include a reason and remove the entry when the
discrepancy is resolved. The JSON report lists every exception used.

```sh
scripts/xctest.sh ctest --test-dir build_ninja -R 'lusdchecker|validation_registry' --output-on-failure
USDCHECKER_PATH=/path/to/OpenUSD/dist/bin/usdchecker \
  python3 tests/checker-parity.py --require-reference --report /tmp/parity.json
```

The harness includes generated positive and negative physics/shading/package
fixtures. Crashes, timeouts, missing reports, unknown reference validators, and
unmapped findings fail comparison. It skips an unavailable reference unless
`--require-reference` or `REQUIRE_USDCHECKER=1` is set.

## JavaScript / WASM

The core WASM module compiles the same checker engine and built-in definitions
as the native executable. The existing validation page is shared by
`web/js/validation.html` and `web/demo/validation.html`; both run checks in a
cancellable worker. The core backend is the default. The legacy backend retains
its original lightweight validation contract.

```sh
emcmake cmake -S web -B web/build_ninja/checker -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DLIGHTUSD_WASM_PRODUCT=core \
  -DLIGHTUSD_WASM_OUTPUT_DIRECTORY="$PWD/web/js/src/lightusd"
cmake --build web/build_ninja/checker -j8
cd web/js
npm run dev:validation
```

```js
import createModule from './lightusd.js';
const usd = await createModule();
const assets = new usd.AssetStore();
try {
  assets.registerMemoryAsset('parts/mesh.usda', meshBytes);
  const report = usd.checkUSD(rootBytes, 'scene.usda', {
    profile: 'strict', maxMemoryMB: 512, maxSamples: 10000,
  }, assets);
  console.log(report.valid, report.complete, report.conformance, report.issues);
} finally {
  assets.delete();
}
```

`checkUSD(bytes, filename, options = {}, assetStore = null)` returns a report
object, including `valid`, `complete`, `executionSuccessful`, `gatePassed`, issue
categories, source assets, variant selections, and sampled times. It accepts
ArrayBuffer views, including WASM heap views, and supports wasm32 and memory64.
It is synchronous; use a worker for large inputs. It performs no network or
filesystem reads. Supply dependencies through `AssetStore` using their
relative paths, or upload a folder in the demo to preserve those paths. Missing
required dependencies fail strict coverage. USDZ members are read in memory.

Options:

- `profile`: `default`, `strict`, or `aousd-core-1.1.0` (default: `default`;
  `aousd-core-1.0.1` is accepted as a compatible alias).
- `groups`: nonempty array of group names, defaulting to the CLI's defect-class
  groups. Full profiles reject coverage-reducing group/variant selections.
- Boolean flags: `strict`, `strictParse`, `composed`, `allTimeSamples`,
  `skipVariants`, `rootPackageOnly`, `noAssetChecks`, `usdcheckerCompat`,
  `requireAllGroups`, `arkit`.
- `maxMemoryMB`: 1–1024, default 1024; bounds input/parser memory and the parsed
  layer cache. The caller owns and separately budgets its asset store. The demo
  limits supplied files to 512 MiB. `maxSamples`: 1–1,000,000, default 10,000.
  The 1,000-pass variant cap remains enabled in WASM.
- `variants`: array of comma-separated `set:variant` selections (one pass per
  string), `variantSets`: array of set names, `includeKeywords`: array of validator
  keywords. These have the same meaning as the native flags.
- `schemaDefinitions`, `shaderDefinitions`: arrays of JSON manifest objects,
  loaded transactionally into a run-local registry. No executable plugins.
- `baseline`: a previous lusdchecker JSON report object. Baselines cannot bless
  missing coverage. `format`: `json` (default) or `sarif`.

Unknown options and malformed definitions return unsuccessful reports; invalid
JS argument types throw. Options JSON is limited to 16 MiB. The existing
`validateFromBinary(bytes, filename, optionsJson)` and
`LayerDocument.validateLoadedLayer(optionsJson)` remain available with their
previous JSON-string contracts. `checkUSD` is the full checker API.

A successful AOUSD result covers the engine's **implemented AOUSD Core 1.1.0
constraints**, not complete specification certification. Native engine limits
and coverage scope apply equally to WASM.
