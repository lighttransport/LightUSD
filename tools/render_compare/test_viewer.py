#!/usr/bin/env python3
"""Unit tests for the comparison viewer's capture dedupe and pairing rules."""

from __future__ import annotations

import copy
import os
import pathlib
import sys
import tempfile
from types import SimpleNamespace
import unittest

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import serve_viewer  # noqa: E402


def capture(**overrides) -> dict:
    record = {
        "app": "lusdrender",
        "requested_backend": "cpu",
        "backend": "cpu",
        "profile": None,
        "operating_system": "Linux",
        "machine": "workstation",
        "adapter": None,
        "settings": {
            "scene": "/assets/test_assets/furnace/base.usda",
            "mode": "shaded",
            "time": None,
            "frame_label": "default/rest",
            "camera": "/World/Camera",
            "width": 640,
            "height": 480,
            "material_shading": "lightrt-bsdf",
            "display_transform": "srgb",
            "reference_camera_light": False,
            "reference_camera_light_add": False,
            "distant_solid_angle": False,
            "ambient": 0,
            "exposure_stops": None,
            "raster_transparency": "sorted",
            "complexity": None,
            "background": None,
            "samples": 32,
            "path_trace_max_depth": 4,
            "smooth": True,
            "reference_foreground": None,
        },
    }
    record.update(overrides)
    return record


class CaptureIdentityTests(unittest.TestCase):
    def identity(self, record):
        return serve_viewer.capture_identity(record)

    def test_same_capture_has_stable_identity(self):
        first = capture()
        second = copy.deepcopy(first)
        self.assertEqual(self.identity(first), self.identity(second))

    def test_mode_participates(self):
        first = capture()
        second = copy.deepcopy(first)
        second["settings"]["mode"] = "albedo"
        self.assertNotEqual(self.identity(first), self.identity(second))

    def test_samples_participate(self):
        first = capture()
        second = copy.deepcopy(first)
        second["settings"]["samples"] = 8
        self.assertNotEqual(self.identity(first), self.identity(second))

    def test_shadow_setting_participates(self):
        first = capture()
        second = copy.deepcopy(first)
        second["settings"]["no_shadows"] = True
        self.assertNotEqual(self.identity(first), self.identity(second))
        second["settings"]["no_shadows"] = False
        self.assertEqual(self.identity(first), self.identity(second))

    def test_subsurface_modes_and_seeds_participate(self):
        surface = capture()
        surface["settings"]["cpu_subsurface"] = "surface"
        walk = copy.deepcopy(surface)
        walk["settings"].update(cpu_subsurface="random-walk", subsurface_seed=1)
        other_seed = copy.deepcopy(walk)
        other_seed["settings"]["subsurface_seed"] = 7
        self.assertNotEqual(self.identity(surface), self.identity(walk))
        self.assertNotEqual(self.identity(walk), self.identity(other_seed))

    def test_integrator_and_lens_participate(self):
        preview = capture()
        offline = copy.deepcopy(preview)
        offline["settings"].update(integrator="path", lens="pinhole")
        lens = copy.deepcopy(offline)
        lens["settings"]["lens"] = "f/4"
        self.assertNotEqual(self.identity(preview), self.identity(offline))
        self.assertNotEqual(self.identity(offline), self.identity(lens))

    def test_backend_participates(self):
        first = capture()
        second = capture(requested_backend="vkraster", backend="vkraster")
        self.assertNotEqual(self.identity(first), self.identity(second))

    def test_material_look_participates(self):
        anisotropic = capture(look="Anisotropic")
        isotropic = capture(look="Isotropic control")
        self.assertNotEqual(self.identity(anisotropic), self.identity(isotropic))

    def test_raster_transmission_dedupes_legacy_native_only(self):
        legacy = capture(requested_backend="vkraster", backend="vkraster")
        explicit = copy.deepcopy(legacy)
        explicit["settings"]["raster_transmission"] = "native"
        self.assertEqual(self.identity(legacy), self.identity(explicit))
        explicit["settings"]["raster_transmission"] = "storm-opacity"
        self.assertNotEqual(self.identity(legacy), self.identity(explicit))

    def test_profile_participates(self):
        first = capture(app="usdrecord", requested_backend="gl", profile="dev")
        second = capture(app="usdrecord", requested_backend="gl", profile="v26.11")
        self.assertNotEqual(self.identity(first), self.identity(second))

    def test_unrelated_settings_are_ignored(self):
        first = capture()
        second = copy.deepcopy(first)
        second["settings"]["review_camera"] = "/tmp/review-camera.usda"
        self.assertEqual(self.identity(first), self.identity(second))

    def test_unset_and_false_booleans_match(self):
        first = capture()
        second = copy.deepcopy(first)
        second["settings"]["reference_camera_light"] = None
        self.assertEqual(self.identity(first), self.identity(second))

    def test_adapter_participates(self):
        first = capture()
        second = copy.deepcopy(first)
        second["adapter"] = "RADV GFX1201"
        self.assertNotEqual(self.identity(first), self.identity(second))


class ViewerHostTests(unittest.TestCase):
    def test_wildcard_binding_accepts_only_local_interface_and_loopback(self):
        handler = object.__new__(serve_viewer.handler_for([], None, host="0.0.0.0"))
        handler.server = SimpleNamespace(server_port=8787)
        handler.connection = SimpleNamespace(getsockname=lambda: ("100.64.1.2", 8787))
        for host in ("100.64.1.2:8787", "127.0.0.1:8787", "localhost:8787"):
            handler.headers = {"Host": host}
            self.assertTrue(handler.valid_host(), host)
        for host in ("attacker.example:8787", "100.64.1.3:8787", "100.64.1.2:80"):
            handler.headers = {"Host": host}
            self.assertFalse(handler.valid_host(), host)


class CompatibleTests(unittest.TestCase):
    def test_same_scene_returns_without_changes(self):
        left, right = capture(), capture()
        before = copy.deepcopy(right)
        serve_viewer.compatible(left, right, match_filename=True)
        self.assertEqual(right, before)

    def test_match_filename_false_allows_other_scene(self):
        left = capture()
        right = capture()
        right["settings"]["scene"] = "/other/root/other.usda"
        serve_viewer.compatible(left, right, match_filename=False)
        self.assertEqual(right["settings"]["scene"], "/other/root/other.usda")

    def test_different_basenames_rejected(self):
        left = capture()
        right = capture()
        right["settings"]["scene"] = "/other/root/other.usda"
        with self.assertRaisesRegex(ValueError, "Scene filenames differ"):
            serve_viewer.compatible(left, right, match_filename=True)

    def test_same_basename_relaxes_only_the_scene_path(self):
        left = capture()
        right = capture()
        right["settings"]["scene"] = "/mnt/other/assets/test_assets/furnace/base.usda"
        right["settings"]["width"] = 320
        serve_viewer.compatible(left, right, match_filename=True)
        self.assertEqual(right["settings"]["scene"], left["settings"]["scene"])
        self.assertEqual(right["settings"]["width"], 320)

    def test_scene_name_normalizes_separators(self):
        self.assertEqual(serve_viewer.scene_name(r"C:\assets\a\base.usda"),
                         "base.usda")
        self.assertEqual(serve_viewer.scene_name("/assets/a/base.usda"), "base.usda")


class LocalFileTests(unittest.TestCase):
    def test_regular_file_is_returned(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "capture.png"
            path.write_bytes(b"png")
            self.assertEqual(serve_viewer.local_file(pathlib.Path(tmp), "capture.png"),
                             path)

    def test_symlink_is_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            target = pathlib.Path(tmp) / "real.png"
            target.write_bytes(b"png")
            link = pathlib.Path(tmp) / "capture.png"
            os.symlink(target, link)
            self.assertIsNone(serve_viewer.local_file(pathlib.Path(tmp), "capture.png"))

    def test_missing_file_is_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertIsNone(serve_viewer.local_file(pathlib.Path(tmp), "nope.png"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
