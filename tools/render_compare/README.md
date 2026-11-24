# Renderer comparison MCP

Run one stdio server for the renderer binaries on each machine. Register this
command with an MCP client. The server writes each PNG, native log and JSON
manifest into its own directory. Pillow is required for the `compare` tool.

```sh
python3 tools/render_compare/render_compare_mcp.py \
  --lusdview build_ninja/lusdview \
  --lusdrender build_ninja/lusdview_lightrt_c_build/lusdrender \
  --lusdquicklook build_ninja/lusdquicklook \
  --artifacts /tmp/lightusd-captures
```

Use `--ld3d12view` with the built executable on Windows. D3D12 captures use
offscreen render targets and work without a DXGI swapchain. Choose `warp`
explicitly to test the software adapter. On Linux the server uses
`scripts/xctest.sh` for the windowed OpenGL and HIP capture paths in `lusdview`.

| App | Capture backends | Material views |
| --- | --- | --- |
| lusdview | `gl`, `vk`, `vkr`, `hip`, `metal` | Albedo, roughness and metallic where the renderer implements those views |
| lusdrender | `cpu`, `vk`, `vkraster`, `vkr`, `hip`, `d3d11`, `metal` | Albedo on Metal and Vulkan raster, float albedo on descriptor-backed Vulkan RT |
| lusdquicklook | `cpu`, `gl`, `vk`, `metal` | Albedo, roughness and metallic |
| lmetalview | `metal` | Albedo |
| ld3d12view | `d3d12`, `warp` | Albedo, roughness and metallic |

`list_backends` lists configured binaries and host capture options.
`capture` checks the native backend and adapter reported by the binary.
`inspect_material` reads material diagnostics from the resulting capture.
Quick Look CPU and OpenGL, the Metal rasterizers, and D3D12 execute a bounded
surface graph with arithmetic, swizzles, UVs and up to four resident 2D textures.
The graph can drive base color, metalness, roughness, opacity, and emission
color. Unsupported graphs use the semantic material inputs and report a
fallback reason. Quick Look evaluates the first authored UV stream.
`lusdview`, `lusdrender`, `lmetalview`, and `ld3d12view` carry both streams.

For example, call `capture` with the following arguments twice, then pass the
returned IDs as `left` and `right` to `compare`:

```json
{
  "app": "lusdquicklook",
  "backend": "gl",
  "scene": "tests/usda/lusdview-materialx-swizzle.usda",
  "mode": "albedo",
  "require_graph": "/World/Material"
}
```

`require_graph` fails the capture unless the selected material has an
execution report from the native backend. The `lusdview` native JSON report
contains resolved graph data useful for inspection. Material AOV comparisons convert samples to linear RGB and retain the
source precision in the report. When both captures carry an alpha mask,
the error is calculated over the matching foreground. Shaded comparisons
use display RGB over the whole frame. Use matching authored cameras to
compare geometry coverage across apps. Quick Look captures the viewport without UI chrome. Build with both
`LIGHTUSD_BUILD_QUICKLOOK=ON` and `LIGHTUSD_BUILD_GUI_VIEWER=ON` to enable its
shared Vulkan raster backend on Linux and Windows.

For `lusdrender`, `vk` selects Vulkan compute intersections. The
`vkraster` capture uses the shared Vulkan raster pass, exposed as
`-vkRaster` when lusdview is built with Vulkan.

## macOS captures

Configure a macOS Ninja build with the four applications and their capture tests.
`LIGHTUSD_NO_WERROR=ON` allows the build to proceed on Apple Clang versions that
emit additional warnings in existing viewer code.

```sh
cmake -S . -B build_ninja -G Ninja \
  -DLIGHTUSD_BUILD_GUI_VIEWER=ON -DLIGHTUSD_BUILD_TOOLS=ON \
  -DLIGHTUSD_BUILD_QUICKLOOK=ON -DLIGHTUSD_BUILD_QUICKLOOK_WITH_TEXTOOLS=ON \
  -DLIGHTUSD_BUILD_LMETALVIEW=ON -DLIGHTUSD_BUILD_TESTS=ON \
  -DLIGHTUSD_NO_WERROR=ON
cmake --build build_ninja --target lusdview lusdrender lusdquicklook lmetalview
python3 tools/render_compare/render_compare_mcp.py \
  --lusdview build_ninja/lusdview \
  --lusdrender build_ninja/lusdview_lightrt_c_build/lusdrender \
  --lusdquicklook build_ninja/lusdquicklook \
  --lmetalview build_ninja/src/lmetalview_example/lmetalview.app/Contents/MacOS/lmetalview \
  --artifacts /tmp/lightusd-captures
```

Select `metal` for GPU captures and `cpu` for Quick Look CPU captures.
`lusdrender -metal` uses offscreen rasterization. Quick Look's `auto` selects
Metal on macOS and falls back to CPU when Metal is unavailable. OpenGL is a
deprecated compatibility selection on macOS.

## Visual review in a browser

```sh
python3 tools/render_compare/serve_viewer.py /tmp/lightusd-captures
```

Open the printed loopback address. Select a reference and candidate, then use
side-by-side or wipe to inspect the renders. **Compare** calculates the same
metrics as the MCP tool and adds a difference image with adjustable preview
gain. The diagnostic panel lists material prims, fallback details, renderer
logs, and native reports. Hover over a capture to inspect PNG sample values.
The viewer converts linear material AOVs to sRGB for display.

Pass several capture roots to review runs from multiple machines. Copy each
capture folder intact, including its manifest, images, float AOV, and logs
where present. When hosts use different absolute paths for the same asset,
verify the asset matches and enable filename matching. Camera, time, resolution,
and capture mode still have to match. Log-only captures appear in the selectors
for diagnosis. Comparison images live in a temporary directory for the server
session. Pillow is required to calculate comparisons.
