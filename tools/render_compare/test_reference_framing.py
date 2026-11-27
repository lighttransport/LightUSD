#!/usr/bin/env python3
"""Check reference selection for generated comparison cameras."""
from pathlib import Path
import json
import re
import tempfile
import unittest

try:
    from PIL import Image, ImageDraw
except ImportError:
    Image = ImageDraw = None

from capture_usd_assets_test_set import camera_layer, reference_shape, use_reference_camera_light
from render_compare_mcp import CaptureServer, composite_usdrecord_background, native_args, settings
from serve_viewer import load_capture


@unittest.skipIf(Image is None, 'Pillow is required for reference inspection')
class ReferenceFramingTest(unittest.TestCase):
    def test_clean_reference_precedes_usdview_chrome(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            scene = root / 'scene.usda'
            scene.touch()
            folder = root / 'screenshots'
            folder.mkdir()
            for name, box in [('20220603-usdview.png', (40, 40, 59, 59)),
                              ('gltf-reference.jpg', (10, 10, 89, 89))]:
                image = Image.new('RGB', (100, 100), (0, 0, 0))
                ImageDraw.Draw(image).rectangle(box, fill=(255, 255, 255))
                image.save(folder / name)
            result = reference_shape(scene)
            self.assertEqual(result['image'], 'gltf-reference.jpg')
            self.assertGreater(result['width_fraction'], 0.7)

    def test_scene_named_reference_precedes_sibling_asset_screenshot(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            scene = root / 'basicTextured.usda'
            scene.touch()
            folder = root / 'screenshots'
            folder.mkdir()
            for name, box in [('basic.png', (5, 5, 94, 94)),
                              ('basicTextured_brasstiled.png', (20, 20, 79, 79))]:
                image = Image.new('RGB', (100, 100), (0, 0, 0))
                ImageDraw.Draw(image).rectangle(box, fill=(255, 255, 255))
                image.save(folder / name)
            result = reference_shape(scene)
            self.assertEqual(result['image'], 'basicTextured_brasstiled.png')
            self.assertLess(result['width_fraction'], 0.75)

    def test_low_contrast_reference_subject_is_not_reduced_to_core(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            scene = root / 'scene.usda'
            scene.touch()
            folder = root / 'screenshots'
            folder.mkdir()
            image = Image.new('RGB', (160, 100), (100, 100, 100))
            draw = ImageDraw.Draw(image)
            draw.rectangle((20, 25, 139, 74), fill=(84, 84, 84))
            draw.rectangle((65, 40, 94, 59), fill=(60, 60, 60))
            image.save(folder / 'gltf-reference.png')
            result = reference_shape(scene)
            self.assertGreater(result['width_fraction'], 0.70)
            self.assertGreater(result['height_fraction'], 0.45)

    def test_thin_ui_component_does_not_set_camera_occupancy(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            scene = root / 'scene.usda'
            scene.touch()
            folder = root / 'screenshots'
            folder.mkdir()
            image = Image.new('RGB', (160, 120), (0, 0, 0))
            ImageDraw.Draw(image).rectangle((25, 30, 135, 34), fill=(255, 255, 255))
            image.save(folder / 'gltf-reference.png')
            self.assertIsNone(reference_shape(scene))

    def test_disconnected_scene_objects_all_contribute_to_framing(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            scene = root / 'scene.usda'
            scene.touch()
            folder = root / 'screenshots'
            folder.mkdir()
            image = Image.new('RGB', (100, 100), (0, 0, 0))
            draw = ImageDraw.Draw(image)
            draw.rectangle((10, 10, 29, 29), fill=(255, 255, 255))
            draw.rectangle((70, 70, 89, 89), fill=(255, 255, 255))
            image.save(folder / 'screenshot.png')
            result = reference_shape(scene)
            self.assertGreater(result['width_fraction'], 0.75)
            self.assertGreater(result['height_fraction'], 0.75)

    def test_animated_screenshot_precedes_technical_diagram(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            scene = root / 'scene.usda'
            scene.touch()
            folder = root / 'screenshot'
            folder.mkdir()
            for name, box in [('animation.png', (5, 5, 94, 44)),
                              ('screenshot.gif', (20, 20, 79, 79))]:
                image = Image.new('RGB', (100, 100), (0, 0, 0))
                ImageDraw.Draw(image).rectangle(box, fill=(255, 255, 255))
                image.save(folder / name)
            self.assertEqual(reference_shape(scene)['image'], 'screenshot.gif')


class CaptureTimeTest(unittest.TestCase):
    def test_reference_light_preserves_authored_lights_and_explicit_override(self):
        self.assertTrue(use_reference_camera_light({}, {'has_lights': False}))
        self.assertFalse(use_reference_camera_light({}, {'has_lights': True}))
        self.assertFalse(use_reference_camera_light({}, {}))
        self.assertFalse(use_reference_camera_light({'reference_camera_light': False},
                                                    {'has_lights': False}))
        self.assertTrue(use_reference_camera_light({'reference_camera_light': True},
                                                   {'has_lights': True}))

    def test_viewer_rejects_mislabeled_default_frame(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / ('a' * 32)
            folder.mkdir()
            (folder / 'capture.png').write_bytes(b'capture')
            (folder / 'manifest.json').write_text(json.dumps({
                'app': 'usdview', 'settings': {'time': None}}))
            report = folder / 'native-report.json'
            report.write_text(json.dumps({'time': 0.0}))
            with self.assertRaisesRegex(ValueError, 'evaluated time'):
                load_capture(Path(tmp), folder.name)
            report.write_text(json.dumps({'time': None}))
            self.assertIsNone(load_capture(Path(tmp), folder.name)['settings']['time'])


class CameraClippingTest(unittest.TestCase):
    def test_planar_bounds_have_margin_at_multiple_scales(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            scene = root / 'scene.usda'
            scene.touch()
            for scale in (1e-6, 1.0, 1e6):
                output = root / 'camera.usda'
                info = camera_layer(scene, output,
                                    [[-2*scale, -2*scale, -2*scale],
                                     [2*scale, 2*scale, -2*scale]],
                                    'Y', (0, 0, 1), None, 640, 480)
                match = re.search(r'clippingRange = \(([^,]+), ([^)]+)\)',
                                  output.read_text())
                self.assertIsNotNone(match)
                near, far = (float(value) for value in match.groups())
                self.assertGreater(near, 0)
                self.assertLess(near, info['distance'] * 0.999)
                self.assertGreater(far, info['distance'] * 1.001)


class ComplexityTest(unittest.TestCase):
    def test_vulkan_raster_comparison_exposure_defaults_to_zero(self):
        with tempfile.TemporaryDirectory() as tmp:
            scene = Path(tmp) / 'scene.usda'
            scene.touch()
            for value, expected in ((None, '0'), (-1.5, '-1.5')):
                spec = settings({'scene': str(scene), 'exposure_stops': value})
                command = native_args('lusdrender', 'vkraster', spec, Path(tmp) / 'image.png')
                self.assertEqual(command[command.index('-exposure') + 1], expected)
            with self.assertRaisesRegex(ValueError, 'exposure_stops'):
                settings({'scene': str(scene), 'exposure_stops': 9})

    def test_ambient_capture_option_is_validated_and_forwarded(self):
        with tempfile.TemporaryDirectory() as tmp:
            scene = Path(tmp) / 'scene.usda'
            scene.touch()
            spec = settings({'scene': str(scene), 'ambient': 0.0})
            command = native_args('lusdrender', 'vkraster', spec, Path(tmp) / 'image.png')
            self.assertEqual(command[command.index('-ambient') + 1], '0.0')
            with self.assertRaisesRegex(ValueError, 'ambient'):
                settings({'scene': str(scene), 'ambient': -0.1})

    def test_cpu_shadow_option_is_validated_and_forwarded(self):
        with tempfile.TemporaryDirectory() as tmp:
            scene = Path(tmp) / 'scene.usda'
            scene.touch()
            output = Path(tmp) / 'image.png'
            spec = settings({'scene': str(scene), 'no_shadows': True})
            self.assertIn('-noShadows', native_args('lusdrender', 'cpu', spec, output))
            default = settings({'scene': str(scene)})
            self.assertNotIn('-noShadows', native_args('lusdrender', 'cpu', default, output))
            with self.assertRaisesRegex(ValueError, 'no_shadows'):
                settings({'scene': str(scene), 'no_shadows': 'false'})

    def test_vulkan_raster_scalar_diagnostics_are_routed(self):
        with tempfile.TemporaryDirectory() as tmp:
            scene = Path(tmp) / 'scene.usda'
            scene.touch()
            for mode in ('roughness', 'metallic'):
                spec = settings({'scene': str(scene), 'mode': mode})
                command = native_args('lusdrender', 'vkraster', spec, Path(tmp) / 'image.png')
                self.assertEqual(command[command.index('-rtDebugAov') + 1], mode)
                with self.assertRaisesRegex(ValueError, 'capture mode'):
                    native_args('lusdrender', 'cpu', spec, Path(tmp) / 'image.png')

    def test_lusdrender_preset_is_forwarded_and_validated(self):
        with tempfile.TemporaryDirectory() as tmp:
            scene = Path(tmp) / 'scene.usda'
            scene.touch()
            spec = settings({'scene': str(scene), 'complexity': 'high'})
            command = native_args('lusdrender', 'cpu', spec, Path(tmp) / 'image.png')
            self.assertEqual(command[command.index('-purpose') + 1], 'default,proxy')
            position = command.index('-complexity')
            self.assertEqual(command[position + 1], 'high')
            with self.assertRaisesRegex(ValueError, 'complexity'):
                settings({'scene': str(scene), 'complexity': 'ultra'})

    def test_cpu_bsdf_path_depth_is_forwarded_and_validated(self):
        with tempfile.TemporaryDirectory() as tmp:
            scene = Path(tmp) / 'scene.usda'
            scene.touch()
            output = Path(tmp) / 'image.png'
            args = {'scene': str(scene), 'app': 'lusdrender', 'backend': 'cpu',
                    'path_trace_max_depth': 1}
            spec = settings(args)
            command = native_args('lusdrender', 'cpu', spec, output)
            self.assertEqual(command[command.index('--pt-max-depth') + 1], '1')
            with self.assertRaisesRegex(ValueError, 'path_trace_max_depth'):
                settings({**args, 'path_trace_max_depth': 0})
            with self.assertRaisesRegex(ValueError, 'requires lusdrender backend cpu'):
                settings({**args, 'backend': 'vkraster'})


@unittest.skipIf(Image is None, 'Pillow is required for image composition')
class BackgroundCompositionTest(unittest.TestCase):
    def test_storm_black_preview_keeps_zero_alpha_specular(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'capture.png'
            Image.new('RGBA', (1, 1), (123, 110, 90, 0)).save(path)
            raw = composite_usdrecord_background(path, (0, 0, 0))
            with Image.open(raw) as original, Image.open(path) as composed:
                self.assertEqual(original.getpixel((0, 0)), (123, 110, 90, 0))
                self.assertEqual(composed.getpixel((0, 0)), (123, 110, 90, 255))

    def test_shaded_diff_compares_visible_rgba_over_black(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            left, right = root / 'left.png', root / 'right.png'
            Image.new('RGBA', (1, 1), (200, 100, 50, 128)).save(left)
            Image.new('RGB', (1, 1), (100, 50, 25)).save(right)
            spec = dict(scene='scene.usda', camera=None, time=None, mode='shaded',
                        width=1, height=1)
            result = CaptureServer({}, root, 0).compare(
                dict(image=str(left), settings=spec), dict(image=str(right), settings=spec))
            self.assertEqual(result['background'], 'black')
            self.assertEqual(result['mean_absolute_error'], 0)

    def test_non_black_metrics_report_coverage_and_ignore_empty_border(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            left, right = root / 'left.png', root / 'right.png'
            for path, values in ((left, (100, 20, 0, 0)), (right, (100, 0, 0, 0))):
                image = Image.new('RGB', (4, 1))
                image.putdata([(value,) * 3 for value in values])
                image.save(path)
            spec = dict(scene='scene.usda', camera=None, time=None, mode='shaded',
                        width=4, height=1)
            result = CaptureServer({}, root, 0).compare(
                dict(image=str(left), settings=spec), dict(image=str(right), settings=spec))
            self.assertEqual(result['non_black']['pixels'], 2)
            self.assertEqual(result['non_black']['overlap'], 0.5)
            self.assertAlmostEqual(result['non_black']['mean_absolute_error'], 10 / 255)
            self.assertAlmostEqual(result['mean_absolute_error'], 5 / 255)

    def test_composes_premultiplied_srgb_in_linear_space(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'capture.png'
            image = Image.new('RGBA', (2, 1))
            image.putdata([(0, 0, 0, 0), (36, 36, 36, 28)])
            image.save(path)
            raw = composite_usdrecord_background(path, [0.07074] * 3)
            self.assertEqual(Image.open(raw).getpixel((1, 0)), (36, 36, 36, 28))
            composed = Image.open(path)
            self.assertEqual(composed.getpixel((0, 0)), (75, 75, 75, 255))
            self.assertEqual(composed.getpixel((1, 0)), (80, 80, 80, 255))


if __name__ == '__main__':
    unittest.main()
