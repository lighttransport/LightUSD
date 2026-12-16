# LightUSD

[Website and browser demos](https://lighttransport.github.io/LightUSD/)

LightUSD is a full-featured, dependency-free, lightweight USD library written
in C++17. It reads and writes USDA, USDC, and USDZ, and includes MaterialX and USD Physics support.
(Previously known as TinyUSDZ)

The core library (`src/`) is what native, Python, and WASM (`lightusd.js`)
consumers build against.

LightUSD is designed for applications that need USD to be compact, portable,
and fast: high-performance 3D interchange and DCC tools, render and asset
pipelines, generative AI, and Physical AI systems that connect scene
understanding with simulation and robotics. The same core runs across desktop,
mobile, WebAssembly, and sandboxed environments, with explicit resource limits
for untrusted assets. MCP interface provided.

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor-%E2%9D%A4-pink?logo=github)](https://github.com/sponsors/lighttransport)
[![PyPI version](https://img.shields.io/pypi/v/lightusd.svg)](https://pypi.org/project/lightusd/)
[![npm version](https://img.shields.io/npm/v/lightusd.svg)](https://www.npmjs.com/package/lightusd)

## Release history

* v1.1.0 (RC)
  * Added two USD Physics web demos.
    * [SimReady](https://lighttransport.github.io/LightUSD/demos/simready-physics.html) lets you browse NVIDIA SimReady assets, pose articulated models, and run a gravity drop.
    * [MuJoCo Menagerie](https://lighttransport.github.io/LightUSD/demos/physics-menagerie.html) lets you run MJCF models in the browser, interact with robots and soft bodies, and convert between MJCF and USD.
  * The UsdPhysics verification suite publishes Lean models, reference replays, and the RC audit results. [UsdPhysics conformance](https://github.com/lighttransport/usdphysics-conformance)
  * The MaterialX verification suite publishes a Lean model of MaterialX 1.39 and OpenPBR, three-way differential tests against LightUSD's C11 MaterialX core and the reference MaterialX library, and the first Lean- and Rocq-certified cells of the OpenPBR albedo table. [MaterialX conformance](https://github.com/lighttransport/materialx-conformance), https://materialx-conformance.lighttransport.workers.dev/

* v1.0.0 (26.11)
  * First stable release.
  * Add Lean formalization of the USD (AOUSD Core) spec: https://usdspec-conformance.lighttransport.workers.dev/

## Packages

Python:

```sh
python -m pip install lightusd
```

```python
import lightusd

stage = lightusd.load("scene.usdz")
for prim in lightusd.traverse(stage):
    print(prim.type_name, prim.name)
```

See [python/README.md](python/README.md) for Python usage. WebAssembly and
JavaScript packages live under [web/](web/).

## Build

LightUSD requires a C++17 compiler and normally uses CMake:

```sh
cmake -S . -B build_ninja -G Ninja \
  -DLIGHTUSD_BUILD_TESTS=ON -DLIGHTUSD_BUILD_EXAMPLES=ON
cmake --build build_ninja
ctest --test-dir build_ninja --output-on-failure
```

See [doc/build-and-examples.md](doc/build-and-examples.md) for integration,
build options, and examples.

## Documentation

- [Documentation index](doc/README.md)
- [API and schema status](doc/api-status.md)
- [MaterialX](doc/materialx.md)
- [USD Physics](doc/usd-physics.md)
- [Composition](doc/composition.md)
- [Python bindings](doc/python_binding.md)
- [AOUSD conformance](aousd/verif.md) — LightUSD verification against the AOUSD Core Specification v1.1.0 (v1.0.1 plan + v1.1 delta audit)
- [Testing](doc/testing-cpp.md)
- [Release and CI](doc/ci.md)

## Security

Use `USDLoadOptions::max_memory_limit_in_mb` for unknown inputs. For hostile or
internet-sourced assets, also isolate loading in a sandboxed process or WASI
environment.

## License

LightUSD is primarily licensed under Apache 2.0. Some helper code uses MIT or
similarly permissive licenses. See [LICENSE.3rdparty](LICENSE.3rdparty) for
third-party notices.
