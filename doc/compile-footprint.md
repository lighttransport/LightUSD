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
| Intermediate object text and data | 8,913,607 | 9,442,182 |
| Four linked WASM binaries | 4,130,046 | 4,614,002 |
| Six JS entry points plus WASM | 4,766,238 | 5,265,456 |
| JS and WASM individually gzipped | 1,799,817 | 1,878,035 |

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

### Core storage and composition indexes

The C11 offset index stores a 32-bit tag and a 32-bit row. Layer builders,
ordered sibling lookups, time-sample deduplication, PCP batch spines, instance
flattening and stack spec caches compare the original key on a tag match.
Owners must erase changing keys before mutation and rebuild after reordering
rows. Reallocating a prim vector preserves its row numbers. PCP pins resolved
spec lists in blocks so source references survive index growth and retirement.

Compared with `69b1687a9`, the same MinSizeRel targets measured the following
changes with `scripts/compile-footprint.py`.

| Metric | Before | After |
| --- | ---: | ---: |
| Native render C target object text and data, bytes | 13,054,586 | 13,045,821 |
| Native objects depending on `c/lightusd-core-c.h` | 262 | 125 |
| Native objects depending on `types/interpolation.hh` | 215 | 69 |
| WASM32 compact object text and data, bytes | 8,957,663 | 8,946,268 |
| Memory64 compact object text and data, bytes | 9,487,347 | 9,476,278 |

The split isolates edits to C algorithms and interpolation from most users of
the value layout and sample result types. The smaller headers `c/value-abi.h`
and `types/time-sample.hh` still have broad dependencies. These counts measure
header dependencies. Build duration also depends on PCH invalidation, compiler
flags, caching and available cores.

### Contiguous and segmented storage

The C11 row store owns the allocation directory and payload blocks. C++ callers
supply their existing allocation policy and construct, move and destroy live
`Value` objects. The C API also supports `malloc` and `free` via `lu_row_heap`.
A failed allocation reported by the allocator leaves the original rows intact.
The row store reports payload capacity plus the directory for memory estimates.

PrimSpec defaults and time samples use a contiguous allocation up to 1,024
values. Once full, that allocation becomes the first block. Further growth adds
48 KiB blocks with the current 48-byte Value layout. The pointer directory grows
geometrically. The last block can have up to 1,023 unused rows. Callers should
retain row numbers since small pools can still move during growth.

Native indexes use flat slots. WebAssembly indexes above 131,072 slots use
1 MiB blocks. These sizes are application choices. A [WebAssembly memory
page](https://developer.mozilla.org/en-US/docs/WebAssembly/Reference/JavaScript_interface/Memory/grow)
is 64 KiB. Blocks can occupy separate ranges of the same linear memory.
Rehashing allocates the next table before retiring the old one, so chunking
reduces individual allocation requests while both tables still contribute to
the peak.

Reproduce the synthetic WASM32 comparison with Emscripten and Node. Each run
uses a fresh linear memory. The benchmark builds 1,500,000 fixed-size rows or
index entries and checks the resulting scan or lookup. The tracked allocator
counts requested bytes, excluding allocator overhead. The `linear` field
measures the entire WebAssembly memory at the end of each phase.

```sh
mkdir -p web/build_ninja/rows
for block in 0 131072; do
  emcc -O2 -std=c11 -Isrc -DLU_INDEX_BLOCK="$block" \
    src/c/rows.c src/c/offset-index.c tests/core/bench_rows.c \
    -sALLOW_MEMORY_GROWTH=1 -sENVIRONMENT=node \
    -o "web/build_ninja/rows/rows-$block.js"
  node "web/build_ninja/rows/rows-$block.js" index
done
node web/build_ninja/rows/rows-131072.js flat
node web/build_ninja/rows/rows-131072.js chunk
```

| WASM32 experiment | Flat | Segmented |
| --- | ---: | ---: |
| Largest row allocation, bytes | 100,663,296 | 49,152 |
| Peak live row allocations, bytes | 150,994,944 | 72,015,872 |
| Largest index allocation, bytes | 16,777,216 | 1,048,576 |
| Peak live index allocations, bytes | 25,165,824 | 25,165,920 |

These numbers isolate allocation behavior with fixed-width records. The
payloads referenced by real values and the rest of the scene cost additional
memory. The initial value-pool change added 272 bytes to compact WASM32 compared with the
C++ vector-backed index and value pool in the preceding experiment.

Across nine CPU-pinned WASM32 runs with alternating order and fresh Node
processes, median row creation took 178.00 ms flat and 98.20 ms segmented.
Scanning those rows took 7.33 ms and 7.93 ms respectively. Median index
creation took 141.01 ms and 138.94 ms, and lookup took 194.01 ms and
184.27 ms. Treat these as workload-specific measurements. Index timing in
particular varies with host load and key distribution.

### Segmented prim and PCP source storage

`Layer::prims()` now returns a read-only `PrimStorage` range. Callers can use
range-for, indexing, `size()` and `capacity()`. Code relying on a contiguous
`std::vector<PrimSpec>` or pointer arithmetic across prims must switch to row
indices. A small layer grows geometrically up to 256 rows. Each subsequent
block holds another 256 prims. Sorting works on a permutation of row indices
and moves prims in cycles. PCP allocates its source vectors in stable groups of
128 from the first insertion, preserving references through retirement of the
lookup index. A parallel walk reserves its committed row count. A serial walk
grows on demand so excluded sites never reserve prim rows.

The [Caldera regression](testing-cpp.md#composed-caldera-storage-benchmark)
composes five public map tiles into 81,058 prims with 400,500 properties. Serial
and automatic native composition and Node WASM32 and Memory64 produced
byte-identical flattened USDA (305,541,876 bytes). The figures below measure
the estimated live stage after composition, before serialization. The Node
runs use a separate benchmark executable linked to the compact core archives.

| Target | Stage bytes | WASM linear memory bytes |
| --- | ---: | ---: |
| Native serial | 150,712,698 | — |
| WASM32 | 110,522,667 | 274,071,552 |
| Memory64 | 149,868,218 | 329,383,936 |

Five alternating runs per mode on Linux with Clang MinSizeRel gave these
medians. The baseline includes the same parallel variant lookup fix, with
vector-backed prims and deque-backed PCP sources. The benchmark excludes
output writing from the timed runs.

| Mode | Storage | Stage bytes | Peak RSS (KiB) | Load and compose (ms) |
| --- | --- | ---: | ---: | ---: |
| Serial | Baseline | 162,290,042 | 275,600 | 3,159 |
| Serial | Segmented | 150,712,698 | 275,016 | 3,141 |
| Automatic | Baseline | 151,189,441 | 282,956 | 1,080 |
| Automatic | Segmented | 150,812,753 | 281,800 | 923 |

The serial stage saves about 7.1%. Peak RSS changed by less than 1% in
either mode. These timings depend on host load and parallelism. For a
smaller serialized test, tile C alone produced 162,533,652 bytes of
flattened USDA with identical baseline serial and updated parallel output.

### PCP opinion storage

Within each layer stack, a positive lookup now points to a stable row in
the C11 row store. Its first spec supplies the exact path for collision
checks. Lists of up to 32 specs fit in a single block. Longer lists have
dedicated storage. The lookup index can be destroyed before opinion fill.

When composition releases build sources, the first source tracks whether
one or multiple output prims use the list. This eliminates the pointer
sort and merge buffers. Ordinary unique lists become batch-local rows
with 32-bit stack and mapping IDs. Workers discard their rows after each
batch. Shared lists, variants, inherited clips, preview and deferred fills
keep the source representation they need. The mutable namespace walk still
uses source vectors.

Against `83732d6c0`, five alternating Linux Clang MinSizeRel runs per
configuration gave these medians, excluding output writing. The first
runs overlapped other validation work. Small time differences may reflect
host load.

| Scene and mode | Before ms | After ms | Before peak KiB | After peak KiB |
| --- | ---: | ---: | ---: | ---: |
| Caldera serial | 3,279 | 3,088 | 274,156 | 271,992 |
| Caldera automatic | 1,014 | 924 | 282,184 | 278,700 |
| Moana Bay Cedar serial | 2,398 | 2,463 | 397,304 | 395,040 |
| Moana Bay Cedar automatic | 1,640 | 1,702 | 351,552 | 355,912 |

The retained stage estimates were unchanged. Both scenes produced identical
flattened files across the baseline, native serial and automatic modes,
WASM32 and Memory64. Bay Cedar has 31,255 prims and 624,028 properties.
Its serial stage estimates were 152,898,860 bytes native, 122,307,567 bytes
on WASM32 and 152,036,030 bytes on Memory64. Node reported 332,857,344
and 429,719,552 bytes of linear memory respectively.

| Target | PCP object bytes before | PCP object bytes after | All compact WASM bytes after | Including JS |
| --- | ---: | ---: | ---: | ---: |
| Native | 1,202,432 | 1,189,394 | — | — |
| WASM32 | 769,222 | 761,130 | 4,150,449 | 4,786,641 |
| Memory64 | 806,537 | 797,911 | 4,636,986 | 5,288,440 |

Object bytes sum text and data for the PCP target before linking. The
compact distributions saved 1,396 and 1,369 bytes respectively after linking.

### Crate text tables and list encoding

The serial writer and each worker use the same pair of C11 offset indexes.
The first maps token text to a token row, checking the full text on tag
collisions. The second maps a local token row to a string row. String
events borrow the token bytes until ordered commit. Local rows acquire
their phase base when emitted, so worker IDs remain independent of commit
order. The prepared plan keeps its existing event format.

One list encoder now handles references, payloads, inheritance, specializes,
tokens and strings. The encoder and worker ID remapper share the Crate run
order. The compact MinSizeRel link also merges similar functions and folds
duplicate code with Binaryen. Function reordering was tested separately.
It reduced raw size but increased gzip size, so it is omitted.

| Measurement in bytes | Before writer changes | After writer changes | With compact link passes |
| --- | ---: | ---: | ---: |
| Native writer objects | 385,233 | 374,167 | — |
| WASM32 writer objects | 317,810 | 310,571 | 310,571 |
| Memory64 writer objects | 332,292 | 324,729 | 324,729 |
| WASM32 including JS | 4,786,641 | 4,784,888 | 4,780,782 |
| Memory64 including JS | 5,288,440 | 5,286,059 | 5,281,291 |
| WASM32 including JS, gzip | 1,809,468 | 1,809,045 | 1,806,403 |
| Memory64 including JS, gzip | 1,886,751 | 1,886,433 | 1,883,255 |

The baseline includes the PCP changes above. Object totals cover
`crate-writer*.cc` only. Distribution totals cover all compact modules for
one ABI. Rewriting the flattened public scenes produced byte-identical USDC
files before and after these changes.

## Linked function sizes and shared sorting

For a local profiling build, add `-DCMAKE_EXE_LINKER_FLAGS=--emit-symbol-map`
to the compact Emscripten configuration. Keep the matching JS symbol map
beside the linked binary and out of the distribution. With WABT installed,
run this command with `out` set to the output directory.

```sh
python3 scripts/compile-footprint.py "$out" \
  --wasm-functions "$out/lightusd_tydra.wasm" > "$out/functions.json"
```

Rows are sorted by encoded body length. Unmapped functions have a null name.
Inlining and function merging affect attribution. Body totals exclude data,
section headers and other module overhead.

| Bytes | Before shared sorting | After |
| --- | ---: | ---: |
| Native object text and data | 13,021,717 | 12,993,459 |
| WASM32 Tydra function bodies | 3,148,659 | 3,132,602 |
| Memory64 Tydra function bodies | 3,495,711 | 3,478,256 |
| WASM32 compact distribution | 4,780,782 | 4,764,692 |
| Memory64 compact distribution | 5,281,291 | 5,263,804 |

Clip keys, PCP expression variables, skin influences, diagnostics and web
primvars share one C11 sort. C++ callbacks compare and swap typed elements.
Rotating runs keeps the merge stable without heap scratch space. Worst-case
swap count is O(n log² n), so benchmark large or expensive rows before
extending this to other sorts.
