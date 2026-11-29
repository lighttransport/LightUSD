# Build OpenUSD for renderer comparisons

Build `usdview` and `usdrecord` from separate upstream release and development
checkouts. Each install has its own Python bindings, plug-ins, and launcher
scripts. These are the default roots used by the comparison server.

| Profile | Upstream revision | Linux checkout | Windows checkout |
| --- | --- | --- | --- |
| `v26.11` | Tag `v26.11.1` | `/mnt/data/work/OpenUSD/v26.11` | `D:\work\OpenUSD\v26.11` |
| `dev` | Branch `dev` | `/mnt/data/work/OpenUSD/dev` | `D:\work\OpenUSD\dev` |

The build commands below install each revision under its own `install`
directory. Run the clone commands for new checkouts and skip those lines
for existing checkouts. Record the resolved commit with `git rev-parse HEAD`
when the exact comparison revision matters.

## Linux

Install Git, CMake, Ninja, a C++ compiler, and CPython 3.11 with its development
headers and virtual environment support. USD imaging also needs OpenGL and X11
development libraries. Install Xvfb and `xauth` for private display sessions.
Qt's XCB platform plug-in needs the system XCB runtime libraries, including
`libxcb-cursor0` on Debian and Ubuntu. See the upstream prerequisites for the
branch you are building. [OpenUSD build guide](https://github.com/PixarAnimationStudios/OpenUSD/blob/v26.11.1/BUILDING.md)

```bash
root=/mnt/data/work/OpenUSD
mkdir -p "$root"
git clone --depth 1 --branch v26.11.1 \
  https://github.com/PixarAnimationStudios/OpenUSD.git "$root/v26.11"
git clone --depth 1 --branch dev \
  https://github.com/PixarAnimationStudios/OpenUSD.git "$root/dev"

python3.11 -m venv "$root/venv"
"$root/venv/bin/python" -m pip install PySide6 PyOpenGL
export PATH="$root/venv/bin:$PATH"

for revision in v26.11 dev; do
  checkout="$root/$revision"
  git -C "$checkout" rev-parse HEAD
  if ! "$root/venv/bin/python" "$checkout/build_scripts/build_usd.py" \
    "$checkout/install" --build "$checkout/build" --src "$checkout/deps-src" \
    --generator Ninja --jobs "${OPENUSD_JOBS:-8}" --build-monolithic \
    --usd-imaging --usdview --materialx --embree --no-vulkan \
    --no-tests --no-examples --no-tutorials --no-docs --no-openvdb --no-ptex; then
    break
  fi
  git -C "$checkout" rev-parse HEAD > "$checkout/install/openusd-build-revision.txt"
done
```

The upstream build script downloads the C++ dependencies selected by each
checkout. It enables the MaterialX libraries required by Storm. The checked
revisions use MaterialX 1.39.5. Use `--no-embree` in place of `--embree` for
a Storm-only build. The default OpenUSD delegate in these builds is Storm
over OpenGL. Embree is a separate Hydra plug-in selected explicitly.
The optional revision stamp records the source commit at install time. The
comparison viewer shows it separately from the checkout's current HEAD and
the installed Python runtime version.

To make the comparison server offer `usdrecord` Vulkan, build with a Vulkan SDK
and enable the upstream HgiVulkan plug-in. Set `VULKAN_SDK` to the installed
SDK, then replace `--no-vulkan` with `--vulkan` in the build command. A capture
request with `backend: "vulkan"` sets `HGI_ENABLE_VULKAN=1` for the Storm
render. Vulkan appears in `list_backends` only when HgiVulkan is installed.
OpenUSD's standard `usdrecord` has no HIP Hgi backend; use LightUSD's HIP
renderers for HIP comparisons.

If you already have compatible SDKs, a direct CMake build can reuse them.
Set `CMAKE_PREFIX_PATH` for oneTBB and OpenSubdiv, `MaterialX_DIR` for the
MaterialX CMake config, and `Embree_DIR` for the optional Embree CMake config.
Use the Python executable from the virtual environment. The equivalent
OpenUSD options are `PXR_BUILD_IMAGING=ON`, `PXR_BUILD_USD_IMAGING=ON`,
`PXR_BUILD_USDVIEW=ON`, `PXR_ENABLE_GL_SUPPORT=ON`,
`PXR_ENABLE_VULKAN_SUPPORT=OFF`, and `PXR_ENABLE_MATERIALX_SUPPORT=ON`.
For Embree, add `PXR_BUILD_EMBREE_PLUGIN=ON`.

## Windows

Install Git, CMake, Ninja, the Visual Studio C++ desktop workload with the
Windows SDK, and x64 CPython 3.11 with the Python launcher. Start an x64
Visual Studio Developer PowerShell for the build.

```powershell
$root = 'D:\work\OpenUSD'
New-Item -ItemType Directory -Force $root | Out-Null
git clone --depth 1 --branch v26.11.1 https://github.com/PixarAnimationStudios/OpenUSD.git "$root\v26.11"
git clone --depth 1 --branch dev https://github.com/PixarAnimationStudios/OpenUSD.git "$root\dev"

py -3.11 -m venv "$root\venv"
$python = "$root\venv\Scripts\python.exe"
& $python -m pip install PySide6 PyOpenGL
$pythonBase = & $python -c 'import sys; print(sys.base_prefix)'
$env:Path = "$root\venv\Scripts;$pythonBase;$env:Path"

foreach ($revision in 'v26.11', 'dev') {
    $checkout = "$root\$revision"
    git -C $checkout rev-parse HEAD
    & $python "$checkout\build_scripts\build_usd.py" "$checkout\install" `
        --build "$checkout\build" --src "$checkout\deps-src" `
        --generator Ninja --jobs 8 --build-monolithic `
        --usd-imaging --usdview --materialx --no-embree --no-vulkan `
        --no-tests --no-examples --no-tutorials --no-docs --no-openvdb --no-ptex
    if ($LASTEXITCODE -ne 0) { throw "OpenUSD build failed for $revision" }
}
```

The verified Windows configuration uses Storm with the installed OpenGL
driver. Use `--embree` in place of `--no-embree` to build that optional plug-in.

## Configure the comparison server

From the LightUSD checkout, run the MCP server with the local OpenUSD roots.
Omit `--openusd-release` and `--openusd-dev` if you use the default roots in
the table. Either flag also accepts an install prefix directly.

```bash
python3 tools/render_compare/render_compare_mcp.py \
  --openusd-release /mnt/data/work/OpenUSD/v26.11 \
  --openusd-dev /mnt/data/work/OpenUSD/dev \
  --artifacts build_ninja/openusd-captures
```

On Windows, use the build's virtual environment to launch the server so it can
find the matching Python interpreter for the default profiles.

```powershell
& 'D:\work\OpenUSD\venv\Scripts\python.exe' tools/render_compare/render_compare_mcp.py --artifacts build_ninja/openusd-captures
```

For a Windows SSH worker, copy `tools/render_compare/openusd_capture.py` to
the Windows host and use a profile file. The example uses a configured
`winusd` SSH alias with noninteractive authentication. Run the copy command
from the LightUSD checkout.

```bash
scp tools/render_compare/openusd_capture.py winusd:D:/work/OpenUSD/openusd_capture.py
```

Save the following as `profiles.json` to add a Windows release profile to
the auto-detected local profiles. For the Windows development build, copy
the entry under the name `windows-dev` and set its root to
`D:/work/OpenUSD/dev`.

```json
{
  "windows-release": {
    "root": "D:/work/OpenUSD/v26.11",
    "python": "D:/work/OpenUSD/venv/Scripts/python.exe",
    "ssh": {
      "host": "winusd",
      "platform": "windows",
      "worker": "D:/work/OpenUSD/openusd_capture.py",
      "python": "D:/work/OpenUSD/venv/Scripts/python.exe",
      "interactive": true
    }
  }
}
```

Pass `--openusd-config profiles.json` to the server. A profile can also
override `usdview`, `usdrecord`, and `env`. For remote workers whose OpenUSD
install cannot be inspected on the local machine, set
`"gpu_backends": ["gl", "vulkan"]`; the worker still verifies the Vulkan
plug-in before rendering. The server configures the selected
installation's Python and plug-in paths for each render. The `python` field
must point to an interpreter compatible with that installation.

For `ssh.interactive`, the SSH account must also be signed into the Windows
desktop and have write access to the worker directory. The worker creates and
removes a temporary scheduled task to use that session's OpenGL context. A
`usdview` window can briefly appear on the desktop. Set `scene_path` on a
capture request when the asset has a different path on the worker. Keep the
same `scene` value in both captures so the comparison server can match them.

## Verify the setup

From the LightUSD checkout, send a small request to the MCP server. This
renders an existing fixture with the local release installation and records
the backend chosen by `usdrecord`.

```bash
printf '%s\n' \
  '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_backends"}}' \
  '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"capture","arguments":{"app":"usdrecord","profile":"v26.11","scene":"tests/usda/lusdview-materialx-swizzle.usda","width":480}}}' |
  python3 tools/render_compare/render_compare_mcp.py \
    --artifacts build_ninja/openusd-captures
```

Check that the first result lists both tools and the second returns a manifest
with `actual_backend` set to `storm`. Open `capture.png` alongside the manifest.
Change `app` to `usdview` or `profile` to `dev` to verify those combinations.
Use `"backend":"gl"` to pin Storm to OpenGL. On a Vulkan-enabled build,
`"backend":"vulkan"` selects Storm's HgiVulkan path and the report records
`gpu_backend: "vulkan"`.
For an Embree-enabled build, add `"backend":"embree"` and check that the
manifest reports `embree`. `usdview` still opens a graphics context to
present the viewport.

On Linux, `usdrecord` GL captures use a surfaceless EGL OpenGL context by
default. With access to a render node, Mesa can select a hardware GPU without
opening a desktop window. Check the adapter and graphics context in each
capture manifest; the Storm delegate alone does not establish GPU use. Set
`LIGHTUSD_OPENUSD_GL_CONTEXT=x11` in the profile environment to use the private
Xvfb/Qt path if EGL is unavailable. Xvfb typically reports llvmpipe. `usdview`
still uses a private Xvfb display by default. To render with the signed-in
machine's OpenGL device, add
`"env":{"XCTEST_REAL_DISPLAY":"1"}` to that profile in the OpenUSD config.
`usdrecord` uses an offscreen context. HdEmbree does not evaluate surface
materials or textures; its Hydra implementation shades `displayColor` primvars
when enabled and otherwise uses flat defaults. The comparison report and
Materials diagnostics call out this limitation.

To verify the headless GL path and require a hardware renderer, run:

```sh
python3 tools/render_compare/check_openusd_egl.py /path/to/OpenUSD --require-hardware
```

The process needs access to the GPU render node; omit `--require-hardware` to
allow a software EGL implementation.

For matching pixel comparisons, use the same authored camera, time, and output
resolution in each tool. `usdrecord` derives the height from the camera.
Use the height returned in its manifest when capturing the same scene with
`usdview` or LightUSD. For shaded comparisons against Storm, set
`"display_transform": "srgb"` in the CPU `lusdrender` capture request to match
Storm's sRGB conversion. The saved native report includes the actual Hydra
delegate and available OpenGL diagnostics. Refresh `openusd_capture.py` and
`headless_egl.py` together on each Linux SSH worker after updating the local
checkout to enable the current capture behavior.

Install Pillow in the Python environment that runs the comparison server or
browser viewer to enable image diffs. Start the browser with the repository
launcher and open its printed loopback address. It defaults to port `8787` and
`build_ninja/render-compare-usd-assets-linux`; pass capture directories to
browse other runs. [Capture options and viewer guide](../tools/render_compare/README.md)

```bash
scripts/run-render-compare-viewer.sh build_ninja/openusd-captures
```

## Troubleshooting

- **OpenGL 4.5 requirement on Windows SSH.** Use `ssh.interactive: true` with
  a signed-in desktop session that has the OpenGL driver. Linux captures under
  Xvfb can report Mesa llvmpipe while still using the Storm delegate.
- **MaterialX shader compilation errors.** Check the MaterialX version selected
  by the checkout's `build_usd.py` and the `MaterialX_DIR` in the CMake cache.
  The older 1.39.3 headers do not provide the shader API used by these
  OpenUSD revisions.
- **Ambiguous TBB types in imaging builds.** Check that the include directories
  from `MaterialX_DIR` and `Embree_DIR` contain only the relevant SDK headers.
  A combined dependency prefix can put an older TBB include tree ahead of
  oneTBB.
- **Python import or plug-in load errors.** Confirm that the configured
  interpreter matches the build's Python ABI. Use the import or missing-library
  error in `renderer.log` to identify the dependency. With a reused SDK, set
  `LD_LIBRARY_PATH` or Windows `PATH` in the affected profile's `env` if its
  dependent shared libraries are outside the installation.
