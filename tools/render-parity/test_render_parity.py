"""Offline checks for parity runner host selection."""
import argparse
import importlib.util
import pathlib
import unittest
from unittest import mock


spec = importlib.util.spec_from_file_location(
    "render_parity", pathlib.Path(__file__).with_name("render_parity.py"))
parity = importlib.util.module_from_spec(spec)
spec.loader.exec_module(parity)


def args(**kwargs):
    values = dict(spp=8, sss_events=256, bounces=4, size=64, extra="",
                  renderers="lusdview-opencl", dry_run=True)
    values.update(kwargs)
    return argparse.Namespace(**values)


class HostSelectionTest(unittest.TestCase):
    def setUp(self):
        self.node = {"name": "test", "build": "/tmp/build", "avoid_vulkan": True,
                     "lightrt": "/tmp/lightrt", "gpu": {
                         "hip": {"env": {"HSA_CU_MASK": "0:0-31"}},
                         "opencl": {"env": {"VK_DRIVER_FILES": "/some/driver"}},
                         "vk": None}}

    def test_hip_and_opencl_use_non_vulkan_host(self):
        for renderer in ("lusdview-hip", "lusdview-opencl"):
            with self.subTest(renderer=renderer):
                cmd, env = parity.render_cmd(self.node, renderer, "scene.usda",
                                             "assets", "result.exr", args())
                self.assertIn("xvfb-run -a", cmd)
                self.assertIn("--backend gl", cmd)
                self.assertIn("--frames 1", cmd)
                self.assertNotIn("--headless", cmd)
                self.assertEqual(env["VK_DRIVER_FILES"], "/dev/null")
                self.assertEqual(env["LIBGL_ALWAYS_SOFTWARE"], "1")

    def test_vulkan_render_is_rejected(self):
        with mock.patch.object(parity, "get_node", return_value=self.node):
            with self.assertRaisesRegex(SystemExit, "avoids Vulkan"):
                parity.cmd_run(args(renderers="lusdview-vk-sw"))

    def test_normal_node_retains_headless_path(self):
        self.node["avoid_vulkan"] = False
        cmd, env = parity.render_cmd(self.node, "lusdview-hip", "scene.usda",
                                     "assets", "result.exr", args())
        self.assertIn("--headless", cmd)
        self.assertIn("--frames 8000", cmd)
        self.assertNotIn("VK_DRIVER_FILES", env)


if __name__ == "__main__":
    unittest.main()
