#!/usr/bin/env python3
"""Check reference camera light normalization and constant attenuation."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from check_lusdrender_smoke import read_png_rgba

SCENE = '''#usda 1.0
(upAxis = "Y")
def Mesh "Plane" (
 prepend apiSchemas = ["MaterialBindingAPI"]
) {
 uniform token subdivisionScheme = "none"
 uniform bool doubleSided = true
 point3f[] points = [(-1,-1,0),(1,-1,0),(1,1,0),(-1,1,0)]
 int[] faceVertexCounts = [4]
 int[] faceVertexIndices = [0,1,2,3]
 float xformOp:rotateY = 0
 uniform token[] xformOpOrder = ["xformOp:rotateY"]
 rel material:binding = </Mat>
}
def Material "Mat" {
 token outputs:surface.connect = </Mat/Surface.outputs:surface>
 def Shader "Surface" {
  uniform token info:id = "UsdPreviewSurface"
  color3f inputs:diffuseColor = (0.5,0.5,0.5)
  float inputs:metallic = 0
  float inputs:roughness = 1
  float inputs:ior = 1
  token outputs:surface
 }
}
def Camera "Near" {
 token projection = "orthographic"
 float horizontalAperture = 30
 float verticalAperture = 30
 float2 clippingRange = (0.1, 100)
 double3 xformOp:translate = (0,0,4)
 uniform token[] xformOpOrder = ["xformOp:translate"]
}
def Camera "Far" {
 token projection = "orthographic"
 float horizontalAperture = 30
 float verticalAperture = 30
 float2 clippingRange = (0.1, 100)
 double3 xformOp:translate = (0,0,40)
 uniform token[] xformOpOrder = ["xformOp:translate"]
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('renderer', type=Path)
    parser.add_argument('--vk-device', type=int)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='lusdr-camera-light-') as tmp:
        scene = Path(tmp) / 'scene.usda'
        scene.write_text(SCENE, encoding='utf-8')

        def capture_rgb(name, camera='Near', flag='-referenceCameraLight',
                        backend='vulkan', average_radius=0):
            output = Path(tmp) / (name + '.png')
            cmd = [str(args.renderer.resolve()), str(scene), str(output),
                   '-camera', '/' + camera,
                   '-width', '64', '-height', '64', '-ambient', '0']
            if flag:
                cmd.append(flag)
            if backend == 'vulkan':
                cmd += ['-vkRaster']
                if args.vk_device is not None:
                    cmd += ['-vkDevice', str(args.vk_device)]
            else:
                cmd += ['-displayTransform', 'srgb', '-materialShading', 'lightrt-bsdf']
            subprocess.run(cmd, check=True, timeout=120)
            width, height, rgba = read_png_rgba(output)
            x0 = max(0, width // 2 - average_radius)
            x1 = min(width, width // 2 + average_radius + 1)
            y0 = max(0, height // 2 - average_radius)
            y1 = min(height, height // 2 + average_radius + 1)
            count = (x1 - x0) * (y1 - y0)
            return tuple(round(sum(
                rgba[(y * width + x) * 4 + channel]
                for y in range(y0, y1) for x in range(x0, x1)
            ) / count) for channel in range(3))

        for backend in ('cpu', 'vulkan'):
            colors = [capture_rgb(backend + '-near', backend=backend),
                      capture_rgb(backend + '-far', camera='Far', backend=backend),
                      capture_rgb(backend + '-additive',
                                  flag='-referenceCameraLightAdd', backend=backend)]
            # 50% diffuse reflectance with unit SimpleLight gives sRGB 188.
            if max(abs(channel - 188) for channel in colors[0]) > 3:
                raise AssertionError(
                    f'{backend} incorrect SimpleLight normalization: {colors[0]}')
            if max(abs(a - b) for a, b in zip(colors[0], colors[1])) > 5:
                raise AssertionError(
                    f'{backend} camera light varies with distance: {colors}')
            if colors[2] != colors[0]:
                raise AssertionError(
                    f'{backend} additive camera light has different radiance: {colors}')
            print(f'PASS: {backend} camera light near, far, and additive RGB {colors}')

        # A face-on plane cannot detect a missing NdotL in the specular term.
        # Rotate its normal away from the view-attached camera light and require
        # CPU PreviewSurface and Vulkan raster to retain the same projected-light
        # response.
        for angle in (0, 30, 60):
            scene.write_text(SCENE.replace(
                'float xformOp:rotateY = 0',
                f'float xformOp:rotateY = {angle}'), encoding='utf-8')
            cpu_rgb = capture_rgb(f'cpu-angle-{angle}', backend='cpu')
            vk_rgb = capture_rgb(f'vulkan-angle-{angle}', backend='vulkan')
            if max(abs(a - b) for a, b in zip(cpu_rgb, vk_rgb)) > 3:
                raise AssertionError(
                    f'CPU/Vulkan PreviewSurface response differs at {angle} degrees: '
                    f'{cpu_rgb} vs {vk_rgb}')
            print(f'PASS: angled camera-light response {angle}° CPU/Vulkan '
                  f'{cpu_rgb}/{vk_rgb}')

        # Exercise the PreviewSurface GGX highlight away from normal incidence.
        # The Storm-compatible raster path must include the projected-light
        # factor N·L on its direct specular term, just as OpenUSD's
        # previewSurface.glslfx does.
        specular_scene = (SCENE.replace('float inputs:roughness = 1',
                                        'float inputs:roughness = 0.4')
                                .replace('float inputs:ior = 1',
                                         'float inputs:ior = 1.5'))
        for angle in (0, 30, 60):
            scene.write_text(specular_scene.replace(
                'float xformOp:rotateY = 0',
                f'float xformOp:rotateY = {angle}'), encoding='utf-8')
            cpu_rgb = capture_rgb(f'cpu-specular-angle-{angle}', backend='cpu',
                                  average_radius=2)
            vk_rgb = capture_rgb(f'vulkan-specular-angle-{angle}', backend='vulkan',
                                 average_radius=2)
            if max(abs(a - b) for a, b in zip(cpu_rgb, vk_rgb)) > 8:
                raise AssertionError(
                    f'CPU/Vulkan PreviewSurface specular response differs at '
                    f'{angle} degrees: {cpu_rgb} vs {vk_rgb}')
            print(f'PASS: angled specular response {angle}° CPU/Vulkan '
                  f'{cpu_rgb}/{vk_rgb}')

        scene.write_text(SCENE, encoding='utf-8')

        # A saturated display color has no green/blue diffuse response.
        # The unbound fallback contributes the neutral Blinn–Phong highlight.
        scene.write_text(SCENE.replace('rel material:binding = </Mat>',
                        'color3f[] primvars:displayColor = [(0.8, 0, 0)]'),
                        encoding='utf-8')
        for backend in ('cpu', 'vulkan'):
            rgb = capture_rgb(backend + '-display-color', backend=backend)
            if max(abs(actual - expected) for actual, expected in
                   zip(rgb, (243, 89, 89))) > 3:
                raise AssertionError(f'{backend} display-color fallback: {rgb}')
            print(f'PASS: {backend} display-color fallback RGB {rgb}')

        # Both PreviewSurface workflows have the same dielectric F0 here.
        # The packed metallic-workflow marker must not broaden the highlight.
        dielectric = SCENE.replace('float inputs:roughness = 1',
                                   'float inputs:roughness = 0.5').replace(
                                       'float inputs:ior = 1', 'float inputs:ior = 1.5')
        highlights = []
        for workflow in (0, 1):
            scene.write_text(dielectric.replace('float inputs:metallic = 0',
                f'float inputs:metallic = 0\n  int inputs:useSpecularWorkflow = {workflow}'
                '\n  color3f inputs:specularColor = (0.04, 0.04, 0.04)'),
                encoding='utf-8')
            highlights.append(capture_rgb(f'workflow-{workflow}'))
        if max(abs(a - b) for a, b in zip(*highlights)) > 2:
            raise AssertionError(f'PreviewSurface workflow changed roughness: {highlights}')
        print(f'PASS: matching dielectric highlights across workflows {highlights}')

        # Use a fully metallic surface so there is no diffuse contribution to
        # obscure the specular lobe whose invariance this check measures.
        metallic = (SCENE.replace('(0.5,0.5,0.5)', '(0.1,0.1,0.1)')
                           .replace('inputs:metallic = 0', 'inputs:metallic = 1')
                           .replace('inputs:roughness = 1', 'inputs:roughness = 0.8')
                           .replace('inputs:ior = 1', 'inputs:ior = 1.5'))
        # Transparent opacity attenuates diffuse, but leaves the PreviewSurface
        # metallic Fresnel tint unchanged. Compare each opacity to the opaque
        # reference instead of hard-coding a display RGB value.
        for backend in ('cpu', 'vulkan'):
            highlights = []
            for opacity in (1, 0.25, 0):
                surface = (f'  float inputs:opacity = {opacity}\n'
                           '  token inputs:opacityMode = "transparent"\n'
                           '  token outputs:surface\n')
                scene.write_text(metallic.replace('  token outputs:surface\n', surface),
                                 encoding='utf-8')
                highlights.append(capture_rgb(
                    f'{backend}-metal-opacity-{opacity}', backend=backend,
                    average_radius=4))
            opaque, quarter, zero = highlights
            if any(max(abs(channel - expected) for channel, expected in zip(rgb, opaque)) > 3
                   for rgb in (quarter, zero)):
                raise AssertionError(
                    f'{backend} transparent metallic highlight changed with opacity: '
                    f'{highlights}')
            print(f'PASS: {backend} transparent metallic opacity preserves highlight RGB '
                  f'{highlights}')

        sphere_template = '''
def SphereLight "Key" {
 float inputs:intensity = 4
 float inputs:radius = RADIUS
 bool inputs:normalize = NORMALIZE
 double3 xformOp:translate = (0,0,8)
 uniform token[] xformOpOrder = ["xformOp:translate"]
}
'''
        brightness = {}
        for normalize in (0, 1):
            for radius in (0.5, 1):
                scene.write_text(SCENE + sphere_template.replace('RADIUS', str(radius))
                                 .replace('NORMALIZE', str(normalize)), encoding='utf-8')
                brightness[normalize, radius] = capture_rgb(
                    f'sphere-{normalize}-{radius}', flag=None)[0]
        if brightness[0, 1] - brightness[0, 0.5] < 20:
            raise AssertionError(f'unnormalized sphere ignores projected area: {brightness}')
        if abs(brightness[1, 1] - brightness[1, 0.5]) > 2 or brightness[1, 1] < 4:
            raise AssertionError(f'normalized sphere changes brightness with size: {brightness}')
        print(f'PASS: sphere radius and normalization RGB samples {brightness}')


if __name__ == '__main__':
    main()
