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

**Textured (strict)** — a generated two-color checker drives `base_color`
(`ND_image_color3`) and `specular_roughness` (`ND_image_float`), with cases
scaling (`ND_multiply_vector2FA`), offsetting (`ND_add_vector2`) and composing
both UV transforms, plus a distant-light textured variant. Each transform case
must visibly differ from its reference (`different_from` + `min_mae`), so an
ignored UV node fails even when the two renderers agree with each other. Image nodes author both `inputs:colorspace` and the asset `colorSpace`
metadata so Storm (which defaults MaterialX images to raw) and LightUSD decode
the 8-bit texture the same way.

**Direct (strict)** — the same sphere and materials under a 1° distant light
(angle/intensity authored so Storm's solid-angle scaling matches lusdrender
with `-distantSolidAngle`), covering `base_color`, `specular_roughness`,
`base_metalness`, `specular_ior`, `coat_color`, `fuzz` and
`base_diffuse_roughness`. The furnace only exercises IBL; this group isolates
the direct BRDF. The CPU matches Storm to ~0.1 sRGB here, and the group exposed
the missing coat tint on the raster substrate.

**Diagnostic** — `specular_roughness_anisotropy`, transmission (weight, color,
thin-walled), subsurface (weight, radius), thin film (thickness), emission,
`geometry_opacity`, `geometry_normal`, and `cross_check` Standard Surface /
UsdPreviewSurface equivalents for Storm-side translations.

The verifier also compares the `v26.11` and `dev` OpenUSD profiles for the same
app/backend (`--profile-mae`, default 3 sRGB) so a translation regression is not
mistaken for a renderer difference.

## Checks

`check_lusdrender.py` (no OpenUSD required):

* Vulkan raster availability (`--require-gpu`; ctest skips 77 without it),
* hidden dome background (`< 2` sRGB in the background band),
* absolute furnace means for the control cases and absolute emission values
  (`emission_luminance` 1.0/0.5 and a colored emitter),
* dome-intensity linearity,
* a CPU grazing highlight on the OpenPBR clear-coat control, with limb radiance
  at least 1.025× the center-region radiance,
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

## Transmission verification

Use the transmission suite to capture both LightUSD Vulkan raster front ends
and both OpenUSD Storm applications on the release and development profiles.
Each of the four original transmission cases must stay under 10 sRGB MAE
against each Storm capture. The verifier checks that every requested capture
is present and records the mode in the report and browser viewer.

```sh
tests/feat/openpbr-furnace/run-batch.sh --suite transmission \
  --artifacts /tmp/openpbr-storm-transmission
tests/feat/openpbr-furnace/run-batch.sh --suite transmission-native \
  --artifacts /tmp/openpbr-native-transmission
tests/feat/openpbr-furnace/run-view.sh /tmp/openpbr-storm-transmission
```

Both LightUSD front ends accept `--raster-transmission native|storm-opacity`.
`native` is the default. It samples the refracted environment, and the weighted
Vulkan path can sample opaque scene color. The native checks use the half-power
furnace for energy, tint, and weight, and a patterned latlong to verify that
thick refraction moves the pattern while thin walls follow the straight ray.
The refraction travel distance is a raster approximation. The check runs
without OpenUSD and is also included in `tool-lusdrender-openpbr-furnace`.

`storm-opacity` uses MaterialX-style transmission coverage with a scene-linear
blend target. The comparison gate uses sorted mesh transparency. Intersecting
layers and the weighted approximation can differ from Storm's per-pixel
depth sort. The native/Storm distinction applies to OpenPBR mesh shading in
the Vulkan raster backends.

On the RX 9070 XT at 640×480, sorted Storm-mode MAE was 2.00 for clear and
thin-walled transmission, 3.06 for blue transmission, and 8.05 for half
weight. Both LightUSD front ends produced the same scores to two decimals,
and the two Storm apps and profiles agreed pixel-for-pixel on these cases.
The shared sphere connects each pole to the opposite ring, producing a bright
stripe in both opacity-composited renderers. A separate check with correctly
connected caps measured 0.62–6.96 MAE against `usdrecord` on `dev` at 320×240.
The shared sphere is retained for continuity with the full furnace baseline.

## Visual optics controls

Open `openpbr-optics` in the comparison viewer's Scene tree. Each group uses a
fixed camera and includes a reference for judging the pattern:

- **Coat** compares a dark substrate with and without a clear coat under a
  uniform white dome. The coat is the only specular lobe, so the bright rim
  isolates its grazing reflection.
- **Reflection** compares a sharp and a rough mirror under a colored latlong
  checker. Look for the reflected checker edges to blur as roughness increases.
- **Environment refraction** uses an IOR 1 sphere as a straight-ray reference.
  Thick glass bends the grid, thin-walled glass keeps its alignment, and the
  blue-glass variant changes only the transmission tint.
- **Through glass** keeps an emissive checkerboard behind the sphere. Compare
  the orange and teal tiles against the board-only view. LightUSD captures
  these scenes with weighted transparency to exercise screen-space refraction.

Use the LightUSD native captures to judge ray bending. Storm's opacity mode
shows the board through the material by compositing. Its images give a reference
for that appearance. These visual controls use a correctly capped sphere and
have their own capture set.

```sh
python3 tests/feat/openpbr-furnace/generate_optics.py
scripts/xctest.sh python3 tools/render_compare/capture_usd_assets_test_set.py \
  --assets-root tests/feat/openpbr-furnace \
  --test-set tests/feat/openpbr-furnace/optics-test-set.json \
  --artifacts build_ninja/render-compare-openpbr-optics --openusd-profiles dev \
  --lusdrender build_ninja/lusdview_lightrt_c_build/lusdrender \
  --lusdview build_ninja/lusdview
scripts/run-render-compare-viewer.sh --assets-root tests/feat/openpbr-furnace \
  --batch-only build_ninja/render-compare-openpbr-optics
```

## Commands

```sh
# generate / verify fixtures only
python3 tests/feat/openpbr-furnace/generate_scenes.py --check

# OpenUSD profile parity only (ctest: tool-render-compare-openpbr-profile-parity)
python3 tests/feat/openpbr-furnace/check_profiles.py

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
`tool-render-compare-openpbr-profile-parity` captures a few control, coat and
textured scenes with `usdrecord` on both installed profiles and requires the
MaterialX/OpenPBR translation to be pixel-identical (default limit 1 sRGB MAE).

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
  instead of the directional coat albedo for substrate attenuation,
* the raster direct path did not tint the substrate by `coat_color` (a coated
  distant-light case was 2.4x too bright until fixed),
* MaterialX image color space was not portable: Storm defaulted an unauthored
  `ND_image_*` to raw while LightUSD decoded 8-bit as sRGB. LightUSD now honours
  `inputs:colorspace`, and the suite authors the `colorSpace` metadata Storm
  reads.
* the CPU ignored `ND_multiply_vector2FA`/`ND_add_vector2FA` UV nodes on
  `inputs:texcoord` (the UV-scaled checker was 52 sRGB MAE off; about 3 after
  folding them into the affine),
* the raster applied `emission_luminance` twice (0.5 authored -> 0.25 output;
  the luminance-0.5 case now matches Storm to 0.05 sRGB),
* a dielectric StandardSurface converted through the explicit
  conductor/specular lobes had no diffuse lobe, so it rendered black under IBL
  (CPU 0.056 vs Storm 0.79 linear; now 2.7 sRGB MAE).

Remaining measured differences (see `RASTER_MAE_LIMITS`/`GROUP_MAE_LIMITS`):
Oren-Nayar `base_diffuse_roughness`, the coat grazing rim, the sheen/fuzz lobe,
and `specular_ior = 2`. The diagnostic tier additionally records the thin film and subsurface approximations, opacity
blending, and the StandardSurface coat energy split; run `verify.py --tier all`
and `check_lusdrender.py --all` to see them. The CPU coat energy compensation at high coat IOR is
about 15% darker than Storm and the raster (which agree with each other), and
the CPU fuzz/sheen lobe is brighter than Storm. These are reported on every run
rather than hidden behind a blanket tolerance.

Set `LIGHTUSD_DOME_IBL_DEBUG=1` when rendering with `lusdrender` to print the
baked irradiance/prefilter/LUT means and separate a bake problem from a shader
problem.

## Subsurface verification

The chart has ten closed specimens in two matched rows. The upper row is
diffuse and the lower has full subsurface weight. Read each row from left to
right as thin disc, medium disc, thick disc, wedge, and stepped tablet.
The front faces of the wedge and tablet have constant normals. Their buried
geometry creates a continuous gradient and a sharp thickness transition.

- **Rear light** isolates light transmitted by scattering. The RGB radius case
  uses one neutral tint and three mean free paths.
- **Shadow stripe** projects a sharp shadow onto both rows. Compare the short
  and long radii along the disc faces to see the skirt of light in the shadow.
- **Dome** provides a neutral environment, with a separate stage that adds a
  matte checkerboard behind the chart.

Vulkan raster shows the subsurface weight and rim response. The current Vulkan
and Storm capture paths show neither the geometric stripe shadow nor a
thickness-dependent glow. The CPU test checks that glow and the actual stripe
profile using linear face luminance, channel ordering, and control masks.
The Monte Carlo mode currently targets homogeneous, index-matched OpenPBR
shells illuminated by distant lights or a dome. Use the higher-sample report
to review the color and profile of the diagnostic cases.

From the repository root:

```sh
suite=tests/feat/openpbr-furnace
renderer=build_ninja/lusdview_lightrt_c_build/lusdrender
captures=build_ninja/subsurface-compare
python3 "$suite/generate_subsurface.py"
python3 tools/render_compare/capture_usd_assets_test_set.py \
  --test-set "$suite/subsurface-test-set.json" --assets-root "$suite" \
  --lusdrender "$renderer" --artifacts "$captures" --width 735
python3 "$suite/check_subsurface.py" "$renderer" build_ninja/subsurface-metrics \
  --captures "$captures"
scripts/run-render-compare-viewer.sh --assets-root "$suite" "$captures"
```

The capture batch requires the configured OpenUSD installs and GPU access.
The CPU check runs independently and writes 256/512-sample renders and JSON
metrics. With `--captures`, it also links the annotated plot from the CPU
random-walk capture's settings in the viewer. Plot generation uses Matplotlib.
