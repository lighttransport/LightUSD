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
| lusdview | `gl`, `vk`, `vkr`, `hip` | Albedo, roughness and metallic where the renderer implements those views |
| lusdrender | `cpu`, `vk`, `vkraster`, `vkr`, `hip`, `d3d11` | Albedo on Vulkan raster and float albedo on descriptor-backed Vulkan RT |
| lusdquicklook | `cpu`, `gl`, `vk` | Albedo, roughness and metallic |
| ld3d12view | `d3d12`, `warp` | Albedo, roughness and metallic |

`list_backends` lists configured binaries and host capture options.
`capture` checks the native backend and adapter reported by the binary.
`inspect_material` reads material diagnostics from the resulting capture.
Quick Look OpenGL and D3D12 execute a bounded surface graph with arithmetic,
swizzles, UVs and up to four resident 2D textures. Unsupported operations,
routes, or resources produce a semantic material preview and a fallback reason.
Quick Look evaluates the first authored UV stream. D3D12 carries both streams.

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
