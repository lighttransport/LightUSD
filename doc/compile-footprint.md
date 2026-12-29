# Compile time and distribution size

## Building a component

With Ninja, build `lightusd_pcp`, `lightusd_usda`, `lightusd_crate`,
`lightusd_values`, `lightusd_render_mesh` or `lightusd_render_data` to check
one subsystem. These private object targets feed the existing `lightusd_core`
and `tydra` archives. Link consumers to the archives. The object targets
inherit compile flags and definitions from their archive, including
`LIGHTUSD_ENABLE_THREAD`. Each archive shares a precompiled header across
its C++ components. Set both `LIGHTUSD_USE_PCH` and `LIGHTUSD_TYDRA_USE_PCH`
to OFF to check include independence.

Keep PCP implementation types out of the core precompiled header.
Cache operations live in separate files for stage assembly, invalidation,
parallel walking and prewarming. Threadless builds omit the latter two
and the deferred USDA worker pool. The array parser owns the numeric
conversion used by both serial and deferred paths. The Crate writer shares
one private state definition across field construction, value encoding,
layout and streaming. Only the stream implementation includes xxHash.

Tydra callers can include `tydra/render-converter-config.hh` to configure
conversion without the scene model. The mesh implementation shares budget
and diagnostic state with the converter. Preview manifests use the core
JSON parser and compare integer file timestamps exactly.

## Reproducing the measurements

Use dedicated build directories. The benchmark cleans the requested targets
and its incremental mode touches the specified input. Run one benchmark
at a time with identical compiler versions, flags, thread settings and
parallelism. Save reports outside the source tree or under ignored builds.

```sh
d=build_ninja/footprint
CC=clang CXX=clang++ cmake -S src -B "$d" -G Ninja \
  -DCMAKE_BUILD_TYPE=MinSizeRel -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DLIGHTUSD_BUILD_TESTS=ON -DLIGHTUSD_WITH_TYDRA=ON -DLIGHTUSD_ENABLE_THREAD=ON
python3 scripts/bench-compile.py --build-dir "$d" --target lightusd_render_c \
  --jobs 16 --repeat 3 --output "$d/clean.json"
python3 scripts/bench-compile.py --build-dir "$d" --target lightusd_render_c \
  --changed src/pcp/cache-internal.hh --output "$d/pcp-edit.json"
python3 scripts/compile-footprint.py "$d" lightusd_render_c > "$d/objects.json"

d=web/build_ninja/footprint
emcmake cmake -S web -B "$d" -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DLIGHTUSD_WASM_PRODUCT=core \
  -DLIGHTUSD_WASM_OUTPUT_DIRECTORY="$PWD/$d/artifacts" \
  -DLIGHTUSD_WASM_LINK_MAP=ON -DLIGHTUSD_USE_PCH=OFF
cmake --build "$d" --target lightusd_core_distribution -j16
python3 scripts/compile-footprint.py "$d" lightusd_core_distribution \
  --size-tool "$EMSDK/upstream/bin/llvm-size" --artifacts "$d/artifacts" > "$d/objects.json"
```

Use a fresh output directory per ABI and optimization profile. For a
MinSizeRel release, try `-DLIGHTUSD_WASM_LTO=ON` or set
`LIGHTUSD_WASM_LTO=ON` when running `web/npm/build-wasm.sh`. This trades
link time and memory for smaller downloads. Omit the Ninja target from
the report command for LTO builds because their inputs contain LLVM bitcode.
The artifact report sums individually gzipped JS and WASM files. Link maps
describe the linker output before subsequent Binaryen optimization.

## Initial comparison

Reference revision `b8b31ac8d`, Linux MinSizeRel with Clang 21.1.8 for native code. Object bytes are summed
text and initialized data before dead stripping. Header counts come from
Ninja dependency records for the selected target. These counts depend on
the compiler and PCH configuration.

| Measure | Reference | Refactor |
| --- | ---: | ---: |
| Native objects depending on PCP cache internals | 140 | 12 |
| Native objects depending on converter internals | 32 | 22 |
| Native objects depending on render extraction | 37 | 19 |
| Native object text and data, bytes | 13,143,762 | 13,054,586 |
| WASM32 object text and data, bytes | 13,698,156 | 10,824,877 |
| WASM32 sources compiled more than once | 33 | 7 |
| WASM32 complete distribution, gzip bytes | 3,624,705 | 3,634,139 |
| WASM32 complete distribution with candidate LTO, gzip bytes | 3,624,705 | 3,496,541 |
| Default render startup, gzip bytes | 2,561,874 | 1,461,361 |

The startup comparison counts JS and WASM for the old compatibility pair
versus the new direct renderer. The compatibility factory still loads both
heaps. See [runtime selection](../web/npm/README.md#threejs-free-core).
A single Clang clean build took 93.12 seconds against a 94.68 second
reference median. This small difference needs additional trials. No
clean-build speed threshold is established by that run.

One successful clean WASM32 build per revision took 162.94 and 138.95
seconds respectively at 16 jobs. User plus system CPU time fell from
1,775.11 to 1,528.09 seconds. These are individual samples, and the
candidate emitted linker maps. The reference toolchain failed on a repeat
run. Repeat on an idle machine before using these values as release gates.

For a runtime smoke check, alternate the two builds on the same CPU with
`bench_pcp_compose compose 1000 10` and
`bench_tydra_render --prims 1000 --threads 1 --iters 3 --json --core-only`.
Across five pairs the Tydra output hashes matched. Median render times
were 296 and 259 ms, but the candidate ranged from 250 to 532 ms. This
variance prevents a reliable conclusion about small runtime changes.
Median composition peak RSS was 11,008 and 10,888 KiB respectively.

## Compact browser distribution

Use the compact build when total download or installed size across all six
browser entry points matters more than the first download for a single
feature. The standard build remains the default for applications that load
only the parser or only the validator.

```sh
d=web/build_ninja/compact32
emcmake cmake -S web -B "$d" -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel \
  -DLIGHTUSD_WASM_PRODUCT=core -DLIGHTUSD_WASM_COMPACT=ON \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build "$d" --target lightusd_core_distribution -j16
```

The files go into `$d/compact` unless you set
`LIGHTUSD_WASM_OUTPUT_DIRECTORY`. For memory64, use another build directory
and add `-DLIGHTUSD_WASM64=ON`. Keep each ABI together. The MinSizeRel build
checks that the sum of all generated JS and WASM files for that ABI stays
below 6,000,000 bytes, including EXR when enabled. The separately built MCP
product and the Three.js application are outside this distribution.

| MinSizeRel, no LTO | WASM32 | Memory64 |
| --- | ---: | ---: |
| Intermediate object text and data | 8,957,663 | 9,487,347 |
| Four linked WASM binaries | 4,150,859 | 4,636,913 |
| Six JS entry points plus WASM | 4,787,051 | 5,288,367 |
| JS and WASM individually gzipped | 1,808,504 | 1,886,021 |

The core and validator JS entry points import the Tydra factory. Each call
gets a fresh heap and its own C11 handle table. The entry points select
different JS APIs over the same linked binary. Geometry, ray tracing and
EXR remain separate. Deploy all files together and serve the shared binary
with caching enabled. Custom URL resolvers must route requests for the
actual `lightusd_tydra[_64].wasm` file. The standalone core and validator
WASM filenames do not exist in this profile. Existing npm packaging and
custom compressed core binaries use the standard profile.

The biggest linked size saving comes from sharing parser, composition and
conversion code. The C11 slot table, summary stream and allocation changes
reduced the affected WASM32 binding objects from 38,515 to 36,004 bytes in
this comparison. The compact build also omits archive members absent from
the browser link maps. Recheck those exclusions when adding a web API.
