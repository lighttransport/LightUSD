# LTE SpectralAPI Extension Proposal

> **STATUS: v1.0 DRAFT — partly implemented.** Values of the `wavelength:` attributes already
> load and round-trip. Numerics (CIE illuminant tables, blackbody, Sellmeier, `spectrum8`
> encode/decode) are implemented in `src/spectral/` and tested. Tydra population from a stage,
> spectral textures, fluorescence and registration of the metadata keys are not. No AOUSD or
> OpenUSD spectral schema exists (UsdLux normalises emission to an RGB reference); this
> namespace is an LTE extension and may be renamed if one appears.

## Revision History

| Version | Status | Date | Notes |
|---------|--------|------|-------|
| 0.9 | Draft (unimplemented) | 2024 | Initial proposal |
| 1.0 | Draft (partly implemented) | 2026-12 | `spectrum8` moments, spectral textures, fluorescence, blackbody preset, CIE tables |
| 1.1 | Draft (partly implemented) | 2026-12 | CSV and JSON spectral input files (`wavelength:*:file`, `spectralColumn`) |

## Extension Name

`LTESpectralAPI`

## Overview

This proposal introduces spectral data support for USD, enabling physically-based rendering with wavelength-dependent material properties. The `wavelength:` namespace is reserved for all spectral attributes.

## Implementation Status

| Item | Source | State |
|------|--------|-------|
| `wavelength:*` attribute values (`float2[]`, `float[]`, `asset`) | reader | Load and round-trip. Checked with `lusdcat` |
| Metadata `unitForWavelength`, `iorInterpolation`, `illuminantPreset`, `colorTemperature` | reader | Preserved verbatim; no "unknown metadata" warning (`ascii-parser-utils.cc`, `ascii-parser-metadata.cc`) |
| CIE illuminant SPDs A, D50, D65, E, F1, F2, F7, F11 | `src/spectral/lte_illuminants.inc` | Implemented: 380-780 nm, 5 nm, from the CIE tables (`scripts/gen-lte-illuminants.py`) |
| Blackbody preset | `lte_blackbody_eval` | Implemented |
| Sellmeier IOR | `lte_sellmeier_ior` | Implemented, tested against BK7 |
| `spectrum8` encode/decode | `lte_spectrum8_*` | Implemented; 0.0127 mean absolute reflectance error on the 24 ColorChecker patches |
| Tydra `SpectralEmission::evaluate` presets | `src/legacy/tydra/render-data-pprint.cc` | Uses the tables (compiles; not exercised by a test) |
| Tydra `SpectralData` cubic interpolation | same | Catmull-Rom shared with `lte_sampled_eval` (`CatmullRomAt`); compiles, not exercised by a test; `lte_sampled_eval` itself is tested to reproduce linear data |
| `wavelength:emission` on lights | `src/legacy` reader, writer, Tydra | Stage data reaches `RenderLight::spd_emission` with `illuminantPreset` (A, D50, D65, E, F1, F2, F7, F11, blackbody), `colorTemperature`, `unitForWavelength` and `interpolation`. Tested from USDA (`tydra_light_spectral_preset_usda_test`) |
| Populating material `spd_reflectance` / `spd_ior` from a stage | Tydra | `UsdPreviewSurface` shader, falling back to the Material prim, with `unitForWavelength` and `iorInterpolation` (sellmeier from three (B, C) pairs); tested from USDA. `OpenPBRSurface` too; Material-prim fallback tested through the converter |
| Spectral EXR textures | `src/spectral/lte_spectral_image.{h,c}`, Tydra | Loader to 8 coefficients per texel (file and memory), bilinear filtering; tested on the 24 patch EXRs (`core_lte_spectral_image`). `asset wavelength:reflectance:texture` on the shader or Material reaches `spd_reflectance_texture` of `PreviewSurfaceShader` and `OpenPBRSurfaceShader` (TinyEXR v3 builds; `tydra_material_spectral_texture_test`). `lusd-spectral-export <stage> <prefix>` writes it (or a 1 x 1 texture from `wavelength:reflectance` samples) as `.spdtex`; LightRT's `spectral_checker --spdtex` renders it and matches the measured bands (dE00 0.06 under D65). `<prefix>materials.mtlx` carries the sampled `wavelength:reflectance` and `wavelength:ior` (Sellmeier B and C) as a `lightbsdf_spectral_surface` (EXT-004); LightRT's `mtlxrender --spectral` encodes the samples as cosine-8 or, for peaky data such as band-cut filters, an adaptive knot curve (linear / held / Hermite segments) under its error budget, and path-traces them with importance-sampled hero wavelengths. Spectral textures reach it as `image` nodes of type `spectrum8` (`.spdtex`, bilinear per texel, cosine-8). The attribute metadata `spectralTolerance` (CIEDE2000 budget, float) and `spectralEncoding` (`auto`, `cosine8`, `knots`) on `wavelength:reflectance` are read into `SpectralData::tolerance` / `encoding` and exported as `fit tol= enc=` options (`tydra_material_spectral_usda_test`) |
| CSV / JSON spectral input files (`asset wavelength:{reflectance,ior,emission}:file`, `spectralColumn`) | `src/spectral/lte_spectral_file.{h,c}`, Tydra | Parser tested under ASan/UBSan (`core_lte_spectral_file`: CSV delimiters, header/unit/scale, JSON layouts incl. PhysLight cameras, malformed input); Tydra reads it into `spd_reflectance`, `spd_ior`, `spd_emission` (see "Spectral input files") |
| Fluorescence | | Specified below; not implemented |

## Stage/Layer Metadata

| Metadata | Type | Default | Description |
|----------|------|---------|-------------|
| `unitForWavelength` | string | `"nanometers"` | Global unit for wavelength values in the USD Layer/Stage |

### Supported Units

- `"nanometers"` (nm) - Default, typical range [380, 780]
- `"micrometers"` (um) - Typical range [0.38, 0.78]

## Attributes

The `wavelength:` namespace is introduced for spectral data representation.

### wavelength:reflectance

| Property | Value |
|----------|-------|
| Type | `float2[]` |
| Description | Spectral reflectance as (wavelength, reflectance) pairs |

- **Wavelength range**: Typically `[380, 780]` nm (visible spectrum)
- **Reflectance range**: `[0.0, 1.0]`

**Example:**
```
float2[] wavelength:reflectance = [(450, 0.2), (550, 0.4), (650, 0.9)]
```

### wavelength:ior

| Property | Value |
|----------|-------|
| Type | `float2[]` |
| Description | Spectral index of refraction as (wavelength, IOR) pairs |

- **IOR range**: Typically `[1.0, 4.0]`
- **Fallback**: When only a scalar `ior` value exists, it is interpreted as the IOR at wavelength 550 nm (green light)

**Example:**
```
float2[] wavelength:ior = [(450, 1.52), (550, 1.50), (650, 1.48)]
```

### wavelength:emission

| Property | Value |
|----------|-------|
| Type | `float2[]` |
| Description | Spectral power distribution (SPD) for light sources as (wavelength, irradiance) pairs |

- **Wavelength range**: Typically `[380, 780]` nm (visible spectrum)
- **Irradiance unit**: `W m^-2 nm^-1` (watts per square metre per nanometre) when `unitForWavelength = "nanometers"`
- **Irradiance unit**: `W m^-2 um^-1` (watts per square metre per micrometre) when `unitForWavelength = "micrometers"`

Intended for UsdLux light primitives (DistantLight, RectLight, SphereLight, etc.) to define physically accurate spectral emission. SPD values may be given explicitly, or via the `illuminantPreset` metadata (see below).

**Example:**
```
def RectLight "SpectralLight" {
    float2[] wavelength:emission = [
        (400, 0.1), (450, 0.8), (500, 1.2), (550, 1.5),
        (600, 1.3), (650, 0.9), (700, 0.4)
    ]
}
```

## Attribute Metadata

### For wavelength:reflectance

| Metadata | Type | Description |
|----------|------|-------------|
| `unitForWavelength` | string | Per-attribute wavelength unit (overrides global setting) |

### For wavelength:ior

| Metadata | Type | Default | Description |
|----------|------|---------|-------------|
| `iorInterpolation` | string | `"linear"` | Interpolation method for IOR values |

#### Interpolation Methods

| Value | Description |
|-------|-------------|
| `"linear"` | Piecewise linear interpolation (default) |
| `"held"` | USD Held interpolation (step function) |
| `"cubic"` | Piecewise cubic interpolation (smooth) |
| `"sellmeier"` | Sellmeier equation interpolation |

**Sellmeier Interpolation:**

When `iorInterpolation = "sellmeier"`, the IOR values are interpreted as Sellmeier coefficients:

```
wavelength:ior = [(B1, C1), (B2, C2), (B3, C3)]
```

Where C1, C2, C3 have units of `[um^2]`. The Sellmeier equation:

```
n^2(lambda) = 1 + (B1 * lambda^2) / (lambda^2 - C1)
                + (B2 * lambda^2) / (lambda^2 - C2)
                + (B3 * lambda^2) / (lambda^2 - C3)
```

### For wavelength:emission

| Metadata | Type | Default | Description |
|----------|------|---------|-------------|
| `unitForWavelength` | string | `"nanometers"` | Per-attribute wavelength unit (overrides global setting) |
| `emissionInterpolation` | string | `"linear"` | Interpolation method for emission values |
| `illuminantPreset` | string | none | Standard illuminant preset name (use with empty attribute value) |

#### Standard Illuminant Presets

When `illuminantPreset` metadata is specified, the attribute value can be left empty. The renderer should use the built-in SPD data for the specified illuminant.

| Preset | Description |
|--------|-------------|
| `"a"` | CIE Standard Illuminant A (incandescent/tungsten, 2856K) |
| `"d50"` | CIE Standard Illuminant D50 (horizon daylight, 5003K) |
| `"d65"` | CIE Standard Illuminant D65 (noon daylight, 6504K) |
| `"e"` | CIE Standard Illuminant E (equal energy) |
| `"f1"` | CIE Fluorescent Illuminant F1 (daylight fluorescent) |
| `"f2"` | CIE Fluorescent Illuminant F2 (cool white fluorescent) |
| `"f7"` | CIE Fluorescent Illuminant F7 (D65 simulator) |
| `"f11"` | CIE Fluorescent Illuminant F11 (narrow-band cool white) |

**Example (using preset):**
```
def DistantLight "Sunlight" (
    float2[] wavelength:emission (
        illuminantPreset = "d65"
    )
)
{
    float2[] wavelength:emission = []
}
```

**Example (preset with intensity scale):**
```
def RectLight "StudioLight" (
    float2[] wavelength:emission (
        illuminantPreset = "d50"
    )
)
{
    float2[] wavelength:emission = []
    float inputs:intensity = 500.0
}
```

When both `illuminantPreset` and explicit SPD values are provided, the explicit values take precedence.

#### Irradiance Units by Wavelength Unit

| `unitForWavelength` | Irradiance Unit | Description |
|---------------------|-----------------|-------------|
| `"nanometers"` | W m^-2 nm^-1 | Watts per square metre per nanometre |
| `"micrometers"` | W m^-2 um^-1 | Watts per square metre per micrometre |

Interpolation methods are `linear` (default), `held`, and `cubic` (same as `wavelength:ior`, minus `sellmeier`).

### For Spectral Textures (assetInfo)

| Metadata | Type | Description |
|----------|------|-------------|
| `wavelengths` | `double[]` | Wavelength assignment for each channel/layer in multichannel textures |

Applicable to multichannel/multilayer texture formats (TIFF, EXR). This metadata is used when the image file does not contain embedded wavelength information.

**Example:**
```
asset inputs:spectralTexture = @spectral.exr@
asset inputs:spectralTexture.assetInfo = {
    double[] wavelengths = [450.0, 550.0, 650.0]
}
```

## Spectral input files: CSV and JSON (v1.1)

Measured spectra usually arrive as spreadsheets or JSON, not as USD arrays. Three file-valued attributes
read them directly, so a stage can point at data without a conversion step:

```
asset wavelength:reflectance:file = @gold.csv@
asset wavelength:ior:file         = @bk7.json@
asset wavelength:emission:file    = @d65_led.csv@ (spectralColumn = "led_3000K")
```

| Attribute | On | Fills | Wins over the file |
|-----------|----|-------|--------------------|
| `asset wavelength:reflectance:file` | shader or Material prim | `spd_reflectance` | inline `float2[] wavelength:reflectance` |
| `asset wavelength:ior:file` | shader or Material prim | `spd_ior` (tabulated; no Sellmeier) | inline `float2[] wavelength:ior` |
| `asset wavelength:emission:file` | lights | `spd_emission` | inline `float2[] wavelength:emission` or an `illuminantPreset` |

Attribute metadata applies to the file as it does to inline samples and overrides the file header:
`unitForWavelength`, `iorInterpolation` / `interpolation`, `spectralTolerance`, `spectralEncoding`,
and, new for files, `spectralColumn` (string): the spectrum to use from a multi-spectrum file, either its
name or a 0-based index. The default is the first. A file that cannot be read or parsed produces a
warning that names the attribute, file and line, and leaves the property unset (never a partial spectrum).

The implementation is `src/spectral/lte_spectral_file.{h,c}` (pure C11, no dependencies, reusable by
renderers) and `ReadSpectralFile` / `ReadSpectralMaterialFiles` in Tydra.

### Common rules

- **Samples** are (wavelength, value) pairs with non-decreasing wavelengths. Repeating a wavelength is
  allowed and encodes a step. Values and wavelengths must be finite (`nan`, `inf` are rejected).
  At least two samples are required.
- **Wavelength unit**: `nanometers` (default) or `micrometers`, stated by the file's `unit`, by the
  header cell (`wavelength (nm)`, `[um]`), or by attribute metadata. No guessing from magnitude.
- **Missing values** (an empty CSV cell, a JSON `null`) drop that sample from that spectrum only.
- **Scale**: `scale` multiplies the values (for example 0.01 for percent). A per-spectrum JSON `scale` is applied
  to that spectrum's values and the top-level `scale` to every spectrum (they multiply).
- **No extrapolation or resampling** takes place at load time; the renderer evaluates the samples as it
  does inline ones.
- **Limits**: 4096 spectra, 1,000,000 samples, JSON nesting depth 16; input is untrusted.

### Metadata fields (both formats)

| Field | Type | Meaning |
|-------|------|---------|
| `unit` | `nanometers` \| `micrometers` | Wavelength unit (aliases `nm`, `um`, `µm`) |
| `quantity` | string | Physical quantity, e.g. `reflectance`, `ior`, `emission`, `sensitivity`; informational |
| `interpolation` | `linear` \| `held` \| `cubic` | Suggested interpolation; metadata on the attribute wins |
| `scale` | number | Multiplier for the values (default 1) |
| `source` | string | Provenance (citation, URL, instrument); copied to the render data, never interpreted |
| `license` | string | Data licence (SPDX id preferred) |

### CSV

UTF-8, optional BOM, LF or CRLF. The delimiter is detected from the first data line: `,`, `;`, a tab,
else whitespace. Blank lines are ignored.

```
# unit: nanometers
# quantity: reflectance
# interpolation: linear
# source: measured, X-Rite ColorChecker patch 17
# license: CC0-1.0
wavelength,gold,silver
400,0.30,0.95
450,0.35,0.96
```

- **Comment lines** start with `#`. `# key: value` with a metadata field name above sets that field;
  other comments are ignored.
- **Header** (optional): the first non-comment line, when its first cell is not a number. Column 0 is the
  wavelength; the other cells name the spectra. Without a header the spectra are named `col0`, `col1`, ...
  (value columns, in order). A header cell of the form `wavelength (nm)` or `wavelength [um]` states the unit.
- **Data**: column 0 is the wavelength; every other column is one spectrum.

### JSON

One object (UTF-8). Unknown keys are ignored. Three layouts:

1. **Shared grid** (one or more spectra):
   ```json
   { "format": "lte-spectrum", "version": 1, "unit": "nanometers", "quantity": "emission",
     "interpolation": "linear", "source": "...", "license": "CC0-1.0",
     "wavelengths": [400, 500, 600, 700],
     "spectra": { "flat": [1, 1, 1, 1], "ramp": { "values": [0, 50, 100, 150], "scale": 0.01 } } }
   ```
   `spectra` is an object (the keys are the names) or an array (named `col0`, ...; an element may be an object with `name`,
   `values` and `scale`). A single spectrum may use `"values": [...]` in place of `spectra`.
2. **Sample pairs** (one spectrum): `"samples": [[400, 0.3], [450, 0.35]]`.
3. **PhysLight cameras** (read as is, so the `physlight/src` files load unchanged):
   `spectral_data.index.main` names the channels (`R`, `G`, `B`), and `spectral_data.data.main` maps a
   wavelength (string key, in any order) to one value per channel. The header's `license` is read.

Select with `spectralColumn`: `"B"` picks the PhysLight blue channel.

### Interaction with encoding

File samples are ordinary `SpectralData`: `spectralEncoding` / `spectralTolerance` decide whether the
renderer fits cosine-8 or an adaptive knot curve. Peaky data (band-cut filters, LED lines) belongs in a file
with `spectralEncoding = "knots"` and no resampling.

## Compact reflectance: `spectrum8` (v1.0)

Eight coefficients of the cosine series used by LightBSDF spectral (EXT-004,
`doc/design/lightbsdf-spectral.md` in the conformance repository):

```
s(lambda) = sum_{k=0..7} c_k cos(k pi t),   t = (lambda - 380 nm) / 400 nm,  380 <= lambda <= 780
```

Decoded values are clamped to [0, 1] for reflectance and transmittance, and to >= 0 for
emission shapes; the spectrum is 0 outside 380-780 nm. Eight terms give a mean CIEDE2000 of 0.40
(max 1.39) against the 401-band ColorChecker data under D65; under narrow-band F11 the max is 2.86.

| Attribute | Type | Meaning |
|-----------|------|---------|
| `wavelength:reflectance:moments` | `float[8]` | `spectrum8` coefficients. Takes precedence over `wavelength:reflectance` samples |
| `wavelength:reflectance:texture` | `asset` | Spectral OpenEXR (`T.<wavelength>nm` channels or the Fourier layout); resampled to 8 coefficients at load |

Samples and coefficients describe the same spectrum; a writer that has both writes both, and a
reader uses the coefficients. `wavelength:reflectance:texture` composes with the samples as a
multiplier on the sampled or coefficient value (texel x constant), following the usual
`inputs:` / texture pattern.

Other names derived from the same pattern: `wavelength:transmission`, `wavelength:emission:moments`
(shape only; luminance stays in `inputs:intensity`).

## Fluorescence (v1.0)

For the diffuse and subsurface lobes of a material.

| Attribute | Type | Meaning |
|-----------|------|---------|
| `wavelength:fluorescence:excitation` | `float2[]` or `float[8]` via `:moments` | Absorbed fraction per wavelength, in [0, 1] |
| `wavelength:fluorescence:emission` | `float2[]` or `float[8]` via `:moments` | Emission shape; normalised to unit integral at evaluation |
| `wavelength:fluorescence:yield` | `float` | Energy quantum yield in [0, 1]. 0 disables |

Semantics are given in the LightBSDF spectral design document: the absorbed energy
`a(l) rho(l) L(l)` is re-emitted with the shape `E` and yield `Phi`; total energy does not
increase for `Phi <= 1`, but the per-wavelength albedo bound no longer holds.

## Blackbody preset (v1.0)

`wavelength:emission` with metadata `illuminantPreset = "blackbody"` and
`colorTemperature = <Kelvin>` (float, > 0). The SPD is the Planck distribution scaled to 100 at
560 nm, like the CIE presets. Without a positive `colorTemperature` the preset is empty.

## Future Work

- Spectral textures from several single-channel images (UDIM-like patterns)
- Sample `spd_reflectance_texture` in the path tracers (LightRT, Vulkan); only the `spectral_checker` tool does so now
- Port `src/spectral` and its tests to `lightusd/dev`

## References

- [CIE Standard Illuminants](https://cie.co.at/)
- [Sellmeier Equation (Wikipedia)](https://en.wikipedia.org/wiki/Sellmeier_equation)
- Fichet et al., An OpenEXR Layout for Spectral Images, JCGT 10(3), 2021
