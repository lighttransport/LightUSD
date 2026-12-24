// SPDX-License-Identifier: Apache-2.0
// lusdrender — CLI option parsing (Options) + the null asset-resolution shim.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <climits>
#include <cstdint>
#include <string>

#include "tsd/tinysubdiv.hh"
#include "lusdr_context.hh"

namespace lusdr {

bool ParseIntStrict(const std::string &s, int *out) {
  if (!out || s.empty()) return false;
  errno = 0;
  char *end = nullptr;
  long v = std::strtol(s.c_str(), &end, 10);
  if (errno == ERANGE || end != s.c_str() + s.size()) return false;
  if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) {
    return false;
  }
  *out = int(v);
  return true;
}

bool ParseFloatStrict(const std::string &s, float *out) {
  if (!out || s.empty()) return false;
  errno = 0;
  char *end = nullptr;
  float v = std::strtof(s.c_str(), &end);
  if (errno == ERANGE || end != s.c_str() + s.size() || !std::isfinite(v)) {
    return false;
  }
  *out = v;
  return true;
}

bool ParseDoubleStrict(const std::string &s, double *out) {
  if (!out || s.empty()) return false;
  errno = 0;
  char *end = nullptr;
  double v = std::strtod(s.c_str(), &end);
  if (errno == ERANGE || end != s.c_str() + s.size() || !std::isfinite(v)) {
    return false;
  }
  *out = v;
  return true;
}

bool ParseColor(const std::string &s, Vec3 *out) {
  if (!out) return false;
  size_t p0 = s.find(',');
  size_t p1 = (p0 == std::string::npos) ? std::string::npos : s.find(',', p0 + 1);
  if (p0 == std::string::npos || p1 == std::string::npos ||
      s.find(',', p1 + 1) != std::string::npos) {
    return false;
  }
  Vec3 v;
  if (!ParseFloatStrict(s.substr(0, p0), &v.x) ||
      !ParseFloatStrict(s.substr(p0 + 1, p1 - p0 - 1), &v.y) ||
      !ParseFloatStrict(s.substr(p1 + 1), &v.z)) {
    return false;
  }
  *out = v;
  return true;
}

bool ParseLargeSceneProfile(const std::string &s,
                            Options::LargeSceneProfile *out) {
  if (!out) return false;
  std::string v = s;
  for (char &c : v) {
    c = char(std::tolower(static_cast<unsigned char>(c)));
  }
  if (v == "off") {
    *out = Options::LargeSceneProfile::Off;
  } else if (v == "auto") {
    *out = Options::LargeSceneProfile::Auto;
  } else if (v == "caldera") {
    *out = Options::LargeSceneProfile::Caldera;
  } else if (v == "island") {
    *out = Options::LargeSceneProfile::Island;
  } else if (v == "alab") {
    *out = Options::LargeSceneProfile::ALab;
  } else {
    return false;
  }
  return true;
}

void PrintUsage(const char *prog) {
  std::cout
      << "lusdrender - CPU preview raytrace renderer for USD\n\n"
      << "Usage:\n"
      << "  " << prog << " input.usd output.png [options]\n\n"
      << "  " << prog << " --mtlx material.mtlx output.png [--mtlx-material name]\n\n"
      << "Options:\n"
      << "  --verified-math       Strict modeled graph sine/cosine (CPU --mtlx).\n"
      << "  --energy-mode M       reference (default) | conservative (certified glass R/T\n"
      << "                        scale; CPU MaterialX BSDF).\n"
      << "  --layering L          physical (default) | graph: the OpenPBR graph's layer\n"
      << "                        throughput on transmission (double Fresnel; diagnostic\n"
      << "                        for comparison with OSL/MaterialX; CPU MaterialX BSDF).\n"
      << "  --mtlx-mipmaps        Build MaterialX texture mips for per-hit filtering.\n"
      << "  --volume-mtlx FILE --volume-mtlx-look NAME  Apply a MaterialX look to volumes.\n"
      << "  --volume-render path|dense  Path trace UsdVol fog on sparse grids, or march dense copies\n"
      << "                         (path: CPU defaults to -materialShading lightrt-bsdf, -ambient 0, linear .exr)\n"
      << "                         (default: path with -cuda --path-trace, else dense).\n"
      << "  --volume-budget-mb N   Memory for the sparse grids (default 1024; coarser values when over).\n"
      << "  --volume-events N      Scattering events per path (default 64).\n"
      << "  --volume-lamp 0|1      Sample flames as lights (default 1).\n"
      << "  -h, -help              Show this help.\n"
      << "  --scene-preview       Convert/cache a bounded preview before rendering.\n"
      << "  --preview-kind gaussian|points|volume (default gaussian).\n"
      << "  --preview-budget-mib N Total renderer cap (default 1/4 VRAM).\n"
      << "  --preview-resolution N Sampling resolution; auto by default.\n"
      << "  --preview-lod-pixels N Camera LOD error (default 2 pixels).\n"
      << "  --preview-no-lod      Load the finest cached representation.\n"
      << "  --preview-compute auto|cpu|vulkan|cuda  Conversion compute backend.\n"
      "  --preview-volume-grids  Open an existing UsdVol scene directly.\n"
          "  --preview-volume-mode surface|medium  Direct-grid rendering mode.\n"
          "  --preview-volume-cutoff F    Residual transmittance, [0,1] (default 1e-7; 0 disables).\n"
          "  --preview-volume-steps N     Ray step budget, 1..65536 (default 4096).\n"
          "  --preview-shadow-steps N     Shadow step budget, 1..65536 (default 1024).\n"
          "  --preview-volume-step-size F  Step in voxel units, (0,2] (default .5).\n"
          "  --preview-volume-error F     Relative quadrature error, [0,1] (default .001).\n"
          "  --preview-volume-bounces N   Scattering orders, 1..256 (default 1).\n"
          "  --preview-volume-samples N   Paths per pixel, 1..64 (default 2).\n"
          "  --preview-light-samples N    Textured light samples, 1..64 (default 8).\n"
          "  --preview-accumulation-frames N  Stable-camera frame cap, 1..4096 (default 64).\n"
      "  --preview-volume-density/scattering/emission/anisotropy F  Medium controls.\n"
      "  --preview-volume-headlight / --preview-volume-no-shadows  Lighting controls.\n"
      << "  --preview-no-source-refine  Keep the initial cached samples.\n"
      << "  --preview-volume-carrier  Use cached isosurface meshes.\n"
      << "  --preview-cache-dir DIR --preview-refresh  Cache location/regeneration.\n"
      << "  -w, -width <N>         Output width (default 960).\n"
      << "  -height <N>            Output height (default from aspect or 540).\n"
      << "  -camera <path|name>    Camera absolute path or camera name.\n"
      << "  -lookAt E T [U]        Free camera: eye, target, up as x,y,z.\n"
      << "  -fov DEG               Vertical field of view for -lookAt.\n"
      << "  -orthoHeight H         Make the -lookAt camera orthographic, H scene\n"
      << "                         units tall (width from the image aspect).\n"
      << "  -lensShift SX,SY       Lens shift of the -lookAt camera (normalized\n"
      << "                         filmback offsets, as UsdGeomCamera's).\n"
      << "  -assetBaseDir <dir>    Resolve relative assets from this directory.\n"
      << "  -renderSettings <path> Select a UsdRender RenderSettings prim.\n"
      << "  --aov <color|depth|worldNormal|geometricNormal|shadingNormal|eyeNormal|primId|materialId|mtlxNode:NAME|mtlxDiffuseWeight|mtlxSpecularWeight|mtlxCoatWeight|mtlxTransmissionWeight> capture (.pfm for data)\n"
      << "  -aovDepthMode <distance|eyeZ|window>  depth AOV encoding (default distance;\n"
      << "                         window = OpenGL window depth, as Storm/usdrecord; set by -usdrecordLook).\n"
      << "  --all-products        Render settings products; output is a filename prefix.\n"
      << "  -renderProduct <path>  Select one product from the settings.\n"
      << "  -renderPass <path>     Apply a local RenderPass render source/visibility.\n"
      << "  -fitScale <value>      Auto-fit camera distance multiplier (default 1.8).\n"
      << "  -viewDir <x,y,z>       Auto-fit camera direction from target to eye.\n"
      << "  -purpose <list>        Visible USD purposes: default,render,proxy,guide.\n"
      << "  -showGuide             Include purpose=guide geometry.\n"
      << "  -hideProxy             Hide purpose=proxy geometry.\n"
      << "  -hideRender            Hide purpose=render geometry.\n"
      << "  -hideDefault           Hide default-purpose geometry.\n"
      << "  -timecode <value>      USD timecode to evaluate.\n"
      << "  -samples <N>           Deterministic supersamples per pixel (default 1).\n"
      << "  --gsplat-kernel disc|cycles  Gaussian splat kernel (default disc).\n"
      << "      cycles: Blender Cycles 3D ellipsoid + stochastic opacity via\n"
      << "      LightRT on the CPU, or -vk/-vkr (Vulkan) / -hip (HIP) within\n"
      << "      -maxVram GiB (default 4); -samples sets spp (16 if left at 1).\n"
      << "      With meshes, CPU, Vulkan ray queries and HIP trace splats on camera,\n"
      << "      bounce and shadow rays. CPU defaults to -materialShading lightrt-bsdf,\n"
      << "      -ambient 0 and scene-linear .exr (as Blender's Cycles).\n"
      << "  --gsplat-colorspace linear|srgb  Splat SH radiance encoding (default linear).\n"
      << "  --gsplat-motion-steps N  Motion-blur samples per splat across the camera\n"
      << "      shutter (shutter:open/close), as Cycles motion steps (default 3, 1 = off).\n"
      << "  -bg <r,g,b>            Background color in linear RGB (default 0,0,0).\n"
      << "  -rasterTransparency sorted|weighted  Vulkan raster transparency (default sorted).\n"
      << "  -ambient <value>       CPU ambient term or Vulkan raster no-IBL floor\n"
      << "                         (defaults: CPU 0.05, Vulkan raster 0.12).\n"
      << "  -noShadows             Disable hard shadow rays.\n"
      << "  -smooth                Interpolate authored normals (default)\n"
      << "  -flat                  Use per-face geometric normals for polygon meshes\n"
      << "  -volumeLevelSet <surface|fog>\n"
      << "                         Shade UsdVol levelSet fields as an isosurface\n"
      << "                         (default) or as fog with density = clamp(-sdf).\n"
      << "                         instead of per-face geometric normals.\n"
      << "  -ibl <default|envmap>  DomeLight IBL precompute backend: the built-in\n"
      << "                         reference, or the vendored envmap library.\n"
      << "  -noDisplace            Disable UsdPreviewSurface displacement.\n"
      << "  -displaceScale <f>     Global displacement multiplier (default 1.0).\n"
      << "  -rtPreview             Use mmap zero-copy mesh preview path for large USDC.\n"
      << "  -progress              Print long-running load/build progress.\n"
      << "  -quality <fast|default|hq>\n"
      << "                         LightRT BVH build quality (default default).\n"
      << "  -threads <N>           LightRT build threads (0 = backend default).\n"
      << "  -maxMem <GiB>          Finite process/load budget (0 = automatic).\n"
      << "  -maxArrayElements <N>  Decoded USD array count cap (default 16777216).\n"
      << "  -diagnosticEmission    Unlit emissive channel diagnostic, sRGB/no tone map\n"
      << "  -diagnosticMaterial NAME  Resolved native roughness/metallic, sRGB/no tone map\n"
      << "  -subdiv <N>            Subdivision level for Mesh subdivisionScheme\n"
      << "                         catmullClark/loop/bilinear (default 0).\n"
      << "  -subd <direct|tessellate>\n"
      << "                         direct: ray trace catmullClark meshes as their\n"
      << "                         limit surface (feature-adaptive Bezier patches,\n"
      << "                         Bezier clipping; non-instanced scenes). With\n"
      << "                         -hip/-cuda/-vk/-vkr the patch primary rays are\n"
      << "                         traced on that GPU; shading stays on the CPU.\n"
      << "  -subdIsolation <N>     Feature isolation depth for -subd direct, 1..8\n"
      << "                         (default 4).\n"
      << "  -subdCreaseIsolation <N> Isolate semi-sharp creases up to N levels\n"
      << "                         (exact until their sharpness decays; deeper\n"
      << "                         creases use fitted end caps). 0 = isolation.\n"
      << "  -openusdSphere        Use the OpenUSD adapter sphere tessellation.\n"
      << "  -openusdPrimitives    Match OpenUSD implicit-surface tessellation for\n"
      << "                         generated Capsule, Cone, Cylinder, and Sphere.\n"
      << "  -sphereSubdivisions <N> Icosphere tessellation level for USD Sphere\n"
      << "                         prims, 0..6 (default 4; 20*4^N triangles).\n"
      << "  -complexity <low|medium|high|veryhigh>\n"
      << "                         usdrecord refinement preset -> subdiv 0/1/2/3.\n"
      << "  -autoframe             usdrecord-style auto camera framing.\n"
      << "  -timecode <t>          Evaluate animation at time code t.\n"
      << "  -defaultTime           Evaluate at the default (non-animated) time.\n"
      << "  -frames <FRAMESPEC>    Render an animation; one image per time code.\n"
      << "                         FRAMESPEC: t | start:end | start:end x stride,\n"
      << "                         comma-separated. Output path uses # for the\n"
      << "                         frame number (e.g. frame.####.png). Frames\n"
      << "                         re-stream only the meshes that change.\n"
      << "  -mask <PATH[,PATH...]> Restrict rendering to these prim subtrees;\n"
      << "                         defer payloads outside the selected subtrees.\n"
      << "  -variant <SET=SEL>     Override variant selection (e.g.\n"
      << "                         --variant districtLod=full). Repeatable.\n"
      << "  -rtLod                 Per-instance view-dependent LOD: distant meshes\n"
      << "                         -> box proxy, sub-pixel placements dropped (CPU\n"
      << "                         -rtPreview two-level TLAS, and -vk/-vkr/-d3d/-hip\n"
      << "                         flatten-side; parity with viewer --rt-lod).\n"
      << "  -rtLodFullPx <px>      Promote to full mesh at/above this projected\n"
      << "                         radius (default 64).\n"
      << "  -rtLodCullPx <px>      Drop placements below this projected radius (def 2).\n"
      << "  -rtLodNoProxy          Full-or-Cull only (no box proxies).\n"
      << "  -rtLodFrustumCull      Also drop off-screen instances (FASTER but changes\n"
      << "                         shadows/reflections/GI; off by default).\n"
      << "  -lodStream             View-dependent district LOD: a proxy pass picks\n"
      << "                         the nearest districts to the camera and promotes\n"
      << "                         them to districtLod=full under a memory budget\n"
      << "                         (the rest stay proxy). Implies -rtPreview/next.\n"
      << "  -gpuTriangleChunk N    GPU triangle chunk limit (default 262144).\n"
      << "  -gpuMaterialPathTriangles N  Material path limit (default 1000000).\n"
      << "  -triangleChunk N       CPU triangle chunk limit (default 262144).\n"
      << "  -curveChunk N          Curve segments per chunk (automatic by default).\n"
      << "  -ribbonMode <quad|cubic|flat>  Analytic ribbon kernel (default quad).\n"
      << "  -curveFilter           Blend round curves by how much of the pixel they\n"
      << "                         cover: smooth hair at few samples (CPU).\n"
      << "  -gaussianChunk N       Splats per chunk (default 262144).\n"
      << "  -gaussianMax N         Explicit diagnostic splat cap (default unlimited).\n"
      << "  -hermiteSegments N     Segments per Hermite or cubic curve span,\n"
      << "                         1..1024 (default 8).\n"
      << "  -instChunkTris N       Prototype BLAS limit (default 8388608).\n"
      << "  -instBatchTris N       Instanced build batch (default 16000000).\n"
      << "  -instBudget N          Instance placement limit (automatic by default).\n"
      << "  -forceVkrFallback      Force Vulkan compute fallback.\n"
      << "  -forceWide             Force wide instancing.\n"
      << "  -noPtex / -gpuNoDome    Disable Ptex loading / GPU dome.\n"
      << "  -hideDome              Light with the DomeLight but render the bg color\n"
      << "                         (matches usdrecord's frame recorder).\n"
      << "  -coherentColors        Store BLAS colors in leaf order.\n"
      << "  -lightDoubleCount      Enable diagnostic legacy indirect-light counting.\n"
      << "  -noLightNee            Disable area-light next-event estimation.\n"
      << "  -ptexProbe FILE        Write per-sample Ptex diagnostics.\n"
      << "  -ptexMipLevels N       Per-face Ptex atlas mip levels, 1..8 (default 3).\n"
      << "  -rtDebugAov NAME       Vulkan material-path diagnostic (see README).\n"
      << "  -vkDumpF32 FILE        Write raw Vulkan float RGBA.\n"
      << "  -tempDirectory DIR     Directory for generated LOD wrappers.\n"
      << "  --preview-native-host  Explicitly enable native preview services.\n"
      << "  --preview-vulkan-library FILE / --preview-cuda-driver-library FILE\n"
      << "  --preview-cuda-compiler-library FILE  Absolute backend library paths.\n"
      << "  --preview-software     Select software-only preview compute.\n"
      << "  --preview-debug-validate / --preview-trace-pipeline  Preview diagnostics.\n"
      << "  -maxVram <GiB>         GPU VRAM budget for -lodStream (0 = 0.5*device).\n"
      << "  -lodDistrictMem <GiB>  Est. host RSS charged per promoted district\n"
      << "                         (cost-model calibration; default 10).\n"
      << "  -lodDistrictVram <GiB> Est. VRAM charged per promoted district (def 3).\n"
      << "  -lodMinVerts <N>       Skip container children below N proxy verts\n"
      << "                         (trigger/volume prims; default 1000).\n"
      << "  -lodMaxVerts <N>       Skip children above N proxy verts (sprawling\n"
      << "                         non-district overlays; 0=off, default 2000000).\n"
      << "  -lodContainer <name>   Namespace prim whose children are LOD districts\n"
      << "                         (default mp_wz_island_geo, the Caldera layout).\n"
      << "  -memProfile speed|balanced|compact|auto\n"
      << "                         Curve memory against render time (default\n"
      << "                         compact). speed keeps a second copy of the\n"
      << "                         segments for shading; compact stores round cubic\n"
      << "                         curves as control points and makes the segments\n"
      << "                         for each ray; auto takes the fastest one that\n"
      << "                         fits -maxMem.\n"
      << "  -largeSceneProfile off|auto|caldera|island|alab\n"
      << "                         Resolve a Vulkan large-scene preset over existing\n"
      << "                         backend/LOD/memory knobs. Explicit CLI flags win;\n"
      << "                         texture resize/compression flags are unchanged.\n"
      << "  -materialResolver legacy|tydra|compare\n"
      << "                         Core material resolver. tydra is the default;\n"
      << "                         legacy is the compatibility path; compare\n"
      << "                         renders legacy and reports differences.\n"
      << "  -materialShading legacy|lightrt-bsdf\n"
      << "                         CPU material shading path. lightrt-bsdf is an\n"
      << "                         experimental opt-in direct-light BSDF path.\n"
#ifdef LIGHTUSD_WITH_QJS
      << "  -js <file.js>          Drive rendering from a JavaScript script.\n"
      << "                         Scene + BVH stay resident across renders\n"
      << "                         (memory-persistent, e.g. camera animation).\n"
      << "                         API: lusdrender.{setCamera,orbit,setResolution,\n"
      << "                         setAmbient,setBackground,setShadows,setSamples,\n"
      << "                         autoframe,bounds,stats,render}.\n"
#endif
      << "  -mcp                   Run an MCP server (stdio JSON-RPC) that keeps the\n"
      << "                         scene + BVH resident: load, set_time, render,\n"
      << "                         render_frames, cameras, prim inspection, compare,\n"
      << "                         stats (+ eval with QuickJS). The input is optional.\n"
      << "  -mcpHttp <port>        With -mcp: serve MCP over HTTP POST /mcp on\n"
      << "                         127.0.0.1:<port> instead of stdio.\n"
      << "  -streamHttp <port>     Serve a WebSocket browser viewer that streams\n"
      << "                         rendered frames; orbit/pan/dolly from the browser\n"
      << "                         re-render on the resident scene (no output needed).\n"
      << "  -streamCodec <c>       Idle-refine codec when the view is stable: png\n"
      << "                         (default) or qoi (lossless).\n"
      << "  -streamMotionRes <px>  Long-edge cap for low-quality frames while moving\n"
      << "                         (default 1280; rendered small for speed).\n"
      << "  -streamMotionQuality <n>  Motion JPEG quality 1-100 (default 45).\n"
      << "  -streamIdleMs <ms>     Input-quiet time before the lossless refine\n"
      << "                         frame is rendered (default 320).\n"
      << "  -vk                   Use the Vulkan compute intersection backend.\n"
      << "  -metal                Use the shared offscreen Metal raster backend (macOS).\n"
      << "  --raster-transmission native|storm-opacity  OpenPBR Vulkan mesh transmission.\n"
      << "  -vkRaster             Use the shared offscreen Vulkan raster backend.\n"
      << "  -vkr                  Use the Vulkan ray-tracing backend.\n"
      << "  -distantSolidAngle    Scale unnormalized DistantLights by their cone's solid\n"
         "                        angle (UsdLux/Storm semantics; CPU, Vulkan and shared raster).\n"
      << "  -distantScale <F>     Extra factor on -distantSolidAngle lights (default 1).\n"
      << "  -noLightShadows       Authored distant lights cast no shadows (Storm\n"
         "                        default; vkr path).\n"
      << "  -referenceCameraLightAdd Add the reference camera light to the authored\n"
         "                        lights instead of replacing them.\n"
      << "  -referenceCameraLight Use only UsdAppUtilsFrameRecorder's camera\n"
      << "                        light (constant attenuation),\n"
      << "                        ignoring authored lights; for paired\n"
      << "                        usdrecord beauty captures.\n"
      << "  -usdrecordSidedness   usdrecord/Storm sidedness: no back-face culling,\n"
      << "                        single-sided surfaces keep their authored normal\n"
      << "                        (CPU preview only).\n"
      << "  -transparentBackground Misses are transparent: alpha is the sample\n"
      << "                        coverage and colour is premultiplied, as usdrecord\n"
      << "                        writes it (CPU preview only; use -samples for AA).\n"
      << "  -usdrecordNormals     Polygonal meshes without valid authored normals get\n"
      << "                        smooth normals, as Storm generates them (CPU only).\n"
      << "  -usdrecordLook        All of -usdrecordSidedness -usdrecordNormals\n"
      << "                        -displayTransform srgb -transparentBackground -msaa 4\n"
      << "                        -msaaPerPrimitive\n"
      << "                        -materialShading lightrt-bsdf -distantSolidAngle\n"
      << "                        -noLightShadows -aovDepthMode window, and no\n"
      << "                        default -ambient on UsdPreviewSurface. Like usdrecord it\n"
      << "                        adds the camera light (-referenceCameraLightAdd), renders\n"
      << "                        default+proxy purposes and hides the dome from the camera.\n"
      << "  -disableCameraLight   With -usdrecordLook: no camera light (usdrecord flag).\n"
      << "  -enableDomeLightVisibility  GPU backends, -usdrecordLook: show the dome to the camera.\n"
      << "  -msaa <N>             usdrecord/Storm-style antialiasing: coverage from N\n"
      << "                        samples (2/4/8 use the standard GL/D3D positions),\n"
      << "                        shading once per pixel (CPU preview only).\n"
      << "  -msaaPerPrimitive     With -msaa: shade every triangle a pixel's samples\n"
      << "                        see, as Storm (default with -usdrecordLook).\n"
      << "  -msaaPerMesh          With -msaa: shade once per mesh, plus coincident\n"
      << "                        layers (default without -usdrecordLook): a sample on\n"
      << "                        a shared edge does not depend on round-off.\n"
      << "  -vkDevice <N>         Select Vulkan physical-device index (default auto).\n"
      << "  -curveSegments <1..64> Spline samples per span for instanced GPU tubes (default 8)\n"
      << "  -vkInstancedStream    Offline instancing with one TLAS slice resident (all placements)\n"
      << "  -vkInstanced          -vkr + a true two-level GPU TLAS (one BLAS per\n"
      << "                        prototype, shared across instances; saves VRAM on\n"
      << "                        instanced scenes). Falls back to flat if no shares.\n"
      << "  -gpuShade cpu|preview GPU backend shading mode. cpu preserves the current\n"
      << "                        reference CPU shade-after-hit path; preview reserves\n"
      << "                        the fast GPU-preview shader path and currently falls\n"
      << "                        back to cpu until that shader path is enabled.\n"
      << "  -d3d, -d3d11          Use the Direct3D 11 compute backend (Windows).\n"
      << "  -d3d12                Use the Direct3D 12 compute backend (Windows).\n"
      << "  -hip                  Use the HIP/ROCm GPU-compute backend (AMD).\n"
      << "  -cuda                 Use the shared CUDA/NVRTC RT backend (NVIDIA).\n"
      << "  --path-trace          Trace paths on GPU, or on CPU with --mtlx.\n"
      << "  --linear-output FILE.exr   Write scene-linear GPU path-trace output.\n"
      << "  --pt-quality interactive|final\n"
      << "  --pt-samples <N>      Path-trace sample target (0 = backend default).\n"
      << "  --pt-max-depth <N>    Maximum path depth (1..64).\n"
      << "  --pt-rr-depth <N>     Russian-roulette start depth.\n"
      << "  --pt-seed <N>         Deterministic path-trace and subsurface seed.\n"
      << "  --cpu-subsurface <surface|random-walk>  CPU LightRT BSDF subsurface mode.\n"
      << "  --pt-opacity blend|glass  UsdPreviewSurface opacity below 1 with -cuda --path-trace:\n"
      << "                        blend with what is behind (default), or a glass surface.\n"
      << "  --pt-variance <f>     Relative convergence threshold (0 disables).\n"
      << "  -texMaxSize <N>       Downsize loaded textures whose longest edge exceeds N\n"
      << "                         (auto-bounded unless explicitly set).\n"
      << "  -texBudgetMb <N>      Decoded texture budget in MiB (auto-derived unless\n"
      << "                         explicitly set).\n"
      << "  -texCompress off|bc   Request BCn compression; currently falls back to\n"
      << "                        resized 8-bit textures where a backend lacks BCn.\n"
      << "  -udim sparse|atlas    UDIM handling mode (default sparse).\n"
      << "  -noDirectPrims         Tessellate USD shapes/curves/NURBS instead of\n"
      << "                         using lusdrender direct primitive paths.\n"
      << "  -stats                 Print scene/BVH stats.\n"
      << "  -noar                  Disable external asset resolution.\n";
}

bool ParseArgs(int argc, char **argv, Options *opt) {
  if (!opt) return false;
  if (argc <= 1) {
    PrintUsage(argv[0]);
    return false;
  }
  std::vector<std::string> positional;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto need_value = [&](const char *name) -> const char * {
      if (i + 1 >= argc) {
        std::cerr << "Missing value for " << name << "\n";
        return nullptr;
      }
      return argv[++i];
    };
    // These limits and diagnostics are explicit inputs, never environment reads.
    size_t* limit = nullptr;
    if (a == "-gpuTriangleChunk") limit = &opt->gpu_triangle_chunk;
    if (a == "-gpuMaterialPathTriangles") limit = &opt->gpu_material_path_triangles;
    if (a == "-triangleChunk") limit = &opt->triangle_chunk;
    if (a == "-curveChunk") limit = &opt->curve_chunk;
    if (a == "-gaussianMax") limit = &opt->gaussian_max;
    if (a == "-gaussianChunk") limit = &opt->gaussian_chunk;
    if (a == "-instBudget") limit = &opt->inst_budget;
    if (limit || a == "-hermiteSegments" || a == "-instChunkTris" || a == "-instBatchTris") {
      const char* value = need_value(a.c_str());
      char* end = nullptr;
      errno = 0;
      const unsigned long long n = value ? std::strtoull(value, &end, 10) : 0;
      const unsigned long long maximum = limit
          ? static_cast<unsigned long long>(std::numeric_limits<size_t>::max())
          : a == "-hermiteSegments" ? 1024ull : UINT32_MAX;
      if (!value || !std::isdigit(static_cast<unsigned char>(*value)) ||
          errno == ERANGE || !end || *end || !n || n > maximum) {
        std::cerr << "Invalid " << a << " (expected a positive count within range).\n";
        return false;
      }
      if (limit) *limit = static_cast<size_t>(n);
      if (a == "-gpuTriangleChunk") opt->gpu_triangle_chunk_explicit = true;
      if (a == "-hermiteSegments") opt->hermite_segments = static_cast<unsigned>(n);
      if (a == "-instChunkTris") opt->inst_chunk_tris = static_cast<uint32_t>(n);
      if (a == "-instBatchTris") opt->inst_batch_tris = static_cast<uint32_t>(n);
      continue;
    }
    if (a == "-ptexProbe" || a == "-vkDumpF32" || a == "-tempDirectory") {
      const char* value = need_value(a.c_str());
      if (!value || !*value) return false;
      if (a == "-ptexProbe") opt->ptex_probe = value;
      if (a == "-vkDumpF32") opt->vk_dump_f32 = value;
      if (a == "-tempDirectory") opt->temp_directory = value;
      continue;
    }
    if (a == "-forceVkrFallback") { opt->force_vkr_fallback = true; continue; }
    if (a == "-forceWide") { opt->force_wide = true; continue; }
    if (a == "-gpuNoDome") { opt->gpu_no_dome = true; continue; }
    if (a == "-hideDome" || a == "--hide-dome") { opt->hide_dome = true; continue; }
    if (a == "-noPtex") { opt->no_ptex = true; continue; }
    if (a == "-ptexMipLevels" || a == "--ptex-mip-levels") {
      const char *v = need_value(a.c_str());
      int parsed = 0;
      if (!v || !ParseIntStrict(v, &parsed) || parsed < 1 || parsed > 8) {
        std::cerr << "-ptexMipLevels requires an integer in [1, 8].\n";
        return false;
      }
      opt->ptex_mip_levels = static_cast<uint32_t>(parsed);
      continue;
    }
    if (a == "-coherentColors") { opt->coherent_colors = true; continue; }
    if (a == "-lightDoubleCount") { opt->light_double_count = true; continue; }
    if (a == "-noLightNee") { opt->light_nee = false; continue; }
    if (a == "-rtDebugAov") {
      const char* value = need_value(a.c_str());
      if (!value) return false;
      const char* names[] = {"off", "material", "uv", "opacity", "behind_material",
          "behind_depth", "", "emission", "lit_diffuse", "lit_spec", "route4",
          "route44", "route4_tex", "ptex", "base", "ptexmip",
          "ptexuvperpixel", "ptexrect", "normal", "normal_texture",
          "graph_normal", "base_normal", "material_terms", "roughness", "metallic",
          "coat_color", "coat_roughness"};
      bool found = false;
      for (uint32_t k = 0; k < sizeof(names) / sizeof(names[0]); ++k) {
        if (*names[k] && std::strcmp(value, names[k]) == 0) {
          opt->rt_debug_aov = k; found = true; break;
        }
      }
      if (!found) { std::cerr << "Invalid -rtDebugAov\n"; return false; }
      continue;
    }
    // NOTE: this ~90-branch else-if chain on CLI flag string `a` was
    // converted to standalone ifs -- same MSVC C1061 ("blocks nested too
    // deeply") risk class already fixed for the same reason elsewhere in
    // this codebase (crate-writer-values.cc, stage-converter.cc). OPT_MATCH
    // folds the "did anything match yet" guard into the condition itself
    // (mirroring TRY_PACK_META's style) so the final unknown-option/
    // positional-arg fallback below only fires when no flag matched --
    // exactly the original else-if chain's semantics -- without needing to
    // touch every branch body.
    bool opt_matched = false;
#define OPT_MATCH(cond) if (!opt_matched && (cond) && (opt_matched = true))
    OPT_MATCH(a == "-h" || a == "-help" || a == "--help") {
      PrintUsage(argv[0]);
      std::exit(EXIT_SUCCESS);
    }
    OPT_MATCH(a == "--mtlx") {
      const char *v = need_value(a.c_str());
      if (!v || !*v) return false;
      opt->mtlx_file = v;
    }
    OPT_MATCH(a == "--mtlx-material") {
      const char *v = need_value(a.c_str());
      if (!v || !*v) return false;
      opt->mtlx_material = v;
    }
    OPT_MATCH(a == "--verified-math") {
      opt->verified_math = true;
    }
    OPT_MATCH(a == "--energy-mode") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      if (std::string(v) == "reference") opt->energy_mode = 0;
      else if (std::string(v) == "conservative") opt->energy_mode = 1;
      else {
        std::cerr << "invalid --energy-mode: " << v << " (reference|conservative)\n";
        return false;
      }
    }
    OPT_MATCH(a == "--layering") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      if (std::string(v) == "physical") opt->layering_graph = false;
      else if (std::string(v) == "graph") opt->layering_graph = true;
      else {
        std::cerr << "invalid --layering: " << v << " (physical|graph)\n";
        return false;
      }
    }
    OPT_MATCH(a == "--mtlx-mipmaps") {
      opt->mtlx_mipmaps = true;
    }
    OPT_MATCH(a == "--volume-mtlx") {
      const char *v = need_value(a.c_str());
      if (!v || !*v) return false;
      opt->volume_mtlx_file = v;
    }
    OPT_MATCH(a == "--volume-render") {
      const char *v = need_value(a.c_str());
      if (v && !std::strcmp(v, "path")) opt->volume_render = Options::VolumeRender::Path;
      else if (v && !std::strcmp(v, "dense")) opt->volume_render = Options::VolumeRender::Dense;
      else { std::cerr << "--volume-render must be path or dense.\n"; return false; }
    }
    OPT_MATCH(a == "--volume-budget-mb" || a == "--volume-events") {
      const char *v = need_value(a.c_str());
      char *end = nullptr;
      const long n = v ? std::strtol(v, &end, 10) : 0;
      const bool events = a == "--volume-events";
      if (!v || end == v || *end || n < 1 || n > (events ? 256 : 1 << 20)) {
        std::cerr << a << (events ? " requires a number in [1, 256].\n" : " requires a size in MB.\n");
        return false;
      }
      (events ? opt->volume_max_events : opt->volume_budget_mb) = int(n);
    }
    OPT_MATCH(a == "--volume-lamp") {
      const char *v = need_value(a.c_str());
      if (!v || (std::string(v) != "0" && std::string(v) != "1")) {
        std::cerr << a << " requires 0 or 1.\n";
        return false;
      }
      opt->volume_lamp = *v == '1';
    }
    OPT_MATCH(a == "--volume-mtlx-look") {
      const char *v = need_value(a.c_str());
      if (!v || !*v) return false;
      opt->volume_mtlx_look = v;
    }
    OPT_MATCH(a == "-w" || a == "-width" || a == "--width") {
      const char *v = need_value(a.c_str());
      // Capped: the framebuffer is width*height*4 floats with no other guard, so
      // an absurd size is an OOM, not a render. 32k is far above real use.
      if (!v || !ParseIntStrict(v, &opt->width) || opt->width <= 0 ||
          opt->width > 32768) {
        std::cerr << "Invalid width (1..32768).\n";
        return false;
      }
      opt->width_explicit = true;
    }
    OPT_MATCH(a == "-height" || a == "--height") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->height) || opt->height <= 0 ||
          opt->height > 32768) {
        std::cerr << "Invalid height (1..32768).\n";
        return false;
      }
      opt->height_explicit = true;
    }
    OPT_MATCH(a == "-lookAt" || a == "--lookAt") {
      // -lookAt ex,ey,ez tx,ty,tz [ux,uy,uz]
      auto vec3 = [](const char *v, Vec3 *out) {
        float x = 0, y = 0, z = 0;
        char tail = 0;
        if (!v || std::sscanf(v, "%f,%f,%f%c", &x, &y, &z, &tail) != 3) return false;
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
        *out = Vec3{x, y, z};
        return true;
      };
      const char *e = need_value(a.c_str());
      const char *t = e ? need_value(a.c_str()) : nullptr;
      if (!vec3(e, &opt->look_eye) || !vec3(t, &opt->look_target)) {
        std::cerr << "-lookAt needs eye and target as x,y,z (and optionally up).\n";
        return false;
      }
      if (i + 1 < argc && vec3(argv[i + 1], &opt->look_up)) ++i;
      if (Length(Sub(opt->look_target, opt->look_eye)) <= 0.0f) {
        std::cerr << "-lookAt eye and target must differ.\n";
        return false;
      }
      opt->look_at = true;
    }
    OPT_MATCH(a == "-fov" || a == "--fov") {
      const char *v = need_value(a.c_str());
      double f = 0.0;
      if (!v || !ParseDoubleStrict(v, &f) || !(f > 0.0 && f < 180.0)) {
        std::cerr << "-fov must be a vertical angle in (0, 180) degrees.\n";
        return false;
      }
      opt->look_fov_deg = float(f);
    }
    OPT_MATCH(a == "-orthoHeight" || a == "--orthoHeight") {
      const char *v = need_value(a.c_str());
      double h = 0.0;
      if (!v || !ParseDoubleStrict(v, &h) || !(h > 0.0)) {
        std::cerr << "-orthoHeight must be a positive height in scene units.\n";
        return false;
      }
      opt->look_ortho_height = float(h);
    }
    OPT_MATCH(a == "-lensShift" || a == "--lensShift") {
      const char *v = need_value(a.c_str());
      float sx = 0.0f, sy = 0.0f;
      if (!v || std::sscanf(v, "%f,%f", &sx, &sy) != 2 || !std::isfinite(sx) ||
          !std::isfinite(sy)) {
        std::cerr << "-lensShift takes SX,SY (normalized filmback offsets).\n";
        return false;
      }
      opt->look_shift_x = sx;
      opt->look_shift_y = sy;
    }
    OPT_MATCH(a == "-camera" || a == "--camera") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      opt->camera = v;
      opt->camera_explicit = true;
    }
    OPT_MATCH(a == "--aov") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      const std::string name(v);
      if (name == "color") opt->aov = CaptureAov::Color;
      else if (name == "depth") opt->aov = CaptureAov::Depth;
      else if (name == "worldNormal") opt->aov = CaptureAov::WorldNormal;
      else if (name == "geometricNormal") opt->aov = CaptureAov::GeometricNormal;
      else if (name == "shadingNormal") { opt->aov = CaptureAov::ShadingNormal; opt->smooth = true; }
      else if (name == "eyeNormal" || name == "Neye") { opt->aov = CaptureAov::EyeNormal; opt->smooth = true; }
      else if (name == "primId") opt->aov = CaptureAov::PrimId;
      else if (name == "materialId") opt->aov = CaptureAov::MaterialId;
      else if (name.rfind("mtlxNode:", 0) == 0 && name.size() > 9) {
        opt->aov = CaptureAov::MaterialXNode;
        opt->mtlx_aov_node = name.substr(9);
      } else if (name == "mtlxDiffuseWeight")
        opt->aov = CaptureAov::MaterialXDiffuseWeight;
      else if (name == "mtlxSpecularWeight")
        opt->aov = CaptureAov::MaterialXSpecularWeight;
      else if (name == "mtlxCoatWeight")
        opt->aov = CaptureAov::MaterialXCoatWeight;
      else if (name == "mtlxTransmissionWeight")
        opt->aov = CaptureAov::MaterialXTransmissionWeight;
      else { std::cerr << "Unknown AOV: " << name << "\n"; return false; }
      opt->aov_explicit = true;
      opt->rt_preview = true;
    }
    OPT_MATCH(a == "--all-products") {
      opt->all_render_products = true;
      opt->rt_preview = true;
    }
    OPT_MATCH(a == "-renderSettings" || a == "--renderSettings") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      opt->render_settings = v;
    }
    OPT_MATCH(a == "-renderProduct" || a == "--renderProduct") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      opt->render_product = v;
    }
    OPT_MATCH(a == "-renderPass" || a == "--renderPass") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      opt->render_pass = v;
    }
    OPT_MATCH(a == "-assetBaseDir" || a == "--assetBaseDir") {
      const char *v = need_value(a.c_str());
      if (!v || !*v) {
        std::cerr << "Invalid assetBaseDir.\n";
        return false;
      }
      opt->asset_base_dir = v;
    }
    OPT_MATCH(a == "-fitScale" || a == "--fitScale") {
      const char *v = need_value(a.c_str());
      // std::stof threw (uncaught -> SIGABRT) on non-numeric/out-of-range input.
      float fs = 0.0f;
      if (!v || !ParseFloatStrict(v, &fs)) {
        std::cerr << "Invalid fitScale.\n";
        return false;
      }
      opt->fit_scale = std::max(0.05f, fs);
    }
    OPT_MATCH(a == "-viewDir" || a == "--viewDir") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseColor(v, &opt->view_dir) || Length(opt->view_dir) < 1.0e-6f) {
        std::cerr << "Invalid viewDir.\n";
        return false;
      }
      opt->has_view_dir = true;
    }
    OPT_MATCH(a == "-purpose" || a == "--purpose") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      uint32_t mask = 0;
      std::string s(v);
      size_t pos = 0;
      while (pos <= s.size()) {
        size_t comma = s.find(',', pos);
        std::string tok = s.substr(pos, comma == std::string::npos
                                            ? std::string::npos
                                            : comma - pos);
        if (tok == "default") {
          mask |= kPurposeDefaultBit;
        } else if (tok == "render") {
          mask |= kPurposeRenderBit;
        } else if (tok == "proxy") {
          mask |= kPurposeProxyBit;
        } else if (tok == "guide") {
          mask |= kPurposeGuideBit;
        } else if (!tok.empty()) {
          std::cerr << "Invalid purpose token: " << tok << "\n";
          return false;
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
      }
      opt->purpose_mask = mask;
      opt->purpose_explicit = true;
    }
    OPT_MATCH(a == "-showGuide" || a == "--showGuide") {
      opt->purpose_mask |= kPurposeGuideBit;
      opt->purpose_explicit = true;
    }
    OPT_MATCH(a == "-hideProxy" || a == "--hideProxy") {
      opt->purpose_mask &= ~kPurposeProxyBit;
      opt->purpose_explicit = true;
    }
    OPT_MATCH(a == "-hideRender" || a == "--hideRender") {
      opt->purpose_mask &= ~kPurposeRenderBit;
      opt->purpose_explicit = true;
    }
    OPT_MATCH(a == "-hideDefault" || a == "--hideDefault") {
      opt->purpose_mask &= ~kPurposeDefaultBit;
      opt->purpose_explicit = true;
    }
    OPT_MATCH(a == "-timecode" || a == "--timecode") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseDoubleStrict(v, &opt->timecode)) {
        std::cerr << "Invalid timecode.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-samples" || a == "--samples") {
      const char *v = need_value(a.c_str());
      // Capped: samples multiplies the whole render time with no other guard.
      if (!v || !ParseIntStrict(v, &opt->samples) || opt->samples <= 0 ||
          opt->samples > 65536) {
        std::cerr << "Invalid samples (1..65536).\n";
        return false;
      }
    }
    OPT_MATCH(a == "-bg" || a == "--bg") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseColor(v, &opt->bg)) {
        std::cerr << "Invalid background color. Expected r,g,b.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-ambient" || a == "--ambient") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseFloatStrict(v, &opt->ambient) || opt->ambient < 0.0f) {
        std::cerr << "Invalid ambient value.\n";
        return false;
      }
      opt->ambient_explicit = true;
    }
    OPT_MATCH(a == "-diagnosticEmission" || a == "--diagnostic-emission") {
      opt->diagnostic_emission = true;
    }
    OPT_MATCH(a == "-diagnosticMaterial" || a == "--diagnostic-material") {
      const char* value = need_value(a.c_str());
      if (!value) return false;
      const std::string name(value);
      if (name == "roughness")
        opt->diagnostic_material = MaterialDiagnostic::Roughness;
      else if (name == "metallic")
        opt->diagnostic_material = MaterialDiagnostic::Metallic;
      else {
        std::cerr << "Material diagnostic must be roughness or metallic.\n";
        return false;
      }
      opt->diagnostic_emission = true;
    }
    OPT_MATCH(a == "-smooth" || a == "--smooth") {
      opt->smooth = true;
    }
    OPT_MATCH(a == "-flat" || a == "--flat") {
      opt->smooth = false;
    }
    OPT_MATCH(a == "-volumeLevelSet" || a == "--volume-level-set") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      if (std::string(v) == "surface") {
        opt->volume_level_set = Options::VolumeLevelSet::Surface;
      } else if (std::string(v) == "fog") {
        opt->volume_level_set = Options::VolumeLevelSet::Fog;
      } else {
        std::cerr << "-volumeLevelSet must be surface or fog.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-ibl" || a == "--ibl") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      if (std::string(v) == "default") {
        opt->ibl_envmap = false;
      } else if (std::string(v) == "envmap") {
        opt->ibl_envmap = true;
      } else {
        std::cerr << "-ibl must be default or envmap.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-noDisplace" || a == "--noDisplace") {
      opt->displace = false;
    }
    OPT_MATCH(a == "-texMaxSize" || a == "--texMaxSize") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->texture_max_size) ||
          opt->texture_max_size < 0) {
        std::cerr << "Invalid texture max size.\n";
        return false;
      }
      opt->texture_max_size_explicit = true;
    }
    OPT_MATCH(a == "-texBudgetMb" || a == "--texBudgetMb") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->texture_budget_mb) ||
          opt->texture_budget_mb < 0) {
        std::cerr << "Invalid texture budget.\n";
        return false;
      }
      opt->texture_budget_explicit = true;
    }
    OPT_MATCH(a == "-texCompress" || a == "--texCompress") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      std::string mode(v);
      if (mode == "off") {
        opt->texture_compress = Options::TextureCompress::Off;
      } else if (mode == "bc") {
        opt->texture_compress = Options::TextureCompress::BCn;
      } else {
        std::cerr << "Invalid texture compression mode.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-udim" || a == "--udim") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      std::string mode(v);
      if (mode == "sparse") {
        opt->udim_mode = Options::UdimMode::Sparse;
      } else if (mode == "atlas") {
        opt->udim_mode = Options::UdimMode::Atlas;
      } else {
        std::cerr << "Invalid UDIM mode.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-displaceScale" || a == "--displaceScale") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseFloatStrict(v, &opt->displace_scale)) {
        std::cerr << "Invalid -displaceScale value.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-noShadows" || a == "--noShadows") {
      opt->shadows = false;
    }
    OPT_MATCH(a == "-rtPreview" || a == "--rtPreview" ||
               a == "-mmapRt" || a == "--mmapRt") {
      opt->rt_preview = true;
      opt->direct_prims = false;
      opt->backend_explicit = true;
    }
    OPT_MATCH(a == "-legacyLoad" || a == "--legacyLoad") {
      std::cerr << "WARN: -legacyLoad was removed; every input uses the core loader.\n";
    }
    OPT_MATCH(a == "-materialResolver" || a == "--materialResolver") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      std::string mode = v;
      if (mode == "legacy") {
        opt->material_resolver = Options::MaterialResolver::Legacy;
      } else if (mode == "tydra") {
        opt->material_resolver = Options::MaterialResolver::Tydra;
      } else if (mode == "tydra-next") {  // deprecated alias
        std::cerr << "WARN: -materialResolver tydra-next is deprecated; use tydra.\n";
        opt->material_resolver = Options::MaterialResolver::Tydra;
      } else if (mode == "compare") {
        opt->material_resolver = Options::MaterialResolver::Compare;
      } else {
        std::cerr << "Invalid material resolver. Expected legacy, tydra, or compare.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-materialShading" || a == "--materialShading") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      std::string mode = v;
      opt->material_shading_explicit = true;
      if (mode == "legacy") {
        opt->material_shading = Options::MaterialShading::Legacy;
      } else if (mode == "lightrt-bsdf") {
        opt->material_shading = Options::MaterialShading::LightRtBsdf;
      } else {
        std::cerr << "Invalid material shading. Expected legacy or lightrt-bsdf.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-progress" || a == "--progress") {
      opt->progress = true;
    }
    OPT_MATCH(a == "-quality" || a == "--quality") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      std::string q = v;
      if (q == "fast") {
        opt->quality = LRT_TRI_BUILD_FAST;
      } else if (q == "default") {
        opt->quality = LRT_TRI_BUILD_DEFAULT;
      } else if (q == "hq") {
        opt->quality = LRT_TRI_BUILD_HQ;
      } else {
        std::cerr << "Invalid quality. Expected fast, default, or hq.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-threads" || a == "--threads") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->threads) || opt->threads < 0) {
        std::cerr << "Invalid thread count.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-maxMem" || a == "--maxMem") {
      const char *v = need_value(a.c_str());
      double g = 0.0;
      if (!v || !ParseDoubleStrict(v, &g) || g < 0.0) {
        std::cerr << "Invalid -maxMem (expected GiB, e.g. -maxMem 24).\n";
        return false;
      }
      opt->max_mem_gib = g;
      opt->max_mem_explicit = true;
    }
    OPT_MATCH(a == "-maxArrayElements") {
      const char *v = need_value(a.c_str());
      char *end = nullptr;
      errno = 0;
      const unsigned long long count = v ? std::strtoull(v, &end, 10) : 0;
      // strtoull spans all size_t values on 64-bit hosts. Only narrower
      // targets need a separate range check before using the count as a size.
#if SIZE_MAX < ULLONG_MAX
      const bool count_too_large = count > std::numeric_limits<size_t>::max();
#else
      const bool count_too_large = false;
#endif
      if (!v || !std::isdigit(static_cast<unsigned char>(*v)) ||
          errno == ERANGE || !end || *end || !count || count_too_large) {
        std::cerr << "Invalid -maxArrayElements (expected a positive element count).\n";
        return false;
      }
      opt->max_array_elements = count;
    }
    OPT_MATCH(a == "-lodStream" || a == "--lodStream") {
      opt->lod_stream = true;
      opt->lod_stream_explicit = true;
    }
    OPT_MATCH(a == "-maxVram" || a == "--maxVram") {
      const char *v = need_value(a.c_str());
      double g = 0.0;
      if (!v || !ParseDoubleStrict(v, &g) || g < 0.0) {
        std::cerr << "Invalid -maxVram (expected GiB, e.g. -maxVram 8).\n";
        return false;
      }
      opt->max_vram_gib = g;
      opt->max_vram_explicit = true;
    }
    OPT_MATCH(a == "-rtLod" || a == "--rtLod") {
      opt->rt_lod = true;
      opt->rt_lod_explicit = true;
    }
    OPT_MATCH(a == "-rtLodNoProxy" || a == "--rtLodNoProxy") {
      opt->rt_lod_proxy = false;
    }
    OPT_MATCH(a == "-rtLodFrustumCull" || a == "--rtLodFrustumCull") {
      opt->rt_lod_frustum_cull = true;
    }
    OPT_MATCH(a == "-curveSegments") {
      const char* v = need_value(a.c_str());
      if (!v) return false;
      int segments = 0;
      if (!ParseIntStrict(v, &segments) || segments < 1 || segments > 64) {
        std::cerr << "Invalid -curveSegments (expected 1..64).\n";
        return false;
      }
      opt->curve_segments = uint32_t(segments);
      continue;
    }
    OPT_MATCH(a == "-rtLodFullPx" || a == "--rtLodFullPx") {
      const char *v = need_value(a.c_str());
      char *end = nullptr;
      double g = v ? std::strtod(v, &end) : 0.0;
      if (!v || end == v || g <= 0.0) {
        std::cerr << "Invalid -rtLodFullPx (expected pixels > 0).\n";
        return false;
      }
      opt->rt_lod_full_px = float(g);
      opt->rt_lod_full_px_explicit = true;
    }
    OPT_MATCH(a == "-rtLodCullPx" || a == "--rtLodCullPx") {
      const char *v = need_value(a.c_str());
      char *end = nullptr;
      double g = v ? std::strtod(v, &end) : 0.0;
      if (!v || end == v || g < 0.0) {
        std::cerr << "Invalid -rtLodCullPx (expected pixels >= 0).\n";
        return false;
      }
      opt->rt_lod_cull_px = float(g);
      opt->rt_lod_cull_px_explicit = true;
    }
    OPT_MATCH(a == "-lodDistrictMem" || a == "--lodDistrictMem") {
      const char *v = need_value(a.c_str());
      char *end = nullptr;
      double g = v ? std::strtod(v, &end) : 0.0;
      if (!v || end == v || g <= 0.0) {
        std::cerr << "Invalid -lodDistrictMem (expected GiB > 0).\n";
        return false;
      }
      opt->lod_district_mem_gib = g;
    }
    OPT_MATCH(a == "-lodDistrictVram" || a == "--lodDistrictVram") {
      const char *v = need_value(a.c_str());
      char *end = nullptr;
      double g = v ? std::strtod(v, &end) : 0.0;
      if (!v || end == v || g <= 0.0) {
        std::cerr << "Invalid -lodDistrictVram (expected GiB > 0).\n";
        return false;
      }
      opt->lod_district_vram_gib = g;
    }
    OPT_MATCH(a == "-lodMinVerts" || a == "--lodMinVerts") {
      const char *v = need_value(a.c_str());
      char *end = nullptr;
      double g = v ? std::strtod(v, &end) : 0.0;
      if (!v || end == v || g < 0.0) {
        std::cerr << "Invalid -lodMinVerts (expected a count >= 0).\n";
        return false;
      }
      opt->lod_min_verts = g;
    }
    OPT_MATCH(a == "-lodMaxVerts" || a == "--lodMaxVerts") {
      const char *v = need_value(a.c_str());
      char *end = nullptr;
      double g = v ? std::strtod(v, &end) : 0.0;
      if (!v || end == v || g < 0.0) {
        std::cerr << "Invalid -lodMaxVerts (expected a count >= 0).\n";
        return false;
      }
      opt->lod_max_verts = g;
    }
    OPT_MATCH(a == "-lodContainer" || a == "--lodContainer") {
      const char *v = need_value(a.c_str());
      if (!v) {
        std::cerr << "Invalid -lodContainer (expected a prim name).\n";
        return false;
      }
      opt->lod_container = v;
    }
    OPT_MATCH(a == "-env" || a == "--env") {
      const char *v = need_value(a.c_str());
      if (!v) {
        std::cerr << "Invalid -env (expected an environment-map path).\n";
        return false;
      }
      opt->env_file = v;
    }
    OPT_MATCH(a == "-subdiv" || a == "--subdiv" ||
               a == "-subdivLevel" || a == "--subdivLevel" ||
               a == "-subdivisionLevel" || a == "--subdivisionLevel") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->subdivision_level) ||
          opt->subdivision_level < 0 ||
          opt->subdivision_level > lightusd::tsd::kMaxLevel) {
        std::cerr << "Invalid subdivision level. Expected 0.."
                  << lightusd::tsd::kMaxLevel << ".\n";
        return false;
      }
    }
    OPT_MATCH(a == "-curveFilter" || a == "--curve-filter") {
      opt->curve_filter = true;
    }
    OPT_MATCH(a == "-ribbonMode" || a == "--ribbon-mode") {
      const char *v = need_value(a.c_str());
      const std::string mode = v ? v : "";
      if (mode == "quad") {
        opt->ribbon_mode = RibbonMode::Quad;
      } else if (mode == "cubic") {
        opt->ribbon_mode = RibbonMode::Cubic;
      } else if (mode == "flat") {
        opt->ribbon_mode = RibbonMode::Flat;
      } else {
        std::cerr << "Invalid -ribbonMode. Expected quad|cubic|flat.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-subd" || a == "--subd") {
      const char *v = need_value(a.c_str());
      const std::string mode = v ? v : "";
      if (mode == "direct") {
        opt->subd_direct = true;
      } else if (mode == "tessellate") {
        opt->subd_direct = false;
      } else {
        std::cerr << "Invalid -subd. Expected direct|tessellate.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-subdIsolation" || a == "--subd-isolation") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->subd_isolation) ||
          opt->subd_isolation < 1 || opt->subd_isolation > 8) {
        std::cerr << "Invalid -subdIsolation. Expected 1..8.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-subdCreaseIsolation" || a == "--subd-crease-isolation") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->subd_crease_isolation) ||
          opt->subd_crease_isolation < 0 || opt->subd_crease_isolation > 8) {
        std::cerr << "Invalid -subdCreaseIsolation. Expected 0..8.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-complexity" || a == "--complexity") {
      // OpenUSD usdrecord refinement presets -> subdivision level
      // (low=1.0, medium=1.1, high=1.2, veryhigh=1.3 -> refine 0/1/2/3).
      const char *v = need_value(a.c_str());
      const std::string s = v ? v : "";
      if (s == "low") {
        opt->subdivision_level = 0;
      } else if (s == "medium") {
        opt->subdivision_level = 1;
      } else if (s == "high") {
        opt->subdivision_level = 2;
      } else if (s == "veryhigh") {
        opt->subdivision_level = 3;
      } else {
        std::cerr << "Invalid -complexity. Expected low|medium|high|veryhigh.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-openusdSphere" || a == "--openusd-sphere") {
      opt->openusd_sphere = true;
    }
    OPT_MATCH(a == "-openusdPrimitives" || a == "--openusd-primitives") {
      opt->openusd_primitive_tessellation = true;
    }
    OPT_MATCH(a == "-sphereSubdivisions" || a == "--sphere-subdivisions" ||
              a == "-sphereLevel" || a == "--sphere-level") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->sphere_subdivisions) ||
          opt->sphere_subdivisions < 0 || opt->sphere_subdivisions > 6) {
        std::cerr << "Invalid sphere subdivision level. Expected 0..6.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-gsplatMotionSteps" || a == "--gsplat-motion-steps") {
      const char *v = need_value(a.c_str());
      int n = 0;
      if (!v || !ParseIntStrict(v, &n) || n < 1 || n > 64) {
        std::cerr << "--gsplat-motion-steps expects 1..64.\n";
        return false;
      }
      opt->gsplat_motion_steps = n;
    }
    OPT_MATCH(a == "-gsplatKernel" || a == "--gsplat-kernel") {
      const char *v = need_value(a.c_str());
      const std::string k = v ? v : "";
      if (k == "cycles") opt->gsplat_cycles = true;
      else if (k == "disc") opt->gsplat_cycles = false;
      else {
        std::cerr << "Invalid --gsplat-kernel. Expected disc|cycles.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-gsplatColorspace" || a == "--gsplat-colorspace") {
      const char *v = need_value(a.c_str());
      const std::string k = v ? v : "";
      if (k == "srgb") opt->gsplat_srgb = true;
      else if (k == "linear") opt->gsplat_srgb = false;
      else {
        std::cerr << "Invalid --gsplat-colorspace. Expected linear|srgb.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-autoframe" || a == "--autoframe") {
      opt->autoframe = true;
    }
    OPT_MATCH(a == "-mask" || a == "--mask") {
      const char *v = need_value(a.c_str());
      if (!v) {
        std::cerr << "-mask requires PRIMPATH[,PRIMPATH...].\n";
        return false;
      }
      // Comma- and/or space-separated absolute prim paths.
      std::string s = v;
      for (char &ch : s) {
        if (ch == ',') ch = ' ';
      }
      std::istringstream iss(s);
      std::string p;
      while (iss >> p) {
        if (!p.empty()) opt->mask.push_back(p);
      }
    }
    OPT_MATCH(a == "-frames" || a == "--frames" || a == "-f") {
      const char *v = need_value(a.c_str());
      if (!v) {
        std::cerr << "-frames requires a FRAMESPEC.\n";
        return false;
      }
      opt->frames = v;
    }
    OPT_MATCH(a == "-defaultTime" || a == "--defaultTime") {
      opt->default_time = true;
    }
    OPT_MATCH(a == "-variant" || a == "--variant") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      std::string s = v;
      size_t eq = s.find('=');
      if (eq == std::string::npos || eq == 0 || eq + 1 >= s.size()) {
        std::cerr << "Invalid --variant. Expected SET=SELECTION (e.g. "
                     "--variant districtLod=full).\n";
        return false;
      }
      opt->variant_overrides[s.substr(0, eq)] = s.substr(eq + 1);
    }
    OPT_MATCH(a == "-memProfile" || a == "--memProfile") {
      const char *v = need_value(a.c_str());
      const std::string p = v ? v : "";
      using P = Options::MemProfile;
      if (p == "speed") opt->mem_profile = P::Speed;
      else if (p == "balanced") opt->mem_profile = P::Balanced;
      else if (p == "compact") opt->mem_profile = P::Compact;
      else if (p == "auto") opt->mem_profile = P::Auto;
      else {
        std::cerr << "-memProfile must be speed, balanced, compact, or auto.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-largeSceneProfile" || a == "--largeSceneProfile" ||
               a == "-large-scene-profile" || a == "--large-scene-profile") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseLargeSceneProfile(v, &opt->large_scene_profile)) {
        std::cerr << "-largeSceneProfile must be off, auto, caldera, island, or alab.\n";
        return false;
      }
    }
    OPT_MATCH(a.rfind("--largeSceneProfile=", 0) == 0) {
      if (!ParseLargeSceneProfile(a.substr(20), &opt->large_scene_profile)) {
        std::cerr << "-largeSceneProfile must be off, auto, caldera, island, or alab.\n";
        return false;
      }
    }
    OPT_MATCH(a.rfind("--large-scene-profile=", 0) == 0) {
      if (!ParseLargeSceneProfile(a.substr(22), &opt->large_scene_profile)) {
        std::cerr << "-largeSceneProfile must be off, auto, caldera, island, or alab.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-vk" || a == "--vk") {
      opt->vulkan = true;
      opt->backend_explicit = true;
    }
    OPT_MATCH(a == "-vkRaster" || a == "--vk-raster") {
#ifndef HAVE_SHARED_VK_RASTER
      std::cerr << "Vulkan raster was not built. Enable the Vulkan lusdview target.\n";
      return false;
#else
      opt->vulkan = true;
      opt->vulkan_raster = true;
      opt->backend_explicit = true;
#endif
    }
    OPT_MATCH(a == "--raster-transmission") {
      const char* value = need_value(a.c_str());
      if (!value || (std::strcmp(value, "native") != 0 &&
                     std::strcmp(value, "storm-opacity") != 0)) {
        std::cerr << "--raster-transmission must be native or storm-opacity.\n";
        return false;
      }
      opt->raster_transmission_explicit = true;
      opt->raster_storm_opacity = std::strcmp(value, "storm-opacity") == 0;
    }
    OPT_MATCH(a == "-rasterTransparency" || a == "--raster-transparency") {
      const char *value = need_value(a.c_str());
      if (!value || (std::strcmp(value, "sorted") != 0 &&
                     std::strcmp(value, "weighted") != 0)) {
        std::cerr << "-rasterTransparency must be sorted or weighted.\n";
        return false;
      }
      opt->raster_weighted_transparency = std::strcmp(value, "weighted") == 0;
      opt->raster_transparency_explicit = true;
    }
    OPT_MATCH(a == "-metal" || a == "--metal") {
#ifndef HAVE_SHARED_METAL_RASTER
      std::cerr << "Metal raster was not built. Enable LIGHTUSD_WITH_METAL_RASTER on macOS.\n";
      return false;
#else
      opt->metal_raster = true;
      opt->backend_explicit = true;
#endif
    }
    OPT_MATCH(a == "-distantSolidAngle" || a == "--distantSolidAngle") {
      opt->distant_solid_angle = true;
    }
    OPT_MATCH(a == "-distantScale" || a == "--distantScale") {
      const char *v = need_value(a.c_str());
      double parsed = 0.0;
      if (!v || !ParseDoubleStrict(v, &parsed) || !std::isfinite(parsed) ||
          parsed < 0.0 || parsed > 1000.0) {
        std::cerr << "--distantScale requires a number in [0, 1000].\n";
        return false;
      }
      opt->distant_scale = static_cast<float>(parsed);
    }
    OPT_MATCH(a == "-noLightShadows" || a == "--noLightShadows") {
      opt->no_light_shadows = true;
    }
    OPT_MATCH(a == "-referenceCameraLightAdd" ||
              a == "--referenceCameraLightAdd") {
      opt->reference_camera_light_add = true;
    }
    OPT_MATCH(a == "-referenceCameraLight" ||
              a == "--referenceCameraLight") {
      opt->reference_camera_light = true;
      continue;
    }
    OPT_MATCH(a == "-usdrecordSidedness" || a == "--usdrecordSidedness") {
      opt->usdrecord_sidedness = true;
      continue;
    }
    OPT_MATCH(a == "-transparentBackground" || a == "--transparentBackground") {
      opt->transparent_background = true;
      continue;
    }
    OPT_MATCH(a == "-usdrecordNormals" || a == "--usdrecordNormals") {
      opt->usdrecord_normals = true;
      continue;
    }
    OPT_MATCH(a == "-usdrecordLook" || a == "--usdrecordLook") {
      // Everything that makes a CPU preview render match usdrecord's image.
      opt->usdrecord_sidedness = true;
      opt->usdrecord_normals = true;
      opt->srgb_display_transform = true;
      opt->transparent_background = true;
      opt->usdrecord_look = true;
      if (opt->msaa == 0) { opt->msaa = 4; opt->msaa_from_usdrecord_look = true; }
      // Storm lights UsdPreviewSurface with its analytic lobes, scales
      // unnormalized DistantLights by the cone solid angle, and casts no
      // shadows by default.
      if (!opt->material_shading_explicit)
        opt->material_shading = Options::MaterialShading::LightRtBsdf;
      opt->distant_solid_angle = true;
      opt->no_light_shadows = true;
      // Storm's UsdPreviewSurface has no ambient term (the fallback material's
      // FrameRecorder constant is modelled separately).
      if (!opt->ambient_explicit) opt->ambient = 0.0f;
      // Storm's depth AOV is OpenGL window depth.
      if (!opt->aov_depth_mode_explicit)
        opt->aov_depth_mode = Options::AovDepthMode::Window;
      continue;
    }
    OPT_MATCH(a == "-disableCameraLight" || a == "--disableCameraLight") {
      opt->disable_camera_light = true;
      continue;
    }
    OPT_MATCH(a == "-enableDomeLightVisibility" || a == "--enableDomeLightVisibility") {
      opt->dome_light_visible = true;
      continue;
    }
    OPT_MATCH(a == "-aovDepthMode" || a == "--aov-depth-mode") {
      const char *v = need_value(a.c_str());
      const std::string m = v ? v : "";
      if (m == "distance") opt->aov_depth_mode = Options::AovDepthMode::Distance;
      else if (m == "eyeZ") opt->aov_depth_mode = Options::AovDepthMode::EyeZ;
      else if (m == "window") opt->aov_depth_mode = Options::AovDepthMode::Window;
      else {
        std::cerr << "-aovDepthMode must be distance, eyeZ, or window.\n";
        return false;
      }
      opt->aov_depth_mode_explicit = true;
      continue;
    }
    OPT_MATCH(a == "-msaa" || a == "--msaa") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->msaa) || opt->msaa < 1 || opt->msaa > 64) {
        std::cerr << "-msaa requires a sample count in [1, 64].\n";
        return false;
      }
      opt->msaa_from_usdrecord_look = false;
      continue;
    }
    OPT_MATCH(a == "-msaaPerPrimitive" || a == "--msaaPerPrimitive") {
      opt->msaa_per_primitive = true;
      opt->msaa_per_primitive_explicit = true;
      continue;
    }
    OPT_MATCH(a == "-msaaPerMesh" || a == "--msaaPerMesh") {
      opt->msaa_per_primitive = false;
      opt->msaa_per_primitive_explicit = true;
      continue;
    }
    OPT_MATCH(a == "-vkr" || a == "--vkr") {
      opt->vulkan = true;
      opt->vulkan_rt = true;
      opt->backend_explicit = true;
    }
    OPT_MATCH(a == "-vkDevice" || a == "--vk-device") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->vulkan_device) ||
          opt->vulkan_device < 0) {
        std::cerr << "-vkDevice must be a non-negative physical-device index.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-vkInstanced" || a == "--vkInstanced" || a == "-vkInstancedStream") {
      opt->vulkan = true;
      opt->vulkan_rt = true;
      opt->vulkan_instanced = true;
      opt->vulkan_instanced_stream = a == "-vkInstancedStream";
      opt->backend_explicit = true;
    }
    OPT_MATCH(a == "-gpuShade" || a == "--gpuShade") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      std::string mode = v;
      if (mode == "cpu") {
        opt->gpu_shade = Options::GpuShadeMode::Cpu;
      } else if (mode == "preview") {
        opt->gpu_shade = Options::GpuShadeMode::Preview;
      } else {
        std::cerr << "-gpuShade must be cpu or preview.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-d3d" || a == "--d3d" || a == "-dx" || a == "--dx" ||
              a == "-d3d11" || a == "--d3d11") {
      opt->use_d3d = true;
      opt->d3d_version = 11;
      opt->backend_explicit = true;
    }
    OPT_MATCH(a == "-d3d12" || a == "--d3d12") {
      opt->use_d3d = true;
      opt->d3d_version = 12;
      opt->backend_explicit = true;
    }
    OPT_MATCH(a == "-hip" || a == "--hip") {
      opt->hip = true;
      opt->backend_explicit = true;
    }
    OPT_MATCH(a == "-cuda" || a == "--cuda") {
      opt->cuda = true;
      opt->backend_explicit = true;
    }
    OPT_MATCH(a == "-displayTransform" || a == "--displayTransform") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      const std::string mode = v;
      if (mode == "srgb") opt->srgb_display_transform = true;
      else if (mode == "filmic") opt->srgb_display_transform = false;
      else {
        std::cerr << "--displayTransform must be srgb or filmic.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-exposure" || a == "--exposure") {
      const char *v = need_value(a.c_str());
      double parsed = 0.0;
      if (!v || !ParseDoubleStrict(v, &parsed) || !std::isfinite(parsed) ||
          parsed < -8.0 || parsed > 8.0) {
        std::cerr << "--exposure requires a number in [-8, 8].\n";
        return false;
      }
      opt->exposure = static_cast<float>(parsed);
      opt->exposure_explicit = true;
    }
    OPT_MATCH(a == "--cpu-subsurface") {
      const char *v = need_value(a.c_str());
      if (!v || (std::string(v) != "surface" && std::string(v) != "random-walk")) {
        std::cerr << "--cpu-subsurface must be surface or random-walk.\n";
        return false;
      }
      opt->cpu_subsurface_random_walk = std::string(v) == "random-walk";
    }
    OPT_MATCH(a == "-path-trace" || a == "--path-trace") {
      opt->path_trace = true;
    }
    OPT_MATCH(a == "--linear-output") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      opt->linear_output = v;
    }
    OPT_MATCH(a == "-pt-quality" || a == "--pt-quality") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      const std::string quality = v;
      if (quality == "interactive") {
        opt->path_trace_quality = Options::PathTraceQuality::Interactive;
      } else if (quality == "final") {
        opt->path_trace_quality = Options::PathTraceQuality::Final;
      } else {
        std::cerr << "--pt-quality must be interactive or final.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-pt-samples" || a == "--pt-samples" ||
              a == "-pt-max-depth" || a == "--pt-max-depth" ||
              a == "-pt-rr-depth" || a == "--pt-rr-depth" ||
              a == "-pt-seed" || a == "--pt-seed") {
      const std::string option = a;
      const char *v = need_value(a.c_str());
      int parsed = 0;
      if (!v || !ParseIntStrict(v, &parsed) || parsed < 0 ||
          parsed > 1000000) {
        std::cerr << option << " requires an integer in [0, 1000000].\n";
        return false;
      }
      if (option.find("samples") != std::string::npos)
        opt->path_trace_samples = static_cast<uint32_t>(parsed);
      else if (option.find("max-depth") != std::string::npos)
        opt->path_trace_max_depth = static_cast<uint32_t>(parsed);
      else if (option.find("rr-depth") != std::string::npos)
        opt->path_trace_rr_depth = static_cast<uint32_t>(parsed);
      else
        opt->path_trace_seed = static_cast<uint32_t>(parsed);
    }
    OPT_MATCH(a == "-pt-opacity" || a == "--pt-opacity") {
      const char *v = need_value(a.c_str());
      if (!v) return false;
      const std::string mode = v;
      if (mode != "blend" && mode != "glass") {
        std::cerr << "--pt-opacity must be blend or glass.\n";
        return false;
      }
      opt->path_trace_preview_glass = mode == "glass";
    }
    OPT_MATCH(a == "-pt-variance" || a == "--pt-variance") {
      const char *v = need_value(a.c_str());
      float parsed = 0.0f;
      if (!v || !ParseFloatStrict(v, &parsed) || parsed < 0.0f) {
        std::cerr << "--pt-variance requires a non-negative number.\n";
        return false;
      }
      opt->path_trace_variance = parsed;
    }
    OPT_MATCH(a == "-js" || a == "--js") {
      const char *v = need_value(a.c_str());
      if (!v) {
        std::cerr << "-js requires a script file path.\n";
        return false;
      }
      opt->js_script = v;
      opt->rt_preview = true;
      opt->direct_prims = false;
    }
    OPT_MATCH(a == "-mcp" || a == "--mcp") {
      opt->mcp = true;
      opt->rt_preview = true;
      opt->direct_prims = false;
    }
    OPT_MATCH(a == "-mcpHttp" || a == "--mcpHttp") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->mcp_http) || opt->mcp_http <= 0 ||
          opt->mcp_http > 65535) {
        std::cerr << "-mcpHttp requires a port in 1..65535.\n";
        return false;
      }
      opt->mcp = true;
      opt->rt_preview = true;
      opt->direct_prims = false;
    }
    OPT_MATCH(a == "-streamHttp" || a == "--streamHttp") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->stream_http) ||
          opt->stream_http <= 0 || opt->stream_http > 65535) {
        std::cerr << "-streamHttp requires a port (1-65535).\n";
        return false;
      }
      opt->rt_preview = true;
      opt->direct_prims = false;
    }
    OPT_MATCH(a == "-streamCodec" || a == "--streamCodec") {
      const char *v = need_value(a.c_str());
      if (!v) {
        std::cerr << "-streamCodec requires png|qoi.\n";
        return false;
      }
      opt->stream_codec = v;
    }
    OPT_MATCH(a == "-streamMotionRes" || a == "--streamMotionRes") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->stream_motion_res) ||
          opt->stream_motion_res <= 0) {
        std::cerr << "-streamMotionRes requires a positive pixel size.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-streamMotionQuality" || a == "--streamMotionQuality") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->stream_motion_quality) ||
          opt->stream_motion_quality < 1 || opt->stream_motion_quality > 100) {
        std::cerr << "-streamMotionQuality requires 1-100.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-streamIdleMs" || a == "--streamIdleMs") {
      const char *v = need_value(a.c_str());
      if (!v || !ParseIntStrict(v, &opt->stream_idle_ms) ||
          opt->stream_idle_ms < 0) {
        std::cerr << "-streamIdleMs requires a non-negative millisecond value.\n";
        return false;
      }
    }
    OPT_MATCH(a == "-noDirectPrims" || a == "--noDirectPrims") {
      opt->direct_prims = false;
    }
    OPT_MATCH(a == "-stats" || a == "--stats") {
      opt->stats = true;
    }
    OPT_MATCH(a == "-noar" || a == "--noar") {
      opt->no_assetresolver = true;
    }
#undef OPT_MATCH
    if (!opt_matched) {
      if (!a.empty() && a[0] == '-') {
        std::cerr << "Unknown option: " << a << "\n";
        return false;
      } else {
        positional.push_back(a);
      }
    }
  }
  // -js / -mcp drive output paths from the script / MCP calls, so only the
  // input is required there; an output positional is optional.
  const bool output_optional =
      opt->mcp || !opt->js_script.empty() || opt->stream_http > 0;
  if (opt->verified_math && opt->mtlx_file.empty()) {
    std::cerr << "--verified-math requires the CPU --mtlx graph evaluator.\n";
    return false;
  }
  if (opt->mtlx_file.empty() && !opt->mtlx_material.empty()) {
    std::cerr << "--mtlx-material requires --mtlx.\n";
    return false;
  }
  if (opt->mtlx_file.empty() && opt->mtlx_mipmaps) {
    std::cerr << "--mtlx-mipmaps requires --mtlx.\n";
    return false;
  }
  if (opt->volume_mtlx_file.empty() != opt->volume_mtlx_look.empty()) {
    std::cerr << "--volume-mtlx and --volume-mtlx-look must be used together.\n";
    return false;
  }
  if (!opt->volume_mtlx_file.empty() &&
      (opt->vulkan || opt->vulkan_rt || opt->vulkan_instanced ||
       opt->use_d3d || opt->hip || (opt->cuda && !opt->TraceVolumes()))) {
    std::cerr << "MaterialX volume looks need the CPU renderer, or -cuda with --path-trace.\n";
    return false;
  }
  if (opt->volume_render == Options::VolumeRender::Path) {
    if (opt->vulkan || opt->vulkan_rt || opt->vulkan_instanced || opt->use_d3d || opt->hip ||
        opt->metal_raster || (opt->cuda && !opt->path_trace)) {
      std::cerr << "--volume-render path needs the CPU renderer, or -cuda with --path-trace.\n";
      return false;
    }
    if (opt->msaa > 0 || opt->aov != CaptureAov::Color || !opt->mtlx_file.empty()) {
      std::cerr << "--volume-render path needs a USD color render without -msaa.\n";
      return false;
    }
    // Surfaces must see the same light as the volumes: a normalized BSDF and
    // no ad-hoc ambient term, as with --gsplat-kernel cycles.
    if (!opt->cuda) {
      if (!opt->material_shading_explicit)
        opt->material_shading = Options::MaterialShading::LightRtBsdf;
      if (!opt->ambient_explicit) opt->ambient = 0.0f;
    }
  }
  if (!opt->volume_mtlx_file.empty() &&
      (!opt->mtlx_file.empty() || opt->diagnostic_emission || opt->aov != CaptureAov::Color)) {
    std::cerr << "MaterialX volume looks require a USD color render.\n";
    return false;
  }
  if (!opt->mtlx_file.empty()) {
    if (positional.size() != 1 || output_optional) {
      PrintUsage(argv[0]);
      return false;
    }
    opt->input = opt->mtlx_file;
    opt->output = positional[0];
  } else if ((positional.empty() && !opt->mcp) || positional.size() > 2 ||
             (!output_optional && positional.size() != 2)) {
    PrintUsage(argv[0]);
    return false;
  }
  if (!opt->mtlx_file.empty() &&
      (opt->vulkan || opt->vulkan_rt || opt->vulkan_instanced || opt->use_d3d ||
       opt->metal_raster ||
       opt->cuda || opt->hip)) {
    std::cerr << "--mtlx validation mode currently uses the CPU renderer only.\n";
    return false;
  }
#if !defined(HAVE_D3D11)
  if (opt->use_d3d && opt->d3d_version == 11) {
    std::cerr << "-d3d: this lusdrender was built without the Direct3D 11 backend.\n";
    return false;
  }
#endif
#if !defined(HAVE_D3D12)
  if (opt->use_d3d && opt->d3d_version == 12) {
    std::cerr << "-d3d12: this lusdrender was built without the Direct3D 12 backend.\n";
    return false;
  }
#endif
  if ((opt->look_ortho_height > 0.0f || opt->look_shift_x != 0.0f ||
       opt->look_shift_y != 0.0f) && !opt->look_at) {
    std::cerr << "-orthoHeight and -lensShift need -lookAt.\n";
    return false;
  }
  // Data AOVs are single-sample; only the look's implicit MSAA is waived.
  if (opt->usdrecord_look) {
    // usdrecord defaults: the camera light is always on (scene lights add to
    // it), purposes are default + proxy, and a DomeLight lights the scene
    // without being seen by the camera.
    if (!opt->reference_camera_light && !opt->disable_camera_light)
      opt->reference_camera_light_add = true;
    if (!opt->purpose_explicit)
      opt->purpose_mask = kPurposeDefaultBit | kPurposeProxyBit;
    if (!opt->dome_light_visible) opt->hide_dome = true;
    // Storm shades every primitive a pixel's samples see.
    if (!opt->msaa_per_primitive_explicit) opt->msaa_per_primitive = true;
  }
  if (opt->usdrecord_look && opt->aov != CaptureAov::Color) {
    if (opt->msaa_from_usdrecord_look) opt->msaa = 0;
    opt->transparent_background = false;
  }
  if (opt->msaa > 0 &&
      (opt->samples > 1 || opt->path_trace || opt->aov != CaptureAov::Color ||
       opt->vulkan || opt->vulkan_rt || opt->vulkan_instanced || opt->use_d3d ||
       opt->metal_raster || opt->cuda || opt->hip)) {
    std::cerr << "-msaa supports colour output on the CPU preview renderer, without "
                 "-samples or -pathTrace.\n";
    return false;
  }
  if (opt->usdrecord_normals &&
      (opt->vulkan || opt->vulkan_rt || opt->vulkan_instanced || opt->use_d3d ||
       opt->metal_raster || opt->cuda || opt->hip)) {
    std::cerr << "-usdrecordNormals currently uses the CPU preview renderer only.\n";
    return false;
  }
  if (opt->transparent_background &&
      (opt->vulkan || opt->vulkan_rt || opt->vulkan_instanced || opt->use_d3d ||
       opt->metal_raster || opt->cuda || opt->hip || opt->aov != CaptureAov::Color)) {
    std::cerr << "-transparentBackground currently supports colour output on the CPU "
                 "preview renderer only.\n";
    return false;
  }
  if (opt->usdrecord_sidedness &&
      (opt->vulkan || opt->vulkan_rt || opt->vulkan_instanced || opt->use_d3d ||
       opt->metal_raster || opt->cuda || opt->hip)) {
    std::cerr << "-usdrecordSidedness currently uses the CPU preview renderer only.\n";
    return false;
  }
  if (IsMaterialXAov(opt->aov) && opt->mtlx_file.empty()) {
    std::cerr << "MaterialX node/lobe AOVs require --mtlx validation mode.\n";
    return false;
  }
  if (opt->diagnostic_material != MaterialDiagnostic::None &&
      opt->aov != CaptureAov::Color) {
    std::cerr << "-diagnosticMaterial cannot be combined with a data AOV.\n";
    return false;
  }
  if (opt->diagnostic_emission && opt->aov != CaptureAov::Color) {
    std::cerr << "-diagnosticEmission cannot be combined with a data AOV.\n";
    return false;
  }
  if (opt->diagnostic_emission && (opt->cuda || opt->hip || opt->vulkan_instanced || opt->use_d3d || opt->path_trace)) {
    std::cerr << "-diagnosticEmission supports CPU preview and flat Vulkan primary-ray paths only.\n";
    return false;
  }
  if (opt->diagnostic_emission) opt->gpu_shade = Options::GpuShadeMode::Cpu;
  if (opt->subd_direct && (opt->hip || opt->cuda || opt->vulkan)) {
    // Direct subd traces the patches on the chosen GPU (primary rays, one
    // batch) and shades on the CPU path; the GPU renderers themselves only
    // trace triangles.
    if (opt->vulkan_raster || opt->vulkan_instanced || opt->path_trace || opt->use_d3d) {
      std::cerr << "-subd direct supports -hip, -cuda, -vk and -vkr (GPU patch tracing, CPU "
                   "shading); not -vkRaster, -vkInstanced, --path-trace or D3D.\n";
      return false;
    }
    opt->subd_gpu = opt->hip ? 1 : opt->cuda ? 2 : opt->vulkan_rt ? 4 : 3;
    opt->hip = opt->cuda = opt->vulkan = opt->vulkan_rt = false;
  }
  if (opt->mtlx_file.empty()) {
    opt->input = positional.empty() ? std::string() : positional[0];
    opt->output = positional.size() > 1 ? positional[1] : std::string();
  }
  if (opt->metal_raster && (opt->vulkan || opt->vulkan_rt || opt->use_d3d ||
      opt->hip || opt->cuda || opt->path_trace || opt->rt_preview ||
      opt->aov_explicit || opt->diagnostic_emission ||
      opt->diagnostic_material != MaterialDiagnostic::None ||
      (opt->rt_debug_aov != 0 && opt->rt_debug_aov != 14))) {
    std::cerr << "-metal supports shaded and base-color raster captures.\n";
    return false;
  }
  if (opt->vulkan_raster && (opt->vulkan_rt || opt->hip || opt->cuda ||
      opt->use_d3d || opt->path_trace ||
      (opt->rt_debug_aov != 0 && opt->rt_debug_aov != 14 &&
       opt->rt_debug_aov != 18 && opt->rt_debug_aov != 19 &&
       opt->rt_debug_aov != 20 && opt->rt_debug_aov != 21 &&
       opt->rt_debug_aov != 22 && opt->rt_debug_aov != 23 &&
       opt->rt_debug_aov != 24 && opt->rt_debug_aov != 25 &&
       opt->rt_debug_aov != 26))) {
    std::cerr << "-vkRaster does not support the requested debug capture.\n";
    return false;
  }
  if (opt->vulkan_raster && opt->aov != CaptureAov::Color) {
    std::cerr << "--aov data captures are not supported with -vkRaster.\n";
    return false;
  }
  if (opt->raster_transmission_explicit && !opt->vulkan_raster) {
    std::cerr << "--raster-transmission requires -vkRaster.\n";
    return false;
  }
  if (opt->raster_transparency_explicit && !opt->vulkan_raster) {
    std::cerr << "-rasterTransparency requires -vkRaster.\n";
    return false;
  }
  if (!opt->linear_output.empty() &&
      (!opt->path_trace || !(opt->vulkan_rt || opt->hip || opt->cuda ||
                            (opt->vulkan && opt->gsplat_cycles)) ||
       opt->aov != CaptureAov::Color || opt->rt_debug_aov != 0 ||
       opt->linear_output == opt->output ||
       opt->linear_output.size() < 4 ||
       opt->linear_output.substr(opt->linear_output.size() - 4) != ".exr")) {
    std::cerr << "--linear-output requires a separate .exr path and GPU path tracing.\n";
    return false;
  }
  if (opt->cpu_subsurface_random_walk &&
      (opt->material_shading != Options::MaterialShading::LightRtBsdf ||
       opt->vulkan || opt->vulkan_raster || opt->vulkan_rt || opt->cuda ||
       opt->hip || opt->metal_raster || opt->use_d3d || opt->path_trace ||
       !opt->mtlx_file.empty())) {
    std::cerr << "--cpu-subsurface random-walk requires CPU USD preview with "
                 "-materialShading lightrt-bsdf.\n";
    return false;
  }
  if (opt->path_trace && opt->mtlx_file.empty() && !opt->cuda && !opt->hip && !opt->vulkan_rt &&
      !(opt->vulkan && opt->gsplat_cycles)) {
    std::cerr << "--path-trace requires --mtlx, -vkr, -cuda, or -hip.\n";
    return false;
  }
  return true;
}

int NullARResolve(const char *, const std::vector<std::string> &, std::string *,
                  std::string *, void *) {
  return -1;
}

int NullARSize(const char *, uint64_t *, std::string *, void *) { return -1; }

int NullARRead(const char *, uint64_t, uint8_t *, uint64_t *, std::string *,
               void *) {
  return -1;
}


}  // namespace lusdr
