# Renderer benchmarks: lusdrender & lusdview

Two companion benchmark collections for the rendering stack:

- **Part 1 — Moana Island per-element** (`lusdrender` vs. `usdrecord`/hdEmbree):
  the island-scale, tens-of-millions-of-instances scenes that need streaming and
  view-dependent LOD.
- **Part 2 — Middle-scale public scenes** (`lusdview`): single rooms / properties
  that load and render interactively with the default flags.

The large-scene budgeting/LOD design and the Activision Caldera methodology live
in [`large-scene.md`](large-scene.md) and
[`tools/lusdrender/README.md`](../tools/lusdrender/README.md).

---

# Part 1 — Moana Island per-element benchmark — lusdrender vs. usdrecord (hdEmbree)

A head-to-head of lusdview's `lusdrender` (LightRT BVH + the `next` lazy USDC
loader) against Pixar's `usdrecord` driving the CPU **hdEmbree** Hydra delegate,
on the **independent per-element geometry** files of the Disney Moana Island
scene (`/mnt/disk1/data/island`). This is the first pass — individual elements
only, not the full assembled `island.usda` (a deliberate follow-up).

Methodology mirrors the Activision Caldera benchmark in
[`tools/lusdrender/README.md`](../tools/lusdrender/README.md) and
[`large-scene.md`](large-scene.md).

## Methodology

* **Host:** AMD Ryzen Threadripper 1950X (16C/32T), 62.6 GB RAM. lusdrender auto
  memory cap ≈ 23.2 GiB (`min(32, 0.5·MemAvailable)`).
* **Resolution / framing:** `320×180`, `-autoframe` (matches Caldera).
* **Inputs:** each element's standalone `usd/elements/<name>/element.usda`
  (three-file `element → instance → geometry` pattern → `model.usd` + XGen
  `prepend payload` archives).
* **lusdrender:**
  `lusdrender <element.usda> out.png -rtPreview -stats -w 320 -height 180 -autoframe`.
  Load / triangle-stream / BVH-build / render seconds come from `-stats`; peak RSS
  and wall from `/usr/bin/time -v`.
* **usdrecord:**
  `usdrecord --renderer Embree --disableGpu --imageWidth 320 <element.usda> out.png`
  with `PYTHONPATH=$dist/lib/python LD_LIBRARY_PATH=$dist/lib
  PXR_PLUGINPATH_NAME=$dist/plugin/usd`. usdrecord prints no stage breakdown, so
  only total wall + peak RSS are recorded.
* **Harness:** [`tools/lusdrender/bench_island.py`](../tools/lusdrender/bench_island.py)
  (reproducible; writes `results.json` + `results.md`).

## Results

| element | size | tris | lightusd load s | lightusd bvh s | lightusd render s | lightusd total s | lightusd RSS | usdrecord s | usdrecord RSS | speedup |
|---|---|---|---|---|---|---|---|---|---|---|
| isNaupakaA | 426.7 KB | 4.27 M | 0.01 | 0.01 | 0.01 | 0.04 | 14.7 MB | 0.74 | 174.8 MB | 18.5× |
| isGardeniaA | 2.4 MB | 0.16 M | 0.17 | 0.00 | 0.00 | 0.19 | 87.8 MB | 1.14 | 257.5 MB | 6.0× |
| isPalmDead | 3.6 MB | 0.31 M | 0.00 | 0.05 | 0.01 | 0.20 | 120.8 MB | 0.69 | 201.5 MB | 3.4× |
| isHibiscus | 5.5 MB | 1.02 M | 0.27 | 0.04 | 0.00 | 0.47 | 154.5 MB | 1.94 | 421.3 MB | 4.1× |
| isDunesA | 24.9 MB | 0.21 M | 0.24 | 0.04 | 0.00 | 0.36 | 123.6 MB | 2.56 | 704.5 MB | 7.1× |
| isIronwoodA1‡ | 102.4 MB | 0.49 M | 0.01 | 0.08 | 0.03 | 0.92 | 834.7 MB | 0.62 | 231.9 MB | 0.7× |
| isCoral | 415.2 MB | 87.49 M | 3.40 | 1.54 | 0.01 | 6.43 | 3.1 GB | 4.15 | 3.3 GB | 0.6× |
| isBeach | 713.3 MB | 4086.73 M | 0.07 | 12.74 | 0.01 | 18.59 | 7.1 GB | 73.45 | 15.2 GB | 4.0× |

*(Table refreshed 2026-06 on the current optimized build. Notable since the prior
refresh: the curve-build optimizations (slim curve storage, Morton-LBVH curve
build, parallel curve sub-BLAS, dropping the redundant per-segment TriInfo) cut
isIronwoodA1 2.39→0.92 s / 1.1 GB→835 MB; and an **O(1) `Stage::GetPrimAtPath`**
fix (it was re-deriving the prim index with an O(N) linear scan per per-mesh
material/texture lookup) cut isCoral's stream 2.47→0.62 s and total 8.2→6.4 s, and
helps every multi-mesh scene (Island full 73→66 s). The first-pass numbers are
preserved in git history.)*

`tris` = instance-expanded *triangle* count lusdrender traces (only the *unique*
prototype geometry is stored — isBeach's 4.09 B visible expand from 63 K unique
across 86 prototypes placed by 22.1 M instances; it excludes curve strands).
`speedup` = usdrecord wall ÷ lusdrender wall. ‡ = isIronwoodA1's heavy XGen is
*curves* (`xgBonsai_curves.usd`, 34 BasisCurves prims, ~3 M hair segments) ray-
traced as hair — its 0.89 s / 836 MB is the curve build, and it renders the
foliage usdrecord does (the bare-trunk-only usdrecord row is 0.58 s). The curve
path was optimized end to end: per-segment storage slimmed to endpoints + a
per-BLAS material (1.08 GB → 842 MB); the build switched from serial binned-SAH to
parallel Morton-LBVH; large prototypes split into sub-BLAS whose collapses build
concurrently; and the redundant per-segment `TriInfo` intermediate (~360 MB,
profiling showed it — not the read/transform — was the serial bottleneck) was
dropped, deriving endpoints straight from the points. Net **2.32 → 0.89 s
(−62 %)**, now 0.7× usdrecord. The residual is the parallel LightRT build/collapse.

> **PointInstancer expansion (fixed).** An earlier revision of this benchmark
> showed isBeach at 0.06 M tris because the `-rtPreview` path skipped
> UsdGeomPointInstancer geometry (the XGen ground cover, stones, shells, …).
> `lusdrender.cc` now expands every PointInstancer into the two-level BLAS/TLAS
> path: each prototype is a deduped BLAS, each visible instance a TLAS placement
> (scale·orient·translate composed with the instancer's world). This expanded
> isNaupakaA 0.02 → 4.27 M, isCoral 17.4 → 87.5 M, and isBeach 0.06 M → 4.09 B
> visible tris. Verified visually against `ref/hyperionRenders/` (isNaupakaA's
> instanced foliage clumps match the Hyperion reference).

> **Curve ray tracing (added).** The `-rtPreview` path now ray-traces
> UsdGeomBasisCurves / NurbsCurves as LightRT hair strands (round by default,
> flat/ribbon when `normals` are authored), built into the DirectScene shared by
> the flat and TLAS render paths. **Curve-prototype instancing** is supported too:
> a PointInstancer whose prototype contains curves stores them once as a **curve
> BLAS** (round hair) instanced through the same TLAS as meshes — geometry is
> deduped, not baked per instance. isIronwoodA1 now renders its bonsai foliage;
> verified visually (`isPalmRig` upright fronds, isIronwoodA1 canopy) and with a
> synthetic curve-prototype-instancer smoke test.

> **Parallel TLAS build (added).** The two-level instanced path built its TLAS
> through three serial per-instance loops (the `add_instance` fill in
> `lusdrender.cc`, plus LightRT's `tlas_fill_instances` matrix-inversion and
> `tlas_rebuild` bounds passes). All three are now multithreaded — a pre-sized
> parallel scatter with a validity prefix-scan on the lusdrender side, and
> `tri_parallel_for` chunks (gated ≥4096 instances) on the LightRT side — byte
> for byte identical output. isBeach's 22.1 M-instance bvh build dropped
> 19.3 s → 12.6 s; the remaining cost is LightRT's already-threaded SAH BVH build
> over the instances (architectural, shared with the isCoral gap).

> **Prototype double-count (fixed).** A native-instance *prototype holder* prim
> (e.g. `/isIronwoodA1/isIronwoodA2`) has its `instanceable` flag cleared during
> composition, so it was both traversed as base geometry *and* drawn through its
> instance proxy — double-counting its triangles (and rendering two overlapping
> copies). A `CollectPrototypePaths` pre-pass now gathers holder paths and
> `CollectSceneSplit` skips their subtrees. This corrected isIronwoodA1
> (0.97 → 0.49 M tris, one tree) and isHibiscus (1.28 → 1.02 M).

## Full scene — `island.usda`

The assembled scene (all 20 elements, scenegraph instancing + XGen PointInstancers
+ BasisCurves, lit by the `islandsun.exr` DomeLight) renders directly from
`usd/island.usda` through the `shotCam` at 320×180:

| metric | value |
|---|---|
| visible triangles | **5.69 B** |
| unique stored | 56.6 M |
| instances | 22.8 M (46 PointInstancers) + 52 curve instances |
| BLAS | 263 |
| wall | **1 m 33 s** |
| peak RSS | **25.9 GB** (needs `-maxMem` raised above the default `min(32, 0.5·avail)` cap, which aborts cleanly) |

This is the payoff of the PointInstancer + curve work: the whole island composes
and ray-traces directly from raw USD — 5.69 B effective triangles dedup to 56.6 M
unique. The per-triangle footprint work (follow-up 4: 4 B `TriStore` + per-BLAS
`TriMat` table + compact 3×4-float instance placements) cut peak RSS from the
initial **44 GB → 25.9 GB (−41 %)** and wall from 2 m 18 s → 1 m 33 s
(byte-identical geometry). A `usdrecord` full-scene comparison is impractical on a single host
(production references use Hyperion/RenderMan render farms); the per-element table
above characterizes the two renderers.

## Large-scene refresh — Caldera / Island / ALab (2026-06, post-optimization)

A cross-scene snapshot on the **current build**, after the compose + BVH-build +
indexed-geometry optimization work: `next` PropNameTable freeze (lock-free reads),
`M_TOP_PAD` arena tuning (kills the per-prim `mprotect` storm), bounded-parallel +
intra-threaded BLAS build, and the indexed base-group geometry stream
(`lrt_tri_scene_build_indexed`: 1× unique verts + indices instead of a 3×-expanded
soup). Same methodology as above — `320×180`, `-rtPreview -autoframe`, geom-only
(no camera/lights), `/usr/bin/time -v` for peak RSS. Auto memory cap ≈ 24.6 GiB.

| scene | input | load s | stream s | bvh s | **total** | **peak RSS** | triangles |
|---|---|---|---|---|---|---|---|
| **ALab** `alab_set01` | techvar overlay set | 1.60 | 0.63 | 0.69 | **3.2 s** | **1.59 GiB** | 19.6 M / 10.8 M unique |
| **isCoral** | `element.usda` | 3.40 | 0.62 | 1.50 | **6.4 s** | **3.1 GiB** | 17.4 M |
| **Caldera** | `caldera.flattened.usdc` | 2.99 | 6.17 | 5.37 | **16.1 s** | **12.5 GiB** | 38.8 M |
| **Island (full)** | `island.usda` | 13.3 | 24.4 | 18.1 | **65.7 s** | **22.5 GiB** | 5.68 B inst / 53.8 M unique |

The optimizations generalize across the whole large-scene ladder, not just isCoral:

* **ALab** build **6.5 → 3.2 s (−51 %)**, peak **2.6 → 1.59 GiB (−39 %)** vs the
  prior recorded geom-only set run.
* **isCoral** **14.1 → 6.4 s** and **6.3 → 3.1 GiB** — bvh 4.0 → 1.5 s
  (bounded-parallel + intra-threaded), compose lost the `find()` rwlock contention
  (PropNameTable freeze) + the arena `mprotect` storm (`M_TOP_PAD`), and the stream
  dropped 2.5 → 0.6 s from the O(1) `GetPrimAtPath` fix.
* **Island (full)** nearly saturates the ~24 GiB graceful-abort cap (22.5 GiB) and
  completes rather than OOM-killing; its stream fell 31 → 24 s from the same
  `GetPrimAtPath` fix (many small instanced meshes). Geom-only `-autoframe` here vs
  the lit `shotCam` row above, so the two aren't directly comparable.

**ALab reproduction** needs the techvar overlay (2.3.0 ships placeholder meshes;
the real geometry is the separate `techvar_assets` package):

```sh
cd /mnt/disk1/data/alab/usd
cp -al ALab-2.3.0/ALab _merged_ALab            # hardlink farm (~0 extra space)
cp -alf techvar_assets/fragment/. _merged_ALab/fragment/
lusdrender _merged_ALab/entity/alab_set01/alab_set01.usda out.png \
    -rtPreview -stats -w 320 -height 180 -autoframe
```

### NamespaceMapping pooling — compose allocation lever (commit `48aef48d`, 2026-06-21)

Profiling the isCoral compose showed `basic_string` operations at **~12 % self**
(the largest aggregate, ahead of the geometry stream) — path-string churn, not
`Value` copies (only 0.43 %). A big slice is the per-source `NamespaceMapping`:
a non-identity mapping's two path prefixes are *shared* by every `Src` in the
subtree below an arc (children inherit the parent's mapping unchanged in the
source child-build), yet the build re-copied them per prim — ~280 K redundant
long-string copies on isCoral's 140 K reference/payload-backed prims. The fix
pools the mappings in the compose `Impl` and stores a 4-byte index on each source
(`Src.map` 64 B → `map_idx` 4 B; `Src` shrinks 136 → 128 B), so the bulk
child-build copies an int. New mappings are appended only in the serial arc
expansion; the parallel opinion fill only *reads* the pool (deque → stable
addresses, lock-free). **Byte-identical** (suzanne / isCoral / isIronwoodA1 /
isBeach / isPandanusA + full `island.usda` all unchanged; `next` 23/23; smoke).

Measured before → after on the same build (`-rtPreview -w 320 -height 180`;
`sources` = the serial `[next_build]` source-resolution phase via
`LIGHTUSD_TIMING`; wall + peak RSS from `/usr/bin/time`):

| scene | input | `sources` ms | wall s | peak RSS | md5 |
|---|---|---|---|---|---|
| **isCoral** | `element.usda` | 1739 → **1480** (−260) | 6.52 → **6.0** (−8 %) | ~3.07 GB (flat) | `d00a4931041f` |
| **ALab** | `_merged_ALab/entry.usda` | 1555 → **1360** (−195) | 4.14 → **3.77** (−9 %) | 1.95 → **1.80 GB** (−150 MB) | `3e526a58217e` |
| **Caldera** | `caldera.usda` | 572 → 571 (~0) | ~5.07 (~0) | ~3.49 GB (~0) | `563be5ec4d1d` |

The win scales with the number of prims under **non-identity** arc mappings:
solid on the two reference/payload-heavy scenes (isCoral 140 K prims; ALab ~3.3 K
prims / ~1.3 K payloads, which also sheds 150 MB resident from the smaller `Src`
and de-duplicated mappings), and a clean **no-op on Caldera** — it composes to
comparatively few prims, so most mappings are identity (`map_idx 0`, no pool
entry, nothing to dedup). No regression anywhere: with identity mappings the
pooled path is a strict 4-byte index copy. (This is the *tractable* allocation
lever; a parallel attempt at compose **path-interning** — int-keying the spec
cache — proved net-neutral because interning re-allocates the path it removes,
on this allocation-bound compose.)

## Analysis

**Light/medium elements (isNaupakaA → isDunesA, isHibiscus): clean lusdrender
wins.** 3–18× faster wall and ~2–12× lower peak RSS than hdEmbree. The
`next` loader's startup is sub-second and LightRT's preview BVH builds in tens of
milliseconds, where usdrecord pays a fixed Hydra/USD-stage + delegate spin-up
cost (~0.7 s floor even on the tiniest element) and carries a larger resident
footprint.

**isBeach — instancing pays off (2.9×).** 22.1 M instances → 4.09 B effective
triangles, but only 63 K unique are stored, so the two-level TLAS renders the
full XGen ground cover in **25 s / 7.5 GB** vs usdrecord's **73 s / 15.2 GB**.
The footprint here is the *instance bookkeeping*, not geometry: compacting
`InstanceRT` to a 3×4 float (48 B vs a 128 B `matrix4d`) and freeing the
collection-side instance lists before the TLAS build cut isBeach from 11.7 →
7.5 GB and 32 → 25 s (byte-identical). The wall is dominated by the TLAS build
over 22 M instances.

**isCoral — the geometry-bound case (0.6×, memory won).** The one element where
both renderers load the *same* heavy geometry without an instancing shortcut
(87.5 M triangles, six `isCoral_geo.usd` variants). Focus of a dedicated pass
(lineage: PropNameTable freeze, `M_TOP_PAD`, bounded-parallel + intra-threaded
BLAS build, the indexed geometry stream, and the O(1) `Stage::GetPrimAtPath`
fix — all described above): compose `find()` rwlock contention, the per-prim
arena `mprotect` storm, bvh 4.0 → 1.5 s, and — the biggest single step — an
**O(1) `Stage::GetPrimAtPath`**: it was re-deriving the prim index with an O(N)
linear scan over all 140 K prims on *every* per-mesh material/texture lookup,
~8% of the profile but far more in wall time (stream 2.47 → 0.62 s). Result:
**14.1 → 6.4 s and 6.3 → 3.1 GB peak — RSS *beats* usdrecord (3.1 vs 3.3 GB)**,
wall ~1.6× (6.4 vs 4.2 s). The residual is now **compose-dominated, not the
builder**: load ≈3.4 s (crate-read ~1.3 + string-keyed Pcp source resolution
1.75 serial) vs the BVH build's 1.5 s. The remaining levers are compose
path-interning (vs Pixar's interned `SdfPath`) and an Embree-class SIMD BVH
builder. **Memory won on both axes; build time ~1.6× and now a compose + builder
question, not pure builder.**

## Reproduce

```sh
python3 tools/lusdrender/bench_island.py \
    --island /mnt/disk1/data/island \
    --dist   /mnt/nvme02/work/lightusd-repo/OpenUSD/dist \
    --bin    build_ninja/tools/lusdrender/lusdrender \
    --out    /tmp/island_bench
# force a graceful-abort row by capping memory on the heavy element:
python3 tools/lusdrender/bench_island.py --elements isCoral \
    --lightusd-extra='-maxMem 2' --skip-usdrecord
```

## Follow-ups

1. ~~**PointInstancer expansion** in the `-rtPreview` path.~~ **Done.**
2. ~~**Curve ray tracing** (BasisCurves/NurbsCurves) + curve-prototype
   instancing.~~ **Done** — see the curve note above.
3. ~~**Curve instancing dedup.**~~ **Done** — instanced curve prototypes are now a
   deduped **curve BLAS** (round hair) instanced through the same TLAS as meshes
   (`lrt_roundcurve_scene_build` returns an `lrt_tri_scene*` the TLAS accepts;
   `Blas` carries an `is_curve` tag + per-segment `curve_info`, resolved in
   `ResolveTLASHit`). Geometry is stored once, not baked per instance. (Instanced
   curves are treated as round; per-instance flat/ribbon curves are not separated.)
4. **isCoral footprint — profiled (bandwidth-bound) + material-table refactor
   done.** Thread-scaling (1→8→32 threads) showed **all three phases plateau at
   ~4.5–4.7 s by 8 threads on a 16C/32T host → memory-bandwidth bound, not CPU
   bound**, so footprint is the lever. **Done** — the instanced (TLAS) BLAS no
   longer store a 124 B `TriInfo` per triangle. Per-mesh material moved to a
   per-BLAS **`TriMat`** table (one entry per mesh-job); positions are read from
   the BLAS **vertex soup** (`Blas::vertices`, which LightRT aliases so it's
   already resident) and the normal recomputed at hit time, so the per-triangle
   record (**`TriStore`**) is just a **4 B `mat_id`** (down from 124 B). Combined
   to a full `TriInfo` in `ResolveTLASHit` via `CombineTriMat`. Per-material
   resolution is also cached. Result on isCoral: tracked buffers **4.92 →
   1.29 GiB**, peak RSS **6.5 → 4.85 GB**, and faster (14.9 → 12.8 s, confirming
   bandwidth-bound). **Byte-identical** renders (md5-verified on flat + TLAS +
   curve-instancing scenes). The flat/legacy path keeps full `TriInfo` (those
   scenes are small). Remaining gap to Embree's 3.2 GB / mature BVH is
   architectural.
5. ~~**Native-instance curve placement.**~~ **Done** — curves under a scenegraph
   (`instanceable`) prototype are now placed per native instance via the deduped
   curve BLAS (`ReserveCurveProto` shared by the PointInstancer and native-instance
   paths). isIronwoodA1's instanced copy now gets foliage too (verified visually).
   (isIronwoodA1's 2× trunk is a separate, pre-existing quirk specific to its nested
   payload+instanceable structure, not a general double-count.)
6. ~~**Full-scene `island.usda`** benchmark.~~ **Done** — see the Full scene
   section above.

---

# Part 2 — Middle-scale USD scene benchmarks (lusdview)

Companion to [`large-scene.md`](large-scene.md) (Moana Island / Activision
Caldera, tens-of-millions-of-instances scenes that need streaming + view-
dependent LOD just to fit) — Part 1 of this file covers the island-scale
head-to-head. This section collects **middle-scale** public USD datasets — single
rooms / single properties, hundreds of thousands of instances at most — that load
and render **interactively without** the large-scene budgeting flags. They are
useful regression / shading / framing references that sit between the small
`models/` fixtures and the island-scale scenes.

## Host

* **CPU:** AMD Ryzen 9 3950X (16C/32T)
* **RAM:** 62 GiB
* **GPU:** NVIDIA GeForce RTX 5060 Ti, 16 GiB VRAM
* **Build:** `build/lusdview` (release), `--frames N` headless captures.
  Headless forces the **Vulkan** backend; GL numbers are captured windowed
  under `xvfb-run`. Wall / peak-RSS from `/usr/bin/time -v`; `present` (GPU +
  readback, ms) from `LUSDVIEW_TIME_FRAME=1` (last settled frame — use
  `--frames ≥ 4` so the projected-radius focal length settles, see
  [`large-scene.md`](large-scene.md) §2.6.5).

## Datasets

| Scene | Source | License | On-disk | Up-axis |
|-------|--------|---------|---------|---------|
| **Kitchen_set** | Pixar USD sample (`graphics.pixar.com/usd/downloads`) | Pixar USD Kitchen Asset EULA — **non-commercial testing only**, no redistribution | 287 KB root `.usd` + 5.3 MB `assets/` | **Z** |
| **Intel 4004 Moore Lane** (`v1.2.0`) | ASWF Digital Production Example Library ([dpel.aswf.io/4004-moore-lane](https://dpel.aswf.io/4004-moore-lane/)) | **ASWF Digital Assets License v1.1**, © Intel Corp. 2023 ([terms](https://dpel.aswf.io/4004-moore-lane/moore-lane-license/)) | 5.3 GB USD + 6.8 GB textures (~13 GB total) | Y |

Both are **local-only test assets** here (`/mnt/disk1/data/usd/...`), not bundled
with LightUSD. Note the two licenses differ materially:

* **Kitchen_set** — Pixar's EULA permits only non-commercial testing and
  **forbids redistribution**.
* **Moore Lane** — the **ASWF Digital Assets License v1.1** (DPEL) explicitly
  permits use for *"education, training, research, software and hardware
  development, performance benchmarking (including publication of benchmark
  results), or software and hardware product demonstrations,"* and allows
  redistribution **with the copyright notice retained**. Per the license, the
  asset is referred to here by its official name and the following notice applies
  to the derived images in this document:

  > 4004 Moore Lane USD scene © 2023 Intel Corp., used under the ASWF Digital
  > Assets License v1.1. https://dpel.aswf.io/4004-moore-lane/

So the benchmarking and the Moore Lane images below are within its terms; the
Kitchen_set capture is reproduced for non-commercial testing only.

---

## Kitchen_set (Pixar) — small interior, fully real-time

The classic Pixar kitchen: **1806 meshes, ~0.54 M triangles** (1.07 M after the
`--core` converter's triangulation), no point instancers. It is **Z-up** and an
*enclosed interior* — the auto-framer fits the whole bounding box, so a headless
capture shows the room shell from outside (the props are inside the walls); it is
best explored interactively by orbiting in. The `--core` lazy path frames it more
cleanly than the eager path (robust auto-frame, correct Z-up).

```sh
K=/mnt/disk1/data/usd/Kitchen_set/Kitchen_set.usd
# Vulkan rasterizer (headless):
./build/lusdview --headless --backend vk        $K --frames 4 --screenshot kitchen_vk.png
# Vulkan ray query:
./build/lusdview --headless --backend vk --rt   $K --frames 6 --screenshot kitchen_rt.png
# OpenGL (windowed; best shading) under Xvfb:
xvfb-run -a -s "-screen 0 1280x1024x24" \
  ./build/lusdview --backend gl                 $K --frames 4 --screenshot kitchen_gl.png
# Cleaner framing via the lazy loader:
./build/lusdview --headless --core --backend vk $K --frames 4 --screenshot kitchen_core.png
```

> _Screenshot omitted: Pixar's Kitchen_set EULA permits non-commercial
> testing only and forbids redistribution, so no rendered capture is
> bundled here. Reproduce locally with the command above._

| Path | Meshes / tris | Wall (load+render) | Peak RSS | `present` |
|------|---------------|--------------------|----------|-----------|
| OpenGL (windowed) | 1806 / 0.54 M | 3.5 s | 0.45 GiB | < 2 ms |
| Vulkan raster | 1806 / 0.54 M | 3.0 s | 0.70 GiB | < 2 ms |
| Vulkan ray query | 1806 / 0.54 M | 4.2 s | 0.69 GiB | ~0.1 ms |
| `--core` VK raster | 1 / 1.07 M | 3.0 s | 0.72 GiB | < 2 ms |

Comfortably real-time on every backend; the wall time is dominated by parse +
device/pipeline init, not drawing. A good shading / Z-up / interior-framing
regression fixture. (The `Kitchen_set_instanced.usd` variant loads identically on
the eager path, which flattens USD native instancing; `--core` is needed to
preserve instancing.)

---

## Intel 4004 Moore Lane — single property, foliage-heavy exterior

A whole house + landscaped lot. The shipped entry point
`USD/MooreLane_ASWF_0623.usda` **sublayers** the point-instanced foliage
(`Instances/usd_pointInstances_0621.usd`, 223 MB) over the assembly, composing
via `--core` to **35 draws / 297,518 instances / 22.8 M unique tris** — but
**4.33 B *effective* tris** once instancing is expanded. This is the regime where
the per-frame [`--raster-lod`](large-scene.md#265-per-frame-view-dependent-raster-lod---raster-lod-lusdview)
pays off: a single exterior view can put **a billion** effective triangles in the
frustum.

The scene ships ~20 authored cameras (`MASTER_cameraExtended` plus
`cam_diningRoom_*`, `cam_livingRoomFireplace`, `cam_exteriorDrive`, …); frame them
with `--camera`. Interiors render near-black in the flat-shaded `--core` preview
(no scene lighting) — the **exterior** cameras are the useful headless shots.

```sh
M=/mnt/disk1/data/usd/Intel_mooreLane_v1_2_0/Intel_mooreLane/USD/MooreLane_ASWF_0623.usda
# Foliage-heavy exterior hero (40 GiB host cgroup, framing an authored camera):
systemd-run --user --scope -p MemoryMax=40G -p MemorySwapMax=2G \
  ./build/lusdview --headless --core --backend vk --camera cam_exteriorDrive \
    --max-tris 80000000 --frames 4 --screenshot moore_ext.png $M
# Same view, view-dependent LOD (collapse < 24 px to box proxies, drop < 1.5 px):
systemd-run --user --scope -p MemoryMax=40G -p MemorySwapMax=2G \
  ./build/lusdview --headless --core --backend vk --camera cam_exteriorDrive \
    --raster-lod --raster-lod-cull-px 1.5 --raster-lod-full-px 24 \
    --max-tris 80000000 --frames 4 --screenshot moore_ext_lod.png $M
```

Load is ~37 s (parsing 5.3 GB of USD), peak RSS ~5.4 GiB — fits the 16 GiB GPU
without any of the large-scene merge flags.

**Per-camera cost (VK raster, no LOD):**

| Camera | Visible / total instances | Drawn tris | `present` |
|--------|---------------------------|------------|-----------|
| `cam_diningRoom_01` (interior) | 7,302 / 297,518 | 118 M | ~779 ms |
| `cam_livingRoomFireplace` (interior) | 9,398 / 297,518 | 140 M | ~885 ms |
| `MASTER_cameraExtended` | 7,701 / 297,518 | 131 M | ~847 ms |
| **`cam_exteriorDrive`** (foliage) | **123,539 / 297,518** | **1.02 B** | **~5630 ms** |

**`cam_exteriorDrive` with `--raster-lod` (cull-px 1.5, full-px 24):**

| Mode | Full-detail instances | Drawn tris | `present` |
|------|----------------------|------------|-----------|
| LOD off | 123,539 | 1.02 B | ~5630 ms |
| LOD on (box proxies) | 1,715 | 102 M | **~655 ms** |

~**8.6×** faster present (5.6 s → 0.66 s), 10× fewer effective triangles, with the
near house + framing trees kept full-detail and only the distant foliage collapsed
to box proxies — visually near-identical:

| LOD off | LOD on (`--raster-lod`) |
|---------|--------------------------|
| ![Moore Lane exterior, full](images/midscale/moorelane-exterior-drive.jpg) | ![Moore Lane exterior, raster LOD](images/midscale/moorelane-exterior-drive-lod.jpg) |

The fully-composed single-file variant
`USD/MooreLane_ASWF_0621_fullComposition.usda` (3.8 GB ASCII) renders the same
content but parses much slower than the sublayered entry; prefer
`MooreLane_ASWF_0623.usda`.

---

## Takeaways

* Both scenes load and render **interactively with the default flags** — no
  `--max-draw-meshes` / `--max-gpu-mem` merge needed (contrast
  [`large-scene.md`](large-scene.md) §2.6.4). Kitchen_set is sub-second to draw;
  Moore Lane interiors are ~0.8 s/frame.
* Moore Lane's **exterior foliage** view is the one case that benefits from
  `--raster-lod` (1.02 B → 102 M effective tris, ~8.6× present), making it the
  natural middle-scale regression for the per-frame view-dependent LOD path.
* Use **`--core`** for both: it gives correct Z-up + robust framing on
  Kitchen_set and preserves the point-instanced foliage on Moore Lane.

# Part 3 — MaterialX shading vs Blender Cycles / EEVEE (2026-12-14)

`tools/render-parity/bench.py` times lusdview against Blender 5.3 Cycles and
EEVEE on one host (RX 9070 XT, `HSA_CU_MASK=0:0-31`; Cycles on HIP).
Scenes: `graph` (built by `make_graph_scene.py`: 9 spheres + ground, each a
Blender procedural graph; lusdview renders the MaterialX export, Blender the
`.blend`) and the StandardShaderBall `gold` / `bubblegum` parity scenes.
512², 128 spp, depth 8, no denoise/adaptive. Times are the render alone:
lusdview the summed per-pass GPU time (`LUSDVIEW_RT_TIMING`), Cycles its own
`render_time` from the EXR header (scene sync excluded), EEVEE the warm
`render()` call. Min of 3 runs; the GPU was shared with another process, so
medians are noisy (Cycles gold/bubblegum medians ~2x the min).

| scene | lusdview HIP (base) | lusdview HIP (after) | Cycles HIP | EEVEE |
|---|---|---|---|---|
| graph | 5321 ms | **3745 ms** | 2490 ms | 671 ms |
| graph, graphs disabled (`LUSDVIEW_GRAPH_DISABLE=1`) | — | 2936 ms | — | — |
| gold | 11032 ms | — | 10310 ms | 1153 ms |
| bubblegum | 27548 ms | — | 26950 ms | 1224 ms |

First-render overhead: Cycles 13–91 s (kernel load + sync), EEVEE 3–10 s
(shader compile; its optimized pass lands on run 2), lusdview hiprtc
0.1 s warm / ~16 s cold.

Changes measured ("after"), all bit-identical to base on HIP:
- **One graph evaluation per shading point** (Cycles SVM evaluates a shader
  once): `ptResolveMaterial` called the interpreter once per connected route,
  each re-running the whole graph. `evalMaterialXGraphRoutes` (CUDA/HIP/
  OpenCL/Metal megakernel), `swEvalMaterialXGraphNodes` (Slang) and a
  per-invocation value cache in `raytrace.comp` (Vulkan GLSL). Graph cost on
  `graph`: 2.39 s → 0.81 s.
- **Host graph optimizer** (`mtlx_graph_opt.cc`, after Cycles
  `ShaderGraph::clean` / `constant_fold`): forwarding-node bypass, exact
  constant folding, constant-select resolution, node merging; 10–25 % fewer
  nodes on the Blender export. `LUSDVIEW_GRAPH_OPT=0` disables it.

Remaining gap to Cycles on `graph` (1.5x) is mostly outside the graph: with
graphs disabled lusdview already takes 2.94 s. On the constant-material
scenes lusdview and Cycles are at parity.

Reproduce: `python3 tools/render-parity/bench.py --scenes graph,gold,bubblegum`.

## CUDA queue wavefront (WF2) default vs Cycles CUDA (2026-12-15)

RTX 5060 Ti node, 512², 64 spp, 8 bounces, no denoise/adaptive sampling,
matched Russian roulette; `bench.py --renderers lusdview-cuda,lusdview-cuda-mk,cycles
--cycles-device CUDA --repeat 3` (stress: repeat 1, `--vram-budget 4`). ms per
sample, min of repeats. The GPU was shared with another long-running compute
process, which penalises WF2's many short launches more than one megakernel.

| scene | lusdview WF2 (default) | lusdview megakernel | Cycles CUDA | VRAM MiB WF2 / MK / Cycles |
|---|---|---|---|---|
| graph | 17.6 | 15.0 | 13.3 | 518 / 328 / 854 |
| gold | 50.5 | 67.7 | 45.9 | 872 / 682 / 1468 |
| bubblegum | 79.2 | 144.5 | 117.2 | 872 / 682 / 1500 |
| stress (full, 4 GB budget) | 28.0 | — | 17.8 | 3974 / — / 7056 |

- WF2 beats Cycles on bubblegum (1.5×) and is within 10% on gold; graph and
  stress remain 1.3× and 1.6× behind.
- Against the megakernel, WF2 wins on gold, bubblegum and stress (stress was
  74.3 ms/spp on the megakernel) but loses on graph here. Kernel-time
  sums (nsys/ncu, 16 spp) put WF2 ahead on graph too (11.2 vs 14.8); the wall
  gap is launch latency under contention.
- WF2 costs ~190 MiB of path-state queues at 512²; lusdview still uses
  roughly half of Cycles' VRAM.

### CUDA WF2 drain turned off (2026-12-26)

The CUDA host now sets the drain threshold to 0, so `pt_wf2_drain` gets no
paths and the queued kernels finish them. With the drain on, two identical
renders of moving curves, hair and hair ribbons differed on an RTX 3070 with
the whole GPU, and the moving-curve images were visibly wrong. The cause inside
the kernel is not known. Measurements in this file that mention the CUDA drain
predate this. HIP is unchanged.

### WF2 without per-iteration host waits (2026-12-15)

The WF2 loop used to read the intersect queue sizes back to the host and wait
for them after every bounce. On a shared GPU each wait emptied the stream and
gave the time slice away. Now `pt_wf2_gate` decides on the GPU when the drain
takes over, every later kernel returns at once, and the host queues
iterations in chunks of 4, reading the stop flag of the previous chunk while
the next one runs. Images are bit-identical at a fixed sample batch
(`LUSDVIEW_RT_SAMPLE_BATCH=8`; with the adaptive batch the faster launches
pick other batch sizes, which changes per-launch camera jitter).

Same node and settings as above (`cuab2.sh`, 512², 64 spp, interleaved, min of 3;
GPU still shared):

| scene | WF2 before | WF2 now | megakernel |
|---|---|---|---|
| graph | 17.6 | 15.1 | 15.1 |
| gold | 49.5 | 45.8 | 68.0 |
| bubblegum | 77.0 | 72.2 | 144.1 |
| stress512 | 28.0 | 25.3 | — |

Within an iteration, the gap between kernels is now 0.4 µs (median, nsys).
The remaining idle time (about 10% of the graph render) falls between kernels
where the other process's time slices land; the megakernel absorbs the same
slices inside its kernel.

### WF2 shade: material sort and per-scene graph ops (2026-12-15)

- The shade queue is sorted by the hit's material inside partitions of the
  slot array (as Cycles' sort partitions): warp-aggregated count, one-block
  scan, scatter. On by default when two or more materials run graphs
  (`LUSDVIEW_CUDA_WF2_SORT=0/1` forces it). A whole-image sort made shade
  3.4× slower on gold: its word-major state loads stopped coalescing.
- At scene build the shade program is recompiled with only the graph ops the
  scene uses (`LU_GOPS_0..3`, cached per op set; 4–7 s cold, then cached;
  `LUSDVIEW_CUDA_WF2_SPECIALIZE=0` keeps the all-ops program).

RTX 5060 Ti, 512², 16 spp, fixed batch 8, ms/spp, bit-identical images:

| scene | before | after |
|---|---|---|
| stress512 | 26.6 | 25.5 |
| graph | 16.4 | 15.4 |
| gold | 46.5 | 45.7 |
| bubblegum | 72.0 | 70.2 |

On stress512 the sort lifts shade's active threads per warp from 7.6 to
22.3 and cuts interpreter instructions 4×, but shade time drops only ~5%:
at 255 registers (16% occupancy) it is bound by memory latency, i.e. the
path-state loads (~20% of stall samples) and the graph node fields read
from global memory (~15%). Closing the rest of the gap to Cycles needs a smaller
shade footprint (compact graph bytecode, fewer state words), not
scheduling.

Full stress scene (4K textures, `--vram-budget 4`, 64 spp, bench.py, one run):
lusdview WF2 24.7 ms/spp (was 28.0; peak VRAM 3976 MiB) against Cycles CUDA 17.8
(7056 MiB). The gap went from 1.6× to 1.4×.

### Slotted graph values (2026-12-15)

The CUDA/HIP interpreter used `values[node]` (64 F4s, 1 KB per thread), and
`ptResolveMaterial` copied every route into `gr[49]` (784 B). Now
`SlotMaterialGraph` (`mtlx_graph_slots.cc`) gives each node a
liveness-allocated slot on the host. It also resolves the bump source and keeps
`values[node]` for ramp, flake and matrix graphs. Routes are read straight
from the slots. The specialized shade program sizes `values[]` to the
scene's most slots (stress512 6, graph 3, gold/bubblegum 2). The shade stack
went from ~4.3 KB to 912 B. Images are bit-identical.

RTX 5060 Ti, 512², 16 spp, fixed batch 8, ms/spp:

| scene | before | after |
|---|---|---|
| stress512 | 25.6 | 23.0 |
| graph | 15.4 | 13.6 |
| gold | 45.8 | 38.6 |
| bubblegum | 70.3 | 62.9 |

Full stress scene after slotting (bench.py, 64 spp, `--vram-budget 4`, one run):
lusdview WF2 21.75 ms/spp (peak 3946 MiB) against Cycles CUDA 17.8 (7056 MiB):
the gap is now 1.2×.

### Integer node records and switch dispatch (2026-12-15)

The slotted rows now use aligned 24-float node records. The op word and the
input slots are exact integers read with one `float4` load (no `floorf`), and
each unconnected input's constant is one `float4`. The interpreter dispatches
with `switch(op)` (123 case labels) instead of a 99-branch `if` chain. Both
changes are bit-identical and measured neutral on the RTX 5060 Ti (stress512 23.0/23.2,
graph 13.7/13.6, gold 38.8/38.9, bubblegum 62.7/62.7 ms/spp, before/after).
Decoding and dispatch are not the shade kernel's cost. It stays at 255
registers with a 912 B stack, bound by memory latency on path state and
texture reads.

### Lean shade state (CUDA) and HIP check (2026-12-15)

- CUDA WF2 shade now moves only the path-state words it uses: the camera ray
  and splat fields never, the subsurface walk state only while in a walk.
  RTX 5060 Ti 16 spp ms/spp: stress512 23.1 → 21.8, graph 13.6 → 12.7, gold 39.1 →
  36.9, bubblegum 62.9 → 61.3. Images differ only in multiply-add rounding
  (bit-identical with `--fmad=false`).
- HIP (RX 9070 XT, 32 CUs via `HSA_CU_MASK`, megakernel, 512², 64 spp, best of 3,
  ms/pass): the slotted graph values and the removed route copy, against
  602d95540. Images are bit-identical.

| scene | before | after |
|---|---|---|
| graph | 11.5 | 10.2 |
| gold | 45.8 | 44.3 |
| bubblegum | 106.6 | 98.0 |
| stress512 | 28.0 | 24.5 |

### Full stress vs Cycles after the CUDA host-memory fix (2026-12-16)

RTX 5060 Ti (GPU shared with another process), 512², 64 spp, `--vram-budget 4`,
one run each. lusdview CUDA WF2 includes the lean shade state; its host RSS
peak is now 19.6 GB (was 40 GB and OOM-killed: the windowed CUDA viewport
also uploaded the scene to the software GL host).

| renderer | ms/spp | peak VRAM |
|---|---|---|
| lusdview CUDA | 20.93 | 3946 MiB |
| Cycles CUDA | 18.59 | 7056 MiB |

### Shade split into material + light kernels: rejected (2026-12-16)

Tried `pt_wf2_material` (arrive, miss, graph/texture material resolve, an
84-word hand-off record) then `pt_wf2_light` (lights, environment, BSDF).
Both halves still compiled to 255 registers (material: 1088 B stack, 636 B
spills), since each still moves the whole path state. RTX 5060 Ti 16 spp ms/spp,
unsplit -> split: stress512 22.0 -> 27.4, graph 13.1 -> 18.7, gold 37.1 ->
54.1, bubblegum 61.8 -> 80.4. Not committed.

nsys per-kernel GPU time (16 spp, unsplit) shows shade is not the stress
bottleneck: stress512 shadow 98 ms, intersect_lean 84, shade 51, regen 29,
drain 23 of 293 ms. Traversal (shadow + intersect) is 62%.

### Compact BVH2 traversal (2026-12-16)

The CUDA and HIP kernels walk a compact BVH2 (both child boxes in one
64-byte node, leaves encoded in the child refs), converted from the
existing trees at upload. CUDA WF2 also uses the one-loop two-level walk
for shadow rays always and for closest hit with >= 64 instances
(`LUSDVIEW_CUDA_TRAV_UNIFIED=0/1` forces it). Images are bit-identical
to the previous build on graph, gold, bubblegum and stress512 (CUDA and
HIP).

GPU kernel time, RTX 5060 Ti (shared with another GPU process), 512²,
16 spp, `LUSDVIEW_RT_SAMPLE_BATCH=8`, ms:

| scene | before | after |
|---|---|---|
| stress512 | 291 | 238–243 |
| bubblegum | 915–1058 | 783–829 |
| gold | 514 | 484–506 |
| graph | 152 | 143–148 |

stress512 per kernel: shadow 105 → 59–66, lean intersect 80 → 50.

HIP, RX 9070 XT (32 CUs), megakernel, 64 spp, ms/pass: graph 10.1 → 9.4,
gold 42.3 → 37.9, bubblegum 95.2 → 88.2, stress512 24.3 → 19.9.

Full stress scene, `bench.py` (512², 64 spp, 8 bounces, 4 GB budget):

| renderer | ms/spp | peak VRAM |
|---|---|---|
| lusdview CUDA | 17.33 | 3930 MiB |
| Cycles CUDA | 18.44 | 7056 MiB |

#### Unified traversal on HIP (RX 9070 XT, 32 CUs, megakernel, 64 spp, ms/pass, 2 runs)

| scene | two-loop | unified (all rays) | unified (shadow only) |
|---|---|---|---|
| graph | 9.0–9.4 | 9.9–10.5 | 9.6–10.0 |
| gold | 37.8–39.0 | 47.2–47.9 | 42.7–43.3 |
| bubblegum | 86.9–89.9 | 106.5–109.5 | 95.9–97.1 |
| stress512 | 19.2–20.0 | 20.4–20.8 | 20.1–21.5 |

Images are identical in every case. Both variants are slower on HIP, so HIP
keeps the two-loop walk; `LUSDVIEW_HIP_COMPILE_FLAGS=-DLU_TRAV_UNIFIED=1`
or `-DLU_TRAV_UNIFIED_SHADOW=1` opts in.

#### Why unified traversal is slower on HIP (profiled 2026-12-16)

The HIP phase profiler (`LUSDVIEW_HIP_PHASE_PROFILE=1`) now also counts the
occlusion walk: BLAS node reads, triangle tests, and loop trips by kind.
Gold, 64 spp:

| shadow walk | BLAS nodes | tris | loop trips | instance entries | exits | clk/call |
|---|---|---|---|---|---|---|
| two-loop | 1.68e9 | 1.03e9 | 2.88e9 | 1.00e9 | — | 6131 |
| unified, before | 1.68e9 | 1.03e9 | 4.80e9 | 1.00e9 | 0.93e9 | 9174 |
| unified, after | 1.68e9 | 1.03e9 | ~3.0e9 | 0.20e9 | 0.12e9 | — |

The nodes, triangles and register use (120 VGPRs, same spills) are the same.
The unified loop spent two extra trips per instance a ray reached: one for
the instance and one for the exit marker. Most of those instances are
rejected by their root node's children. It now tests the root's children in
the instance trip and enters (stacking the exit marker) only on a hit. Images
are unchanged, CUDA is neutral.

HIP after the fix (64 spp, ms/pass, 3 runs):

| scene | two-loop | unified shadow | unified all |
|---|---|---|---|
| graph | 9.2–9.9 | 9.3–10.0 | 9.8–10.0 |
| gold | 38.5–38.9 | 40.4–41.1 | 44.4–45.5 |
| bubblegum | 85.7–90.2 | 90.8–95.0 | 101.8–108.8 |
| stress512 | 19.6–20.0 | 19.8–20.0 | 19.9–20.8 |

Unified shadow went from +9..12% to +2..6% slower. The rest is the cost of
each trip through the unified loop's branches on a wave, so HIP keeps the
two-loop walk.

### SAH instance BVH (2026-12-16)

The TLAS was a median split with up to 4 instances per leaf. It is now a
binned SAH build with one instance per leaf (`LUSDVIEW_TLAS_MEDIAN=1` keeps
the median build; scenes over 2^20 instances use it). Images are unchanged.
On gold the HIP closest-hit walk read 1.26e9 BLAS nodes instead of 2.19e9.

| HIP, 64 spp, ms/pass | median | SAH |
|---|---|---|
| graph | 9.0–9.6 | 8.8–9.0 |
| gold | 36.6–38.6 | 34.7–36.9 |
| bubblegum | 85–89 | 82–85 |
| stress512 | 18.7–19.5 | 17.5–17.7 |

CUDA WF2 GPU time: shadow −12..22%, total −1..5%.

### Lighter `pt_wf2_regen` (CUDA, 2026-12-16)

ncu had `pt_wf2_regen` at 254 registers and memory-bound. Two causes:

- The volume compositing in `ptPathFinish` sized its registers even with no
  volumes. Regen is recompiled with `LU_NO_VOLUMES` for such scenes.
- Every new path evaluated the environment weight total, a per-scene
  constant. `pt_wf2_init` now computes it once per launch.

| CUDA GPU time, 16 spp, ms | before | after |
|---|---|---|
| graph | 142–144 (regen 43) | 131–133 (regen 15) |
| gold | 472 (regen 74–77) | 458 (regen 66) |
| bubblegum | 763–764 (regen 85) | 755 (regen 76) |
| stress512 | 231–234 (regen 38–41) | 208–214 (regen 19–24) |

Images identical.

### Queue wavefront on HIP: ported, not adopted (2026-12-16)

The WF2 schedule now runs on HIP (`LUSDVIEW_HIP_WF2=1`): the same
programs, queues and chunked host loop as CUDA, with the warp ops
(`__match_any_sync` and friends) as wave32 equivalents. Images match the
megakernel up to rounding (gold: max 1.6e-4, mean relative 5e-8; the split
programs contract multiply-adds differently). It is 2x slower, so HIP keeps
the megakernel by default.

RX 9070 XT, 32 CUs, 512², 16 spp at a batch of 8, ms/pass, best of 2–3
runs (the GPU is shared with another process):

| scene | megakernel | WF2 |
|---|---|---|
| graph | 9.4 | 18.2 |
| gold | 35.9 | 68.0 |
| stress512 | 17.6 | 32.6 |

Per-kernel GPU time (`LUSDVIEW_HIP_WF2_PROFILE=1`), gold, 8 samples, best
run: shade 186–217, intersect lean 70–78, shadow 53–84, intersect 22–55,
drain 19–40, compact 17–27, sort 18 ms. The kernels alone (about 420 ms,
52 ms/spp) cost more than the whole megakernel (36 ms/spp), so this is not
launch overhead.

Why CUDA and HIP differ: the CUDA megakernel ran at 255 registers and very
low occupancy, which splitting fixed. The HIP megakernel is already tuned
(`amdgpu_waves_per_eu(12)`, 120 VGPRs plus scratch). The WF2 shade program
inlines the path phases to keep the state in registers. On HIP that leaves
one large function at 192 VGPRs that spills 563 of them.

Tried on gold:

- **`__launch_bounds__(64)`:** frees up to 256 VGPRs, but occupancy drops.
  Shade took 452 ms and the full intersect 480 ms, against 218 and 36.
  Kept as `-DLU_WF2_HIP_B64=1`, off.
- **Phases out of line in shade:** `-DLU_PT_PHASE_NOINLINE`, no gain.
- **Waves-per-EU hints for the WF2 kernels:** `-DLU_WF2_WAVES_PER_EU=8`
  or `12`, no gain; 12 made shade slower.

Also fixed for HIP: `pt_wf2_drain` now carries the megakernel's waves-per-EU
attribute. It shares trace's out-of-line phases, and without the attribute
the path program's `trace` grew from 120 to 184 VGPRs.

### WF2 traversal on the RT cores (OptiX), opt-in (2026-12-16)

`LUSDVIEW_CUDA_WF2_HWRT=1` (a build with OptiX: `-DLIGHTUSD_LUSDVIEW_OPTIX=ON
-DOptiX_ROOT=<optix-dev v9.1.0>`) moves two of WF2's traversals onto the RT
cores, through OptiX over the scene's IAS:

- **Closest hits of the lean intersect queue:** `__raygen__wf2_closest`
  writes each hit into the path state, then `pt_wf2_intersect_hw` does the
  rest of `pt_wf2_intersect_lean`.
- **Plain shadow rays:** `__raygen__wf2_shadow`, terminating on the first
  hit.

Scenes with cutouts keep the software kernels, and so do shadow rays in
scenes with shadow linking. Subsurface walks and the drain tail also stay in
software. The raygens run in a pipeline of their own, so the preview
raygen's stack does not size theirs.

Correctness, 16 spp:

- **Shadow visibility:** identical to the software walk (gold differs in
  the same pixels with and without hardware shadows).
- **Closest hits:** differ in rounding (OptiX's watertight triangle test), so
  images differ per pixel but agree statistically. Stress512: image means
  117.459 and 117.461, 32x32 block means within 0.4/255. Gold: mean
  relative difference 1.8e-4.
- **Default path:** byte-identical to the previous build.

GPU time per kernel with `ncu` (RTX 5060 Ti, 512², 1 spp, each kernel
isolated, so the other process on the GPU does not count):

| gold, 1 spp, ms | software | OptiX |
|---|---|---|
| lean intersect | 2.40 | — |
| shadow | 2.70 | — |
| OptiX launches (34) | — | 1.19 |
| `pt_wf2_intersect_hw` | — | 0.26 |
| shade | 4.67 | 4.72 |
| render total | 11.10 | 7.59 |

The two traversals cost 1.45 ms instead of 5.10 (3.5x less), and the render
uses 32% less GPU time. Building the acceleration structures takes 2.15 ms
once per scene.

| stress512, 1 spp, ms | software | OptiX |
|---|---|---|
| lean intersect | 1.27 | — |
| shadow | 1.15 | — |
| OptiX launches (18) | — | 0.76 |
| `pt_wf2_intersect_hw` | — | 0.10 |
| shade | 1.38 | 1.38 |
| drain | 1.36 | 1.39 |
| render total | 5.84 | 4.31 |

On stress512 traversal goes from 2.42 to 0.86 ms (2.8x less) and the render
from 5.84 to 4.31 (26% less). The drain tail, still software, is now a third
of the render. Building the acceleration structures for its 257 meshes takes
92.7 ms, plus 2.9 ms of compaction, once per scene.

Wall time on the RTX 5060 Ti is the opposite: 64 spp ms/spp, best of 3, software
against OptiX: graph 11.1 vs 26.5, gold 40.1 vs 65.8, bubblegum 55.0 vs 85.9,
stress512 19.3 vs 39.2. That GPU is shared with another process at 99%.
After each OptiX launch the GPU sits idle for our process for about 3 ms:
222 gaps over 0.5 ms with OptiX against 103 without (nsys, gold, 16 spp).
The software run's gaps come only at the chunk boundaries' stop-flag
copies. Each OptiX launch apparently yields the time slice to the other
context. On a GPU of its own that cost should not exist, but this machine
cannot show it, so the switch stays off by default until a measurement on
an idle GPU.

VRAM: the GAS and IAS are built whenever an OptiX build attaches to the
device, beside the software BVH, which the drain and full intersect still
use.

### HIP BLAS walk on the RDNA ray accelerators (2026-12-16)

HIP now tests BLAS boxes with `image_bvh64_intersect_ray` (RDNA2 and later)
over a 4-wide copy of each compact BLAS (`rt_bvh.hh` `HwBox4Node`, 128 B: four
child codes and boxes, grown by about 4 ulps so the hardware never rejects a
child the software test enters). The hardware returns the entered children
nearest first; leaves still use the software `triHit`, so hits are the same
triangles with the same t/u/v, and only which of two equally distant
triangles wins can change. The TLAS stays in software. On by default for
the preview and path programs; `LUSDVIEW_HIP_HWBVH=0` turns it off, and
other AMD targets compile the software walk.

Probed on gfx1201: the descriptor needs the size field opened to the whole
VA range (`0x8000ffff` in dword 3); its triangle mode returns t·den and den
but not both barycentrics, so triangles stay in software.

9070 XT, half the GPU, megakernel, 512², 64 spp, ms per pass, best of 4
interleaved runs (the GPU is shared with another process):

| scene | software | hardware boxes |
|---|---|---|
| graph | 9.4 | 9.0 |
| gold | 35.3 | 32.0 |
| bubblegum | 71.5 | 69.8 |
| stress512 | 17.3 | 16.4 |

Images: graph byte-identical; gold, bubblegum and stress512 differ in under
0.01% of pixels (ties), max 0.0026 on stress512.

### Full stress scene, CUDA WF2 vs Cycles (2026-12-16, `8972826fd`)

RTX 5060 Ti (shared with another process), 512², 64 spp, 4 GB VRAM
budget, one run each, default software traversal:

| renderer | ms/spp | first render | peak VRAM |
|---|---|---|---|
| lusdview CUDA (WF2) | 16.32 | 7.1 s | 4078 MiB |
| Cycles CUDA | 18.28 | 15.2 s | 7056 MiB |

lusdview is 1.12x faster than Cycles (17.33 ms/spp at `f736fbdb3`; the SAH
TLAS and lighter regen since). This binary is built with OptiX, which
builds the GAS/IAS at upload even with LUSDVIEW_CUDA_WF2_HWRT off: that is
the extra ~150 MiB over the earlier 3930 MiB and most of the 7.1 s first
render.

OptiX builds now create the GAS/IAS only when something can trace them:
`LUSDVIEW_CUDA_WF2_HWRT=1`, `--optix`, or `Auto` on a scene the OptiX
preview transport supports (no MaterialX graphs, no points, level-set
volumes only). stress512, 16 spp, lusdview process VRAM: 2048 -> 1920 MiB
by default (image byte-identical), 2048 MiB with `HWRT=1`.

Full stress rerun with that change (`d01422376`), same settings: lusdview
CUDA 16.26 ms/spp, peak 3948 MiB, first render under 0.1 s; Cycles CUDA
18.28 ms/spp, 7056 MiB, 16.8 s first render.

### Status: HIP/CUDA path tracer settled (2026-12-16)

Full stress scene (RTX 5060 Ti, 512², 64 spp): lusdview CUDA 16.26
ms/spp in 3948 MiB, Cycles CUDA 18.28 ms/spp in 7056 MiB. The campaign
started at 74.3 ms/spp (4.1x behind Cycles).

**Defaults**

| | CUDA | HIP |
|---|---|---|
| path tracer | queue wavefront (WF2) | megakernel |
| BLAS boxes | software, compact BVH2 | RDNA ray accelerators (4-wide box nodes), RDNA2+ |
| TLAS | binned SAH, one instance per leaf | same |
| unified one-loop walk | shadow rays; closest hit at 64+ instances | off |
| shade program | specialized per scene (graph ops, value slots) | — |
| OptiX GAS/IAS | built only when something traces them | — |

**Opt-in and diagnostic switches kept**

- `LUSDVIEW_CUDA_WF2=0`: the CUDA megakernel instead of WF2.
- `LUSDVIEW_CUDA_WF2_HWRT=1`: WF2 closest-hit and plain shadow rays on the
  RT cores (OptiX build). 3.5x less traversal GPU time on gold, but slower in
  wall time on a GPU shared with another process; needs an idle-GPU
  measurement before it can be the default.
- `LUSDVIEW_CUDA_WF2_SORT`, `LUSDVIEW_CUDA_WF2_SPECIALIZE`,
  `LUSDVIEW_CUDA_TRAV_UNIFIED`: force the per-scene choices.
- `LUSDVIEW_HIP_WF2=1`: HIP queue wavefront (2x slower than the megakernel).
- `LUSDVIEW_HIP_HWBVH=0`: HIP software BLAS walk; `=4`: 4-wide hardware
  box nodes with software triangle tests (the default off RDNA4).
- `LUSDVIEW_HIP_COMPILE_FLAGS=-DLU_TRAV_UNIFIED_SHADOW=1` / `-DLU_TRAV_UNIFIED=1`:
  HIP unified walk (2-6% / 15-20% slower).
- `LUSDVIEW_RT_SAMPLE_BATCH=<n>`: fixed sample batch (comparable images,
  profiling); `LUSDVIEW_HIP_PHASE_PROFILE=1`, `LUSDVIEW_HIP_WF2_PROFILE=1`:
  where the time goes.

Removed in this clean-up, all measured as losses or neutral: the HIP WF2
`__launch_bounds__(64)` and waves-per-EU hints, the out-of-line phase
switch for the shade program, and the per-walk split of the HIP hardware
BVH switch. Images are byte-identical before and after (CUDA and HIP,
gold and stress512).

**Remaining optimization, roughly by expected gain**

1. *Idle-GPU measurement of OptiX WF2 (CUDA).* The RT cores cut traversal
   GPU time 2.8-3.5x (render GPU time -26 to -32%); every wall-time loss
   seen came from yielding to the other GPU process after each OptiX launch. If it holds
   on an idle GPU, make HWRT the default and compare against Cycles on
   OptiX, which is the fair match then.
2. *Drain tail on the RT cores (CUDA).* With HWRT the software drain is a
   third of stress512's GPU time. It runs the megakernel step, which can't
   call `optixTrace`; options are an OptiX-module drain (the path step
   compiled into the OptiX program) or a cheaper drain trigger.
3. *Shade kernel (both).* Still 255 registers on CUDA, waiting on memory
   (path state ~20%, graph node reads ~15%). Splitting it lost 25-46%; what
   is left is per-material specialization of the graph (constant folding
   into code), not data layout.
4. *HIP hardware triangles.* gfx12's box-node instruction returns t but not
   both barycentrics in the BVH4 triangle mode, so triangles stay in
   software. The RDNA4 BVH8 / dual-ray forms
   (`image_bvh8_intersect_ray`, `image_bvh_dual_intersect_ray`) were not
   tried; their node format needs RADV's gfx12 layout.
5. *HIP queue wavefront.* 2x slower than the megakernel: the shade kernel
   hits the 192-VGPR limit and spills, and raising it halves occupancy. Only
   worth revisiting with a much smaller shade kernel (item 3).
6. *Scene load.* Done (below): 880 -> 172 s on the full stress scene. What
   is left: ~75 s of USD read and PNG decode before the texture pass, and
   17 s of geometry assembly in rt_scene_build.
7. *Smaller items (<10% each).* 16-byte aligned triangle loads (+78 MiB on
   stress), precomputed triangle edges (changes rounding), spatial-split
   BVH.

### Faster scene load: transfer-override table and parallel mips (2026-12-16)

Full stress scene (96 4K PNGs, 273 textures, 6.5M tris), HIP, this machine
(32 cores), wall time from start to the first trace:

| build | load | texture pass | peak RSS |
|---|---|---|---|
| before | 880 s | 756 s | — |
| 256-entry transfer table | (same pass, now mip-bound) | | |
| + one texture per worker | 172 s | 64 s | 22.4 GB |

- `MaterialXBuildTransferOverrideTexture` (textures with an explicit
  MaterialX colorspace) ran six `powf` per texel, single-threaded. Decode,
  correction and encode act on each 8-bit channel alone, so a 256-entry
  table computed by the same float operations gives the same bytes
  (`lightrt_bridge_test` checks all codes, both encodings, all values).
- `FinalizeDrawTextures` built mip chains one texture at a time; textools'
  own threads kept only ~1.3 of 32 cores busy. Textures now run one per
  worker (cores, at most 16; `LUSDVIEW_TEXTURE_THREADS` caps), each worker's
  textools calls single-threaded (`TexToolsSetThreadBudget`), GPU compressor
  calls serialized, failure messages kept in texture order.

Renders are byte-identical (stress512, bubblegum, full stress at 1 spp).
The serial build's peak RSS on the CUDA host was 19.6 GB (CUDA); the workers' float
working sets add up to ~0.3 GB each.

### Parallel PNG decode, mip sRGB table, wide HDR/16-bit texels (2026-12-16)

Same scene and machine, both builds run back to back under the same load:

| build | load | material discovery | texture pass | peak RSS |
|---|---|---|---|---|
| previous (`d27db0226`) | 154 s | 72 s | 53 s | 22.4 GB |
| this | 92 s | 17 s | 44.5 s | 24.1 GB |

- **Parallel decode.** Material discovery decoded each texture where a
  material first asked for it, serially (~0.9 s per 4K PNG). A miss now
  reserves its draw slot and hands read + decode to a worker pool
  (`LUSDVIEW_TEXTURE_THREADS`); results are settled in request order before
  anything reads pixels or the decoder budget changes, so slot ids and budget
  decisions are exactly the serial ones. `TextureDecoder::Decode` is split
  into `DecodeUnadmitted` (thread-safe) + `Admit` (serial budget charge). Not
  used for `.usdz` or a hard `--texture-budget-mb` (a rejected texture would
  already own a slot); files whose header doesn't read stay serial. MaterialX
  colorspace-override copies of a pending texture get their slot at once and
  are built when the source settles (`MaterialXPendingTextures`).
- **sRGB table in textools mips.** The sRGB-aware mip builder linearized every
  base texel with `powf`; 8-bit input has 256 values, so a table from the same
  expressions gives the same floats.
- Renders are byte-identical (full stress, stress512, graph). Peak RSS rises
  ~1.7 GB from decodes in flight.

**Wide texels (CUDA/HIP).** The RT texture table stored everything as RGBA8:
HDR textures were clamped to 1 and sRGB-encoded on the CPU, 16-bit PNGs were
narrowed at decode. Now (`wideTexels`, CUDA and HIP only; other backends keep
RGBA8):

- HDR: half floats, linear, unclamped; 16-bit: the source unorm16 texels with
  their sRGB flag. The kernel converts at fetch (`sampleTexLevelWide`; format
  in `TexDesc::srgb` bits 4..7, layout unchanged).
- Mips are box-filtered in linear light and stored as half (HDR textures had
  no RT mips before).
- The decoder keeps a 16-bit copy (`TextureDecodeOptions::keep_16bit`,
  `DrawTextureCPU::rgba16`), dropped if the image is resized.

8-bit-only scenes are byte-identical with unchanged speed (HIP and CUDA).
Gold and bubblegum (ACEScg EXR walls/floor) change by 0.2% mean, max 0.004 /
0.037, and run 2-3% slower on CUDA (8-byte texels, trilinear over the new
mips). A 16-bit PNG emissive test reads 300/65535 where the old path read the
rounded 1/255.

### Faster mip chains (2026-12-17)

Full stress scene load, HIP, this machine, wall time to the first image:

| build | load |
|---|---|
| before (`38280c75a` + mesh-build reserves) | 87.2 s |
| exact mip speedups (`351db28cb`) | 76.7–77.8 s |
| + `LUSDVIEW_MIP_FROM_PREVIOUS=1` | 68.0 s |

- **Exact speedups (default):** sRGB colour chains filter every level from
  the full linear base. The 8-bit base now converts through a table, the
  linear base is premultiplied once instead of per level
  (`tir_options.input_premultiplied`), and border windows use SSE2 across
  the four channels. Mips and images are byte-identical.
- **From-previous mips (default since 2026-12-17; `LUSDVIEW_MIP_FROM_PREVIOUS=0`
  builds every level from the base):** builds each level from the previous
  one (sRGB chains still filter in linear light). Chains build about 1.85x
  faster; level 1 is identical and deeper levels differ by about 0.003 on
  average (0–1 scale). No lusdview test depends on the exact mip pixels
  (the full suite with it forced on failed only the known gsplat and
  unbuildable lusdrender tests), so no references changed.

### Compiled material-graph shapes, CUDA WF2 (2026-12-17)

The WF2 shade program can compile each distinct graph *shape* (node count,
op words, input slots; constants and textures still come from the rows) as
a template instantiation with constant ops, so the op dispatch folds away.
`LUSDVIEW_GRAPH_SHAPES=N` caps the shapes (default 32, 0 = off); a scene
with more keeps the interpreter. Images are byte-identical (graph, gold,
bubblegum, stress512).

| ncu, 1 spp, RTX 5060 Ti | shade off | shade on | frame off | frame on |
|---|---|---|---|---|
| graph scene (few shapes) | 1.24 ms | 1.13 ms | 3.44 ms | 3.30 ms |
| stress512, cap 256 (>128 shapes) | 1.48 ms | 1.38 ms | 6.07 ms | 5.84 ms |

stress512 gives almost every material its own graph structure, so at the
default cap it keeps the interpreter: compiling all its shapes took 15 min
for -4% frame time. First compile of gold's shade program: 5.3 -> 9.9 s
(cached afterwards). Upper bound measured on HIP by skipping graph
evaluation entirely: 20-25% (graph, stress512).

### RDNA4 hardware triangle test: probe (2026-12-17)

`tools/render-parity/probes/rdna4_bvh8_triangle_probe.hip` builds one GFX12
primitive node by hand (uncompressed: 52-bit header, nine full floats, ids
at the indices midpoint, a 29-bit pair descriptor at the end of the 128-byte
node; layout from Mesa RADV `src/amd/vulkan/bvh/README.md` and `encode.h`)
and intersects it with `__builtin_amdgcn_image_bvh8_intersect_ray` using
RADV's descriptor (IJ return, pointer flags, compressed/wide-sort/instance
enable). On the RX 9070 XT, 4096 random rays agree with a software
Moller-Trumbore test on every hit/miss, max |dt| 1.2e-6, |du|/|dv| 3e-7.
The result carries t, both barycentrics, the primitive id and a back-face
bit for each triangle of a pair (unlike the 4-wide instruction).

### RDNA4 hardware triangle tests: BVH8 BLAS walk (2026-12-17)

On RDNA4 (gfx12) the HIP BLAS walks now use `image_bvh8_intersect_ray`
over BVH8 nodes (`AppendHwBvh8` in `rt_bvh.cc`): box nodes with up to
eight 12-bit quantized children, and compressed primitive nodes holding up
to eight triangle pairs, so triangles are tested in hardware too. The TLAS
runs on the hardware too (below). This is the default on gfx12; `LUSDVIEW_HIP_HWBVH=4` keeps the
4-wide box nodes, which other GPUs use.

RX 9070 XT (`HSA_CU_MASK=0:0-31`), 512x512, 16 spp, sample batch 8, best of
4 interleaved runs, ms/pass:

| scene | 4-wide boxes | BVH8 boxes + triangles |
|---|---|---|
| gold | 37.3 | 34.9 (-6%) |
| bubblegum | 77.7 | 75.3 (-3%) |
| graph | 9.4 | 9.3 (-1%) |
| stress512 | 16.7 | 14.7 (-12%) |
| full stress (one run each) | 16.7 | 14.4 (-14%) |

Images match the software triangle test to rounding, not byte for byte:
image means agree within 2e-4, and 0.01-1.2% of pixels differ by more than
5% (paths that diverge after a slightly different hit point). The hardware
walk applies the software test's `t > 1e-4` self-intersection epsilon;
without it, subsurface walks re-hit their own surface (bubblegum's mean
shifted 0.5%).

Memory: the first version stored one triangle pair with full-float
vertices per 128-byte node, about 4x the 4-wide box nodes (540 MiB vs
130 MiB on the stress scenes). Primitive nodes now use the compressed
layout RADV's encoder writes (`encode_triangles_gfx12.comp`): the pairs of
one box node share as few nodes as fit, with up to 15 deduplicated
vertices stored as per-axis payloads under a common prefix, and triangle
ids as a base plus low-bit payloads. A box child names its pair through
the pair index in its node pointer. Images are byte-identical to the
uncompressed nodes.

| scene | uncompressed | compressed |
|---|---|---|
| gold | 169,057 nodes, 20.6 MiB | 73,107 nodes, 8.9 MiB |
| graph | 23,706 nodes, 2.9 MiB | 10,444 nodes, 1.3 MiB |
| stress512 / full stress | 4,425,906 nodes, 540.3 MiB | 1,918,113 nodes, 234.1 MiB |

Compression costs no speed. Against the 4-wide box nodes (best of 4
interleaved, a less loaded machine than the table above): gold 33.1 ->
31.2 (-6%), bubblegum 68.5 -> 62.3 (-9%), graph 8.6 -> 8.2 (-5%),
stress512 15.3 -> 13.5 ms/pass (-12%), against -6/-3/-1/-12% for the
uncompressed nodes.

### RDNA4 hardware top level: instance nodes (2026-12-17)

The TLAS now runs on the ray accelerators too (`AppendHwTlas8` in
`rt_bvh.cc`): BVH8 box nodes over GFX12 instance nodes (256 bytes: the
world-to-object matrix, row-major 3x4; the instance index as 24-bit user
data; one child box covering the BLAS in object space), in the same node
buffer as the BLAS nodes. At an instance node the hardware returns the
object-space ray, or 0xffffffff in dword 7 when the ray misses the
instance's object-space box, and the walk continues into that instance's
BLAS on one shared stack; draining back to the TLAS entries restores the
world ray. Shadow rays check each instance's light mask before entering.
`LUSDVIEW_HIP_HWTLAS=0` keeps the software TLAS walk.

RX 9070 XT, 16 spp, best of 4 interleaved, ms/pass:

| scene | software TLAS | hardware TLAS |
|---|---|---|
| gold | 32.1 | 28.4 (-12%) |
| bubblegum | 67.5 | 63.5 (-6%) |
| graph | 8.3 | 8.1 (-2%) |
| stress512 | 13.5 | 12.8 (-5%) |

Images: graph and stress512 byte-identical; gold and bubblegum differ only
by rounding (no pixel by 1% or more), from the hardware's ray transform. A
device probe with 300 randomly rotated, scaled and translated instances of
two BLASes matched brute force on 20000 rays.

### RDNA4 hardware traversal stack (2026-12-17, opt-in)

`LUSDVIEW_HIP_HWSTACK=1` runs the BVH8 walks on RDNA4's LDS stack
instruction (`ds_bvh_stack_push8_pop1_rtn`): one instruction pushes a box
node's children nearest first and returns the next node, an all-skip
vector (`0xfffffff9`) only pops, and an empty stack returns `0xfffffffe`.
Pushing past the ring sets bit 30 of the returned address and older
entries are lost; the walk then redoes the ray on the register stack from
its best hit so far. Probed on the RX 9070 XT; the stack needs LDS reserved
in the kernel, or pops return nothing.

Images are byte-identical to the register stack. Speed, 6 interleaved
rounds, median ms/pass (register -> LDS): gold 30.3 -> 30.1, bubblegum
64.0 -> 62.8, graph 8.1 -> 8.1, stress512 12.8 -> 12.6, all within this
machine's noise. Deeper stacks are much slower (gold: 16 entries 27.8,
32 entries 41.8, 64 entries 89.4 ms/pass), presumably because the LDS per
64-thread block limits occupancy. So the register stack stays the default.
