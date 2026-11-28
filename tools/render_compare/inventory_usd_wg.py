#!/usr/bin/env python3
"""List USD-WG stages and nearby license evidence for manual review."""
import argparse
import json
from pathlib import Path

# Prefixes with asset-specific terms override the repository-wide Apache grant.
# Keep links to the upstream text; this inventory is not a substitute for its
# attribution, share-alike, and non-commercial conditions.
LICENSES = {
    'full_assets/StandardShaderBall/': ('CC-BY-4.0', 'full_assets/StandardShaderBall/README.md'),
    'full_assets/OpenChessSet/': ('CC-BY-4.0', 'full_assets/OpenChessSet/README.md'),
    'full_assets/ElephantWithMonochord/': ('CC-BY-SA-4.0', 'full_assets/ElephantWithMonochord/Readme.md'),
    'full_assets/CarbonFrameBike/': ('CC-BY-SA-4.0', 'full_assets/CarbonFrameBike/Readme.md'),
    'full_assets/Vehicles/': ('CC0-1.0', 'full_assets/Vehicles/readme.md'),
    'full_assets/Teapot/': ('CC0-1.0', 'full_assets/Teapot/README.md'),
    'full_assets/McUsd/': ('excluded', 'full_assets/McUsd/README.md'),
    'test_assets/ColorSpaceTests/MaterialX/': ('CC-BY-ND-4.0', 'test_assets/ColorSpaceTests/MaterialX/README.md'),
    'test_assets/ColorSpaceTests/UsdPreviewSurface/': ('CC-BY-ND-4.0', 'test_assets/ColorSpaceTests/UsdPreviewSurface/README.md'),
    'test_assets/USDZ/BrainStem/': ('unresolved', 'test_assets/USDZ/BrainStem/README.md'),
    'test_assets/USDZ/DamagedHelmet/': ('CC-BY-NC', 'test_assets/USDZ/DamagedHelmet/README.md'),
    'test_assets/NormalsTextureBiasAndScale/': ('CC-BY-NC-SA', 'test_assets/NormalsTextureBiasAndScale/README.md'),
    'test_assets/TextureCoordinateTest/': ('CC-BY-4.0', 'test_assets/TextureCoordinateTest/README.md'),
    'test_assets/AlphaBlendModeTest/': ('CC-BY-4.0', 'test_assets/AlphaBlendModeTest/Readme.md'),
    'test_assets/AlphaBlendSortTest/': ('CC0-1.0', 'test_assets/AlphaBlendSortTest/Readme.md'),
    'test_assets/RoughnessTest/': ('CC0-1.0', 'test_assets/RoughnessTest/readme.md'),
    'test_assets/TextureTransformTest/': ('CC0-1.0', 'test_assets/TextureTransformTest/Readme.md'),
}
for name in ('CesiumMan', 'RiggedFigure', 'RiggedSimple', 'BoxAnimated'):
    LICENSES[f'test_assets/USDZ/{name}/'] = ('CC-BY-4.0', f'test_assets/USDZ/{name}/README.md')
for name in ('InterpolationTest', 'AnimatedTriangle'):
    LICENSES[f'test_assets/USDZ/{name}/'] = ('CC0-1.0', f'test_assets/USDZ/{name}/README.md')

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--assets-root', type=Path, default=Path(__file__).resolve().parents[2] / 'usd-wg/assets')
args = parser.parse_args()
root = args.assets_root.resolve(strict=True)
records = []
for category in ('test_assets', 'full_assets'):
    for scene in sorted((root / category).rglob('*')):
        if not scene.is_file() or scene.suffix.lower() not in ('.usd', '.usda', '.usdc', '.usdz'):
            continue
        asset_dir = root / category / scene.relative_to(root / category).parts[0]
        evidence = sorted(str(p.relative_to(root)) for p in asset_dir.iterdir()
                          if p.is_file() and (p.name.lower().startswith(('license', 'licence', 'readme', 'notice'))))
        relative = str(scene.relative_to(root))
        license_name, license_source = next(
            (value for prefix, value in sorted(LICENSES.items(), key=lambda item: -len(item[0]))
             if relative.startswith(prefix)), ('Apache-2.0', 'LICENSE'))
        records.append({'scene': relative, 'license': license_name,
                        'license_source': license_source, 'license_evidence': evidence,
                        'blender_reproduction': 'excluded' if license_name in
                        ('excluded', 'unresolved', 'CC-BY-ND-4.0') else 'permitted with license conditions'})
print(json.dumps({'assets_root': str(root), 'scenes': records}, indent=2))
