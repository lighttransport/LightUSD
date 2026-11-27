# OpenPBR white-furnace verification set

One high-resolution shaded sphere under a **uniform white latlong DomeLight**,
rendered by `lusdrender` (CPU and Vulkan raster), `usdrecord` (Storm/GL) and
`usdview`. Every scene changes exactly one OpenPBR input relative to its group
baseline, so a response difference can be attributed to that parameter.

The furnace is the ground truth: under a uniform environment of radiance `1`,
a lossless opaque BSDF must return `1` at every point of the sphere. A white
Lambertian and a white rough metal therefore have an absolute expectation, and
every other case is checked against the BSDF oracle plus the Storm reference.

This set lives in its own folder so the shared capture batch and browser
viewer can be pointed at it without touching the USD-WG `test_assets` set:

```sh
tests/feat/openpbr-furnace/run-batch.sh --suite core --openusd-profiles dev
tests/feat/openpbr-furnace/run-view.sh      # viewer, defaults to the same folder
```

## Layout

```
matrix.json          source of truth: baselines, single-parameter cases, tiers
generate_scenes.py   writes test_assets/, test-set.json and expectations.json
furnace_metrics.py   projected-sphere masks and linear-radiance metrics
check_lusdrender.py  ctest: CPU/raster analytic furnace + background checks
verify.py            cross-renderer report, Storm reference and metric baseline
run-batch.sh         generate -> capture -> verify (also the skippable ctest)
run-view.sh          comparison viewer pointing at this suite
baseline.json        committed metric baseline (no images)
test_assets/openpbr-furnace/
  _shared/sphere.usda            64x32 UV sphere, authored smooth normals + st
  _shared/env_white_furnace.png  uniform 8-bit white latlong (linear 1.0)
  strict/<group>/<case>.usda     core tier
  diagnostic/<group>/<case>.usda extended + cross-check tiers
```

`generate_scenes.py --check` fails when the committed fixtures drift from
`matrix.json`. Regenerate with `python3 generate_scenes.py`.

## Scene contract

* Mesh: explicit `UsdGeomMesh` (64×32), authored vertex normals and `st`,
  `subdivisionScheme = "none"`, bound with `MaterialBindingAPI` so both
  LightUSD and Storm resolve the material.
* Camera: one authored 50 mm `/World/Camera` at `(0, 0, 4.2)`; every renderer
  gets the same framing.
* Dome: `inputs:texture:format = "latlong"`, 8-bit uniform white PNG (decodes
  to exactly 1.0 independently of the transfer function), intensity authored
  per case. `dome_light_visible: false` hides the dome from the camera
  background, matching `UsdAppUtilsFrameRecorder` (`usdrecord`) in every
  renderer.
* Material:
  ```usda
  token outputs:surface.connect      = </World/Material/Surface.outputs:surface>
  token outputs:mtlx:surface.connect = </World/Material/Surface.outputs:surface>
  ```
  Both terminals name the same `ND_open_pbr_surface_surfaceshader`. Storm
  resolves the `mtlx` render context, LightUSD prefers `mtlx` and falls back to
  `surface`; authoring both keeps every renderer on the same shader.

## Matrix

Each group has its own baseline; `generate_scenes.py` asserts that a
single-parameter case changes exactly one input. Inputs use the MaterialX 1.39
OpenPBR nodedef names (`fuzz_*`, `geometry_opacity`, `geometry_thin_walled`,
`geometry_normal`).

**Control (strict)** — validates the harness itself:

| case | expectation |
|---|---|
| `base` | opaque dielectric baseline |
| `white_diffuse` | white Lambertian, mean linear 1.0 ± 0.02 |
| `white_metal` | white metal (roughness 0.1), mean linear 1.0 ± 0.05 |
| `dome_intensity_0p25/0p50` | exactly 0.25× / 0.5× the base response |

**Core (strict)** — `base_color`, `base_weight`, `base_diffuse_roughness`,
`base_metalness`, `specular_weight`, `specular_color`, `specular_roughness`,
`specular_ior`, plus `coat_*` (roughness, color, IOR, darkening) and `fuzz_*`
(roughness, color).

**Diagnostic** — `specular_roughness_anisotropy`, transmission (weight, color,
thin-walled), subsurface (weight, radius), thin film (thickness), emission,
`geometry_opacity`, `geometry_normal`, and `cross_check` Standard Surface /
UsdPreviewSurface equivalents for Storm-side translations.

## Checks

`check_lusdrender.py` (no OpenUSD required):

* Vulkan raster availability (`--require-gpu`; ctest skips 77 without it),
* hidden dome background (`< 2` sRGB in the background band),
* absolute furnace means for the control cases,
* dome-intensity linearity,
* energy ≤ 1.05 for strict opaque cases,
* CPU vs Vulkan-raster foreground MAE. Known residuals are recorded in
  `RASTER_MAE_LIMITS` so the test fails on a regression, not on a documented
  model difference.

`verify.py` (batch):

* cross-renderer MAE over the projected sphere against
  `usdrecord:dev:gl` (`GROUP_MAE_LIMITS` for known residuals),
* furnace/background checks for every capture,
* drift against `baseline.json` (±2 sRGB on the inner mean) when one is
  supplied; `run-batch.sh` passes the committed baseline automatically.

Reports are written to the capture directory as
`openpbr-furnace-report.json` and `.md`. Refresh the baseline after a reviewed
run:

```sh
tests/feat/openpbr-furnace/run-batch.sh --suite all --update-baseline
```

## Commands

```sh
# generate / verify fixtures only
python3 tests/feat/openpbr-furnace/generate_scenes.py --check

# fast LightUSD-only analytic check (also ctest: tool-lusdrender-openpbr-furnace)
python3 tests/feat/openpbr-furnace/check_lusdrender.py \
  --lusdrender build_ninja/lusdview_lightrt_c_build/lusdrender --require-gpu

# full strict tier, both OpenUSD profiles
tests/feat/openpbr-furnace/run-batch.sh --suite core

# one scene / profile while iterating
tests/feat/openpbr-furnace/run-batch.sh --openusd-profiles dev --openusd-apps usdrecord \
  --scene test_assets/openpbr-furnace/strict/coat/base.usda

# LightUSD only (no OpenUSD installs)
tests/feat/openpbr-furnace/run-batch.sh --skip-openusd

# viewer
tests/feat/openpbr-furnace/run-view.sh
# or the generic launcher:
LIGHTUSD_COMPARE_ASSETS=$PWD/tests/feat/openpbr-furnace \
  scripts/run-render-compare-viewer.sh build_ninja/render-compare-openpbr-furnace

# ctest
scripts/xctest.sh ctest --test-dir build_ninja -R 'openpbr-furnace' --output-on-failure
```

`tool-render-compare-openpbr-furnace` runs the core tier on the `dev` profile
and returns `77` when the OpenUSD installs or a usable GPU are unavailable.

## What it already caught

The set was added together with fixes it exercised:

* relative `DomeLight` texture paths were dropped on the GPU paths
  (`-hideDome`/base-dir anchoring),
* the Vulkan raster studio key light fired for dome-only scenes and polluted
  the furnace,
* the split-sum BRDF LUT used the shared `REPEAT` sampler, so `NdotV = 1` at
  the sphere centre wrapped to a grazing lookup,
* `specular_weight` did not scale the raster dielectric IBL lobe, leaving a
  Fresnel rim on `specular_weight = 0`,
* raster IBL lacked OpenPBR coat darkening and used normal-incidence `coatF0`
  instead of the directional coat albedo for substrate attenuation.

Remaining measured differences (see `RASTER_MAE_LIMITS`/`GROUP_MAE_LIMITS`):
Oren-Nayar `base_diffuse_roughness`, the coat grazing rim, the sheen/fuzz lobe,
and `specular_ior = 2`. The CPU coat energy compensation at high coat IOR is
about 15% darker than Storm and the raster (which agree with each other), and
the CPU fuzz/sheen lobe is brighter than Storm. These are reported on every run
rather than hidden behind a blanket tolerance.

Set `LIGHTUSD_DOME_IBL_DEBUG=1` when rendering with `lusdrender` to print the
baked irradiance/prefilter/LUT means and separate a bake problem from a shader
problem.
