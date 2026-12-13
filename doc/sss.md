# Subsurface scattering: algorithm survey and direction for lusdview

Status: survey (2026-12). Goal: an algorithm between the cheap approximations
(screen-space blur, dipole-type profiles) and the brute-force volumetric
random walk, judged on both speed and accuracy.

## 1. Where lusdview stands

- All path tracers (Vulkan compute-BVH, D3D12 wavefront, HIP/CUDA) use a
  volumetric random walk (`ptWalkStep`,
  `examples/lusdview/slang/rt/vk/swbvh_path_shared.slang`): exponential
  flights, Henyey-Greenstein phase, chromatic walk weights, up to
  `--pt-max-sss-events` (256) events, then a Lambertian walk exit.
- It matches Cycles' random walk on the shader balls (bubblegum 1.0018 mean
  luminance at 256²/512 spp).
- Cost: on the RX 570 the walk is ~1/3 of bubblegum's frame time; every step
  is a BVH traversal (~36 node visits). Steps are spent mostly deep inside the
  medium, where the light is already diffuse and the geometry far away.

## 2. Families of methods

Rough cost and accuracy order, cheapest first.

### 2.1 Screen- and texture-space diffusion
- Texture-space diffusion (d'Eon & Luebke 2007) and separable screen-space
  SSS (Jimenez et al. 2015): blur irradiance with a diffusion profile.
- Real time; ignore geometry behind the visible surface (no back-lighting
  through thin parts without extra transmittance hacks). Not usable in a path
  tracer as-is.

### 2.2 Analytic BSSRDF profiles (diffusion)
- Classical dipole (Jensen et al. 2001), multipole for thin slabs (Donner &
  Jensen 2005), quantized diffusion (d'Eon & Irving 2011), photon beam
  diffusion (Habel et al. 2013; an "Efficient PBD for directional SSS"
  follow-up appeared in IEEE TVCG 31(9), 2025), directional dipole (Frisvad
  et al. 2014), Christensen-Burley empirical profile (2015).
- Used as "probe-ray" BSSRDFs in production (sample radius from the profile,
  project onto the surface with probe rays).
- Cheap and low-noise, but derived for a semi-infinite flat slab: they lose
  energy or glow wrongly on thin, concave and highly curved geometry, and
  cannot represent internal occluders or multiple materials.

### 2.3 Volumetric random walk (path-traced SSS)
- Disney Hyperion (Chiang et al. 2016, "Practical and controllable SSS"),
  Pixar RenderMan (Wrenninge et al. 2017, non-exponential flights), Arnold,
  Cycles ("Random Walk").
- Exact for the medium model; handles any geometry. Cost grows with albedo
  and optical thickness (number of events ~ thickness² in the diffusive
  regime), and so does noise.

### 2.4 Variance reduction for random walks
- Zero-variance / Dwivedi sampling (Křivánek & d'Eon 2014; Meng et al. 2016):
  bias the direction and flight sampling toward the surface, shortening walks
  and evening out throughput. Implemented in Cycles (D9932): shorter walks,
  noticeably less noise.
- Volume path guiding from the zero-variance theory (Herholz et al. 2019):
  learned caches of the adjoint solution guide all decisions.
- Resampling (ReSTIR) of SSS paths; the SIGGRAPH 2025 Advances talk "Real-time
  SSS via hybrid ReSTIR path tracing and diffusion" combines resampled walks
  with a diffusion fallback, using offline random walks as reference.

### 2.5 Learned in-between models
- Shape-adaptive learned SSS (Vicini, Koltun & Jakob 2019): fit a low-order
  polynomial to the local geometry, a network samples the exit point and
  absorption in one step. Near random-walk quality at a fraction of the cost;
  needs a trained model and a learned-sampler runtime.
- Neural BSSRDFs (e.g. arXiv 2312.15711, heterogeneous media) and real-time
  neural translucency (diffusion-block models, <0.5 ms/frame): object- or
  material-specific training, not general.

### 2.6 Accelerated walks in the diffusive regime
- Walk-on-spheres style: when the walker is far from every boundary, replace
  the many steps inside the largest empty sphere by one jump with the known
  (tabulated) exit distribution of that sphere. Exact up to the table; the
  boundary region is still walked step by step, so thin and curved geometry
  stays correct.

## 3. Comparison

| method | cost | thin / curved geometry | noise | needs training |
|---|---|---|---|---|
| screen space | lowest | wrong | none | no |
| analytic profile + probes | low | approximate | low | no |
| random walk | high | exact | high | no |
| random walk + Dwivedi / guiding | medium-high | exact | lower | no (guiding: caches) |
| learned shape-adaptive | medium | near-exact | low | yes |
| sphere-jump walk | medium | exact (to table) | like random walk | offline table only |

## 4. Direction for lusdview

1. **Sphere-jump walk** (implemented and dropped, see section 5): at a walker position x, a lower bound R on
   the distance to the nearest surface (BVH closest-point query, any lower
   bound is safe). If R is many mean free paths, jump to a point on the
   sphere of radius R using a precomputed table indexed by optical radius and
   albedo (exit weight per channel, exit-direction distribution; isotropic
   start by symmetry, anisotropic g via similarity-reduced coefficients only
   inside the jump). Near the surface, normal steps. Opt-in
   (`LUSDVIEW_SSS_JUMP=1`); the default walk stays byte-identical.
2. **Dwivedi sampling** (implemented, opt-in, see section 6).
3. Learned models only if 1-2 fall short; they add a training pipeline.

## 5. Result: sphere-jump walk (implemented, measured, dropped)

Implemented on the D3D12 wavefront tracer (local branch
`exp/sss-sphere-jump`): a table of brute-force sphere walks
(`tools/sss/sphere_table.cc`; 25 optical radii 0.25-16 x 21 albedos x 32 exit
cosines, built in 4 s; re-simulation agrees within 1%), hero-channel exit
sampling with per-channel density ratios, and two distance lower bounds:
an exact BVH closest-point query, and per-instance world-space distance
grids (8-corner Lipschitz bound). A per-path cache skips queries until the
walker has moved far enough for a jump to become possible (exact).

Accuracy is fine: against the plain walk, mean luminance agrees within 0.5%
and the per-pixel difference is at the seed-to-seed noise level.

Speed is not. RX 570, bubblegum 512², walk-kernel time per 4 spp:

| distance bound | walk steps / spp | walk time |
|---|---|---|
| none (plain walk) | 4.99 M | 1.04 s |
| BVH query (exact) | 2.39 M | 1.76 s |
| grid 48³-ish (1.3 MiB, 0.4 s build) | 4.48 M | 1.04 s |
| grid 128 (23 MiB, 7.6 s build) | 4.02 M | 1.01 s |
| grid 192 (78 MiB, 25 s build) | 3.78 M | 1.00 s |

A 10x denser variant (radius / 10): 1.37 s plain, 1.42 s with jumps (grid
cells larger than the 3-mfp jump threshold).

Why: the steps a jump removes are the cheap ones. A flight-bounded traversal
deep inside the medium touches few BVH nodes; the expensive steps are near
the surface, where most surface-lit walks spend their time (light diffuses
out within a few mean free paths of where it entered) and where no jump is
possible. The exact query costs ~69 node visits, more than the steps it
saves. Sphere jumps pay off for deep, volume-dominated transport (thick
media lit from inside, very long walks hitting the event cap), not for
translucent objects lit from outside.

## 6. Result: Dwivedi-guided walk (implemented, opt-in)

D3D12 wavefront tracer, `LUSDVIEW_SSS_GUIDE=1` (default off; output with it
off is byte-identical). After each scatter event the walk samples, as in
Cycles, either the phase function or a Dwivedi lobe around the entry normal
(toward the surface 90% of guided samples, away 10%) with a flight stretched
along the normal; guided fraction 1 - max(0.5, |g|^0.125). One hero channel
(by walk weight) samples both direction and flight, and the path weight
divides by the full density over channels and techniques, so the estimate is
unbiased. Not guided: the first segment after entry, and the last events
before the event cap.

RX 570, bubblegum: walk kernel 1.03 -> 0.86 s per 4 spp at 512² (0.78 ->
0.74 s/spp). Against a 1024-spp reference at 128²/128 spp (two seeds):

| | unguided | guided |
|---|---|---|
| relRMSE | 0.28, 2.05 (firefly) | 0.22, 0.23 |
| mean luminance ratio | 0.9999, 1.0080 | 0.9985, 0.9993 |

Robustness (128²/128 spp vs a 1024-spp unguided reference, two seeds):

- Thin geometry (subsurface radius x10): mean luminance 1.0004 / 1.0003
  guided vs 0.9985 / 1.0017 unguided; ~10% faster; relRMSE 0.69 (one
  firefly) / 0.31 guided vs 0.33 / 0.40 unguided.
- Anisotropy 0.8 (OpenPBR subsurface_scatter_anisotropy): 0.9991 / 1.0028
  guided vs 1.0002 / 1.0031 unguided; same noise. Expected: the guided
  fraction is 1 - 0.8^0.125 = 2.8%, so guiding is nearly off.

Testing this found that OpenPBR subsurface anisotropy never reached the
renderers: the converter read only the standard_surface name, the realtime
OpenPBR params builder did not copy it, and the render C API had no name for
it. All three are fixed; OpenPBR's subsurface_scatter_anisotropy is used as
the phase g directly.

Anisotropy model (follow-up). The walk used to combine g as
subsurface_anisotropy + 0.5*subsurface_scatter_anisotropy; the 0.5 had no
source (both names are the same HG g) and is gone. Cycles' Random Walk
(Blender 5.3 kernel source) uses van de Hulst albedo with sigma_t = 1/radius,
the same model as lusdview; its /(1 - g) extinction scaling is only in the
legacy mapping. A similarity scaling sigma_t'/(1 - alpha g) was tried and
dropped. The Cycles reference script now passes Subsurface Anisotropy.

Delta lights. The HIP/CUDA and Vulkan ray-query walks left the medium as a
straight ray, so subsurface never received a DistantLight (black sphere). The
exit is now a white Lambertian with light sampling in all four tracers, as in
Cycles.

Independent reference. tools/sss/sssref.cc is a CPU Monte Carlo of the
synthetic scenes (analytic sphere r = 1 front-lit, slab 3x3x0.3 back-lit,
radius 0.3, colour 0.8, one sun, black background) with the two entry models:
cosine (lusdview) and GGX-VNDF refracted (Cycles). On plain diffuse it matches
Cycles to 0.06%. Brightness ratio to the reference of the same entry model:

| case          | lusdview HIP (cosine) | lusdview HIP (refracted, prototype) | Cycles (refracted) |
|---------------|-----------------------|-------------------------------------|--------------------|
| sphere g = 0  | 0.999                 | 1.001                               | 0.996 (vs entry IOR 1.01: 1.000) |
| sphere g = 0.8| 0.999                 | 1.005                               | 1.13 (vs entry IOR 1.01: 1.005) |
| slab g = 0    | 1.047                 | 1.040                               | 0.81 (flat-shaded: 0.97) |
| slab g = 0.8  | 1.053                 | 1.032                               | 0.80 (flat-shaded: 0.97) |

lusdview implements both models correctly (slab residual: edges).

Slab: Blender imports the 8-vertex box (no authored normals) smooth-shaded,
so the face normals bend toward the corners and the exit Lambertian darkens
toward the edges. With the faces flat-shaded Cycles matches the reference to
0.1-1% across the interior at both g = 0 and 0.8; the remaining 3% is a 1-2
pixel silhouette offset, not subsurface.

Sphere: resolved, a setup artefact. The Cycles script sets Specular IOR
Level 0 (to match specular_weight 0), and Cycles' Principled BSDF derives the
subsurface entry IOR from the same adjusted eta (svm/closure.h: f0 scaled by
2*level, eta = ior_from_F0(f0), bssrdf->ior = eta, clamped to 1.01). The
camera ray therefore enters almost unrefracted. With entry IOR 1.01
(SSSREF_IOR) the reference matches Cycles: sphere g = 0 0.9995, g = 0.8
1.005 overall and within 1-2.5% in every region, side-lit sun (rotateXYZ
0, -70) 1.001. Also checked and ruled out on the way: Cycles' Dwivedi
guiding and opposite-interface probe (a port, SSSREF_GUIDE, matches the plain
walk within 1%), the 256-event kill, the similarity switch after event 9,
normals and the legacy /(1 - g). Under a uniform white environment Cycles and
the reference agree within 1% at any IOR.

So Cycles' Random Walk is the model as stated, with entry IOR = the
specular-adjusted Principled eta. Entry refraction matters only at oblique
view: a frontal sun matches with either entry IOR; a sun at 70 degrees off
axis differs by up to 2x at the lit rim at g = 0.8. A refracted entry in
lusdview should take its IOR the same way to match Cycles.

Under directional light the entry model matters: cosine entry is 1.14x Cycles
(entry IOR 1.01) on the sphere. lusdview now uses the refracted entry with the
Cycles IOR rule in all tracers. Against Cycles, 512 spp:

| scene                      | HIP   | D3D12 / Vulkan (Slang) |
|----------------------------|-------|------------------------|
| sphere g = 0.8             | 0.994 | 0.994                  |
| side sun g = 0.8           | 0.995 | 0.996                  |
| side sun, specular_weight 1| 0.987 | 0.986                  |
| bubblegum (ball crop)      | 0.995 | 0.995                  |

Bubblegum was 1.001 with the cosine entry; per 32-pixel tile both entries
stay within 2.5% of Cycles.

An earlier synthetic table here was measured with a broken setup (the Blender
sun did not light the scene) and has been removed.

## 7. Next candidates

- Guiding by default once checked on more scenes (thin geometry, high
  anisotropy) and ported to the Vulkan/HIP/CUDA walks.
- A cheaper near-surface step: the walk is latency-bound on BVH traversal
  close to dense geometry; a per-material local surface proxy (Vicini-style
  polynomial, fitted at walk entry) could replace traversal for flights that
  stay near the entry point.

## Sources

- [Real-Time Subsurface Scattering via Hybrid ReSTIR-Path-Tracing and Diffusion (SIGGRAPH 2025 Advances)](https://advances.realtimerendering.com/s2025/content/sss-siggraph-2025-advances-published.pdf)
- [Efficient Photon Beam Diffusion for Directional Subsurface Scattering (TVCG 2025)](https://researchconnect.stonybrook.edu/en/publications/efficient-photon-beam-diffusion-for-directional-subsurface-scatte/)
- [Zero-variance theory for efficient subsurface scattering (Křivánek & d'Eon 2014, notes)](https://cgg.mff.cuni.cz/~jaroslav/papers/2014-zerovar/2014-zerovar-notes.pdf)
- [Volume Path Guiding Based on Zero-Variance Random Walk Theory](https://cim.mcgill.ca/~derek/files/volume-path-guiding-TOG.pdf)
- [Cycles D9932: Dwivedi guiding for path-traced SSS](https://developer.blender.org/D9932)
- [Neural BSSRDF (arXiv 2312.15711)](https://arxiv.org/pdf/2312.15711)
- [Real-Time Neural Homogeneous Translucent Material Rendering Using Diffusion Blocks](https://www.researchgate.net/publication/389633350_Real-Time_Neural_Homogeneous_Translucent_Material_Rendering_Using_Diffusion_Blocks)
- [A Rapid Hierarchical Rendering Technique for Translucent Materials (Jensen & Buhler)](http://graphics.ucsd.edu/~henrik/papers/fast_bssrdf/fast_bssrdf.pdf)
- Cited from memory, not re-checked online: Jensen et al. 2001; Donner & Jensen 2005; d'Eon & Irving 2011; Habel et al. 2013; Frisvad et al. 2014; Christensen & Burley 2015; Jimenez et al. 2015; Chiang et al. 2016; Meng et al. 2016; Wrenninge et al. 2017; Vicini et al. 2019.
