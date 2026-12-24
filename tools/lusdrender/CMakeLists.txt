cmake_minimum_required(VERSION 3.16)

# Tool: lusdrender
# CPU preview raytrace renderer for USD scenes using Tydra + vendored LightRT.

include(CheckCCompilerFlag)

# lusdrender pulls several large static archives into one executable. GNU
# ld.bfd spends most of a RelWithDebInfo relink rescanning symbols and merging
# DWARF; prefer an installed parallel linker for this target without changing
# the linker used by the rest of LightUSD. Set this OFF when diagnosing a
# platform linker issue or when a toolchain already selects its own linker.
option(LUSDRENDER_USE_FAST_LINKER
       "Use mold, LLD, or gold for lusdrender when available" ON)

# Build the shared GPU RT implementation even in tools-only/headless
# configurations. When lusdview was configured first this target already
# exists; otherwise define the identical GUI-free source set here.
if(NOT TARGET lightusd_gpu_rt_common)
  set(LIGHTUSD_GPU_RT_VIEW_DIR ${PROJECT_SOURCE_DIR}/examples/lusdview)
  set(LIGHTUSD_GPU_RT_COMMON_DIR ${PROJECT_SOURCE_DIR}/examples/common)
  set(LIGHTUSD_GPU_RT_KERNEL_DIR ${CMAKE_CURRENT_BINARY_DIR}/shared_gpu_generated)
  file(MAKE_DIRECTORY ${LIGHTUSD_GPU_RT_KERNEL_DIR})
  if(NOT MSVC)
    set(LIGHTUSD_GPU_RT_KERNEL_TXT ${LIGHTUSD_GPU_RT_VIEW_DIR}/raytracer_kernel_src.txt)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 ${LIGHTUSD_GPU_RT_KERNEL_TXT})
    set(LIGHTUSD_GPU_RT_SUBD_HDR
        ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_subd_kernel.h)
    set(LIGHTUSD_GPU_RT_RIBBON_HDR
        ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_ribbon_kernel.h)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 ${LIGHTUSD_GPU_RT_SUBD_HDR} ${LIGHTUSD_GPU_RT_RIBBON_HDR})
    file(READ ${LIGHTUSD_GPU_RT_KERNEL_TXT} LIGHTUSD_GPU_RT_KERNEL_CONTENT)
    file(READ ${LIGHTUSD_GPU_RT_SUBD_HDR} LIGHTUSD_GPU_RT_SUBD_CONTENT)
    file(READ ${LIGHTUSD_GPU_RT_RIBBON_HDR} LIGHTUSD_GPU_RT_RIBBON_CONTENT)
    file(WRITE ${LIGHTUSD_GPU_RT_KERNEL_DIR}/raytracer_kernel.inc
      "const char* kKernelSrc = R\"CUDA(${LIGHTUSD_GPU_RT_KERNEL_CONTENT})CUDA\";\n"
      "const char* kSubdKernelHdr = R\"SUBD(${LIGHTUSD_GPU_RT_SUBD_CONTENT})SUBD\";\n"
      "const char* kRibbonKernelHdr = R\"SUBD(${LIGHTUSD_GPU_RT_RIBBON_CONTENT})SUBD\";\n")
    include(${LIGHTUSD_GPU_RT_VIEW_DIR}/cuda/moving_curves_kernel.cmake)
    lusdview_write_curves_kernel(${LIGHTUSD_GPU_RT_KERNEL_DIR})
  endif()

  include(${PROJECT_SOURCE_DIR}/cmake/lightusd-ptex.cmake)
  set(LIGHTUSD_GPU_RT_SOURCES
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/lighting_ies.cc
    ${PROJECT_SOURCE_DIR}/src/ptx-loader.cc
    ${LIGHTUSD_PTEX_C_SOURCES}
    ${LIGHTUSD_PTEX_C_FILE_SOURCES}
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/ptex_atlas.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/texture_tools.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/displacement_bake.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/rt_bvh.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/rt_scene_build.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/subd_words.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/ribbon_curves.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/moving_curves.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/cuda/cuda_raytracer.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/cuda/cuda_moving_curves.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/cuda/cuda_swept_spheres.cc
    ${LIGHTUSD_GPU_RT_VIEW_DIR}/hip/hip_raytracer.cc
    ${LIGHTUSD_GPU_RT_COMMON_DIR}/light3d/math.cpp
    ${LIGHTUSD_GPU_RT_COMMON_DIR}/cuew/cuew.c
    ${PROJECT_SOURCE_DIR}/src/external/hipew/hipew.c)
  if(MSVC)
    enable_language(RC)
    list(APPEND LIGHTUSD_GPU_RT_SOURCES
      ${LIGHTUSD_GPU_RT_VIEW_DIR}/kernel_resource.cc
      ${LIGHTUSD_GPU_RT_VIEW_DIR}/raytracer_kernel_resource.rc)
  endif()
  add_library(lightusd_gpu_rt_common STATIC ${LIGHTUSD_GPU_RT_SOURCES})
  target_compile_features(lightusd_gpu_rt_common PUBLIC cxx_std_17)
  target_include_directories(lightusd_gpu_rt_common PUBLIC
    ${LIGHTUSD_GPU_RT_VIEW_DIR}
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/src/external
    ${PROJECT_SOURCE_DIR}/src/external/lightrt
    ${LIGHTUSD_GPU_RT_COMMON_DIR}
    ${LIGHTUSD_GPU_RT_COMMON_DIR}/cuew
    ${PROJECT_SOURCE_DIR}/src/external/hipew)
  if(NOT MSVC)
    target_include_directories(lightusd_gpu_rt_common PRIVATE
      ${LIGHTUSD_GPU_RT_KERNEL_DIR})
  endif()
  target_link_libraries(lightusd_gpu_rt_common PUBLIC
    lightusd_render_material lightusd_preview_images tydra lightusd_core ${CMAKE_DL_LIBS})
  if(LIGHTUSD_WITH_TEXTOOLS)
    target_link_libraries(lightusd_gpu_rt_common PUBLIC lightusd_textools)
    target_compile_definitions(lightusd_gpu_rt_common PRIVATE LUSDVIEW_WITH_TEXTOOLS=1)
    if(LIGHTUSD_WITH_ZSTD_COMPRESSION)
      target_compile_definitions(lightusd_gpu_rt_common PRIVATE
        LIGHTUSD_WITH_ZSTD_COMPRESSION)
    endif()
  endif()
endif()

# Fixed binary32 schedules for opt-in graph math and conservative-energy
# helpers compile separately from renderer fast-math/SIMD settings.
add_library(lightusd_verified_graph_math STATIC
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_float.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_math.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_eval.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_bounds.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_ranges.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_fixed.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_normal.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_direction.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_vndf.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_local_geometry.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/verified_single_power.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/passive_film.c)
target_include_directories(lightusd_verified_graph_math PUBLIC
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender)
target_compile_features(lightusd_verified_graph_math PRIVATE c_std_11)
if(MSVC)
  target_compile_options(lightusd_verified_graph_math PRIVATE /fp:strict)
elseif(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(lightusd_verified_graph_math PRIVATE
    -fno-fast-math -frounding-math -ffp-contract=off)
endif()

add_library(lightrt_c STATIC
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c.h
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_tri.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_tri.h
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_gsplat.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_gsplat.h
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_subd.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_subd.h
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_subd_kernel.h
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/bsdf.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/certified_bsdf.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender/bsdf.h
)

set_target_properties(lightrt_c PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
)

# Vendored external C code: suppress all warnings.
if(NOT MSVC)
  target_compile_options(lightrt_c PRIVATE -w)
endif()

# lightrt's C sources use C11 <stdatomic.h>. MSVC only enables C atomics behind
# /experimental:c11atomics (VS 2022 17.5+); GCC/Clang have them by default.
if(MSVC)
  target_compile_options(lightrt_c PRIVATE /experimental:c11atomics)
endif()

target_include_directories(lightrt_c PUBLIC
  ${PROJECT_SOURCE_DIR}/src/external/lightrt
)

set(LIGHTRT_C_TRI_SIMD_FLAGS "")
if(NOT MSVC)
  check_c_compiler_flag("-msse4.1" LUSDR_LIGHTRT_HAS_SSE41)
  if(LUSDR_LIGHTRT_HAS_SSE41)
    list(APPEND LIGHTRT_C_TRI_SIMD_FLAGS -msse4.1)
  endif()
  check_c_compiler_flag("-mavx2" LUSDR_LIGHTRT_HAS_AVX2)
  if(LUSDR_LIGHTRT_HAS_AVX2)
    list(APPEND LIGHTRT_C_TRI_SIMD_FLAGS -mavx2 -mfma)
  endif()
endif()

if(LIGHTRT_C_TRI_SIMD_FLAGS)
  set_source_files_properties(
    ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_tri.c
    PROPERTIES COMPILE_OPTIONS "${LIGHTRT_C_TRI_SIMD_FLAGS}")
endif()

find_package(Threads QUIET)
if(Threads_FOUND)
  target_link_libraries(lightrt_c PUBLIC Threads::Threads)
endif()
if(NOT MSVC)
  target_link_libraries(lightrt_c PUBLIC m)
endif()

# The renderer is an OBJECT library so a host executable can link every
# object (see lusdr_host.hh); `lusdrender` itself is a thin main().
add_library(lusdrender_obj OBJECT
  lusdrender.cc
  lusdr_args.cc
  lusdr_lighting.cc
  lusdr_geom.cc
  lusdr_generated.cc
  lusdr_integrator.cc
  lusdr_thread.cc
  lusdr_scripting.cc
  lusdr_mcp.cc
  lusdr_stream.cc
  lusdr_core.cc
  lusdr_volume.cc
  lusdr_subd.cc
  lusdr_subd_gpu.cc
  lusdr_lod.cc
  lusdr_scene.cc
  lusdr_rt_lod.cc
  lusdr_gpu_common.cc
  lusdr_gpu_compute.cc
  lusdr_gsplat_cycles.cc
  lusdr_vulkan.cc
  lusdr_d3d.cc
  lusdr_hip.cc
  lusdr_cuda.cc
)

add_executable(lusdrender lusdrender_main.cc)
# The allocator of the core CLI tools (src/CMakeLists.txt). glibc spends much of
# a parallel geometry load growing and trimming per-thread heaps under the
# process-wide memory lock.
if(SANITIZE_ADDRESS OR SANITIZE_MEMORY OR SANITIZE_THREAD OR SANITIZE_UNDEFINED)
  target_link_libraries(lusdrender lusdrender_obj)
else()
  target_link_libraries(lusdrender ${LIGHTUSD_ALLOCATOR_LIB} lusdrender_obj)
endif()
# Host executables (lusdr_host.hh) include the host header and core headers.
target_include_directories(lusdrender_obj INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src)

if(LUSDRENDER_USE_FAST_LINKER AND UNIX AND NOT APPLE AND
   CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND
   NOT CMAKE_EXE_LINKER_FLAGS MATCHES "(^| )-fuse-ld=")
  set(_lusdrender_fast_linker "")
  find_program(LUSDRENDER_MOLD_EXECUTABLE NAMES mold)
  find_program(LUSDRENDER_LLD_EXECUTABLE
               NAMES ld.lld lld ld.lld-21 lld-21 ld.lld-22 lld-22
                     ld.lld-20 lld-20 ld.lld-19 lld-19 ld.lld-18 lld-18
                     ld.lld-17 lld-17)
  find_program(LUSDRENDER_GOLD_EXECUTABLE NAMES ld.gold gold)
  if(LUSDRENDER_MOLD_EXECUTABLE)
    set(_lusdrender_fast_linker mold)
  elseif(LUSDRENDER_LLD_EXECUTABLE)
    set(_lusdrender_fast_linker lld)
  elseif(LUSDRENDER_GOLD_EXECUTABLE)
    set(_lusdrender_fast_linker gold)
  endif()
  if(_lusdrender_fast_linker)
    if(_lusdrender_fast_linker STREQUAL "lld")
      # Versioned distro installs may intentionally lack a working unversioned
      # ld.lld alternative. GCC's -fuse-ld=lld honors -B, so point it at the
      # real LLVM bin directory selected above.
      get_filename_component(_lusdrender_lld_real
                             "${LUSDRENDER_LLD_EXECUTABLE}" REALPATH)
      get_filename_component(_lusdrender_lld_dir
                             "${_lusdrender_lld_real}" DIRECTORY)
      target_link_options(lusdrender PRIVATE "-B${_lusdrender_lld_dir}")
    endif()
    target_link_options(lusdrender PRIVATE
                        "-fuse-ld=${_lusdrender_fast_linker}")
    message(STATUS
            "lusdrender: using ${_lusdrender_fast_linker} for faster links")
  endif()
  mark_as_advanced(LUSDRENDER_MOLD_EXECUTABLE LUSDRENDER_LLD_EXECUTABLE
                   LUSDRENDER_GOLD_EXECUTABLE)
  unset(_lusdrender_fast_linker)
  unset(_lusdrender_lld_real)
  unset(_lusdrender_lld_dir)
endif()

target_link_libraries(lusdrender_obj
  lightusd_preview_images
  lightusd_verified_graph_math
  lightrt_c
)

if(COMMAND add_sanitizers)
  add_sanitizers(lusdrender_obj)
  add_sanitizers(lusdrender)
endif()

# Vendored texture tools: the opt-in `-ibl envmap` DomeLight IBL backend.
if(LIGHTUSD_WITH_TEXTOOLS)
  target_link_libraries(lusdrender_obj lightusd_textools)
  target_compile_definitions(lusdrender_obj PRIVATE LUSDR_WITH_TEXTOOLS)
endif()

# UsdVol fog on sparse brick trees (lusdr_volume.cc): LightRT's volume kernel
# and its .vdb / MaterialX loader. The kernel's text also goes to NVRTC.
set(_lusdr_mtlxr ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender)
# The loader uses POSIX threads and GNU C; MSVC builds do without the path.
if(NOT MSVC)
add_library(lusdrender_volume STATIC
  ${_lusdr_mtlxr}/vdb_volume.c ${_lusdr_mtlxr}/vdb_material.c ${_lusdr_mtlxr}/spectrum_parse.c
  ${_lusdr_mtlxr}/spectrum_fit.c)
target_compile_features(lusdrender_volume PRIVATE c_std_11)
set_target_properties(lusdrender_volume PROPERTIES C_EXTENSIONS ON)
target_include_directories(lusdrender_volume PUBLIC ${_lusdr_mtlxr})
target_link_libraries(lusdrender_volume PUBLIC lightusd_tinyvdb tydra)
target_compile_options(lusdrender_volume PRIVATE -w)
target_link_libraries(lusdrender_obj lusdrender_volume)
else()
  target_compile_definitions(lusdrender_obj PRIVATE LUSDR_NO_VOLUME_PATH)
  target_include_directories(lusdrender_obj PRIVATE
    ${_lusdr_mtlxr} ${PROJECT_SOURCE_DIR}/src/external/tinyvdb)
endif()
if(TARGET lightusd_gpu_rt_common AND NOT MSVC)
  target_compile_definitions(lightusd_gpu_rt_common PRIVATE LUSD_LIGHT_VOLUME_HOST)
  target_include_directories(lightusd_gpu_rt_common PRIVATE ${PROJECT_SOURCE_DIR}/src/external/tinyvdb)
endif()
set(_lusdr_volume_inc "")
foreach(_h ${PROJECT_SOURCE_DIR}/src/external/tinyvdb/tinyvdb_bricks_device.h ${_lusdr_mtlxr}/light_volume.h)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_h})
  file(READ ${_h} _text)
  string(APPEND _lusdr_volume_inc "R\"LVSRC(${_text})LVSRC\"\n")
endforeach()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generated/lusdr_volume_kernel.inc "${_lusdr_volume_inc}")
target_include_directories(lusdrender_obj PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)

# Core loader + tydra; the shared image code comes from lightusd_preview_images.
target_link_libraries(lusdrender_obj lightusd_core tydra)

# lusdrender itself spawns std::thread workers for the mesh-stream and render
# passes, so link the threading runtime explicitly (not just transitively via
# lightrt_c).
if(Threads_FOUND)
  target_link_libraries(lusdrender_obj Threads::Threads)
endif()

# Windows: GetProcessMemoryInfo (process RSS for the memory budget) lives in psapi.
if(WIN32)
  target_link_libraries(lusdrender_obj psapi)
endif()

target_include_directories(lusdrender_obj PRIVATE
  ${PROJECT_SOURCE_DIR}/src
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_SOURCE_DIR}/src/external/lightrt
  ${PROJECT_SOURCE_DIR}/examples/common
)

# Warning flags (same policy as the core library)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(LUSDRENDER_CXX_FLAGS
      "-Weverything -Wno-poison-system-directories -Wno-padded -Wno-c++98-compat -Wno-c++98-compat-pedantic -Wno-documentation -Wno-documentation-unknown-command -Wno-unused-member-function -Wno-switch-enum -Wno-exit-time-destructors -Wno-sign-conversion -Wno-float-equal -Wno-old-style-cast -Wno-double-promotion -Wno-missing-prototypes -Wno-covered-switch-default -Wno-zero-as-null-pointer-constant -Wno-nrvo -Wno-weak-vtables -Wno-reserved-macro-identifier -Wno-reserved-identifier -Wno-tautological-unsigned-zero-compare -Wno-unknown-warning-option -Wno-undef -Wno-implicit-int-float-conversion -Wno-implicit-float-conversion -Wno-shorten-64-to-32 -Wno-ms-bitfield-padding -Wno-mismatched-tags"
  )
  if(${CMAKE_CXX_COMPILER_VERSION} VERSION_GREATER 16)
    set(LUSDRENDER_CXX_FLAGS "${LUSDRENDER_CXX_FLAGS} -Wno-unsafe-buffer-usage")
  endif()
  if(${CMAKE_CXX_COMPILER_VERSION} VERSION_GREATER 17)
    set(LUSDRENDER_CXX_FLAGS "${LUSDRENDER_CXX_FLAGS} -Wno-switch-default")
  endif()
  # libc++ annotates std::mutex, so core headers (pcp/layer-registry.hh) trip
  # -Wthread-safety-negative on macOS; the core library suppresses it too.
  if(LIGHTUSD_HAS_WTHREAD_SAFETY_NEGATIVE)
    set(LUSDRENDER_CXX_FLAGS "${LUSDRENDER_CXX_FLAGS} -Wno-thread-safety-negative")
  endif()
  if(NOT LIGHTUSD_NO_WERROR)
    set(LUSDRENDER_CXX_FLAGS "${LUSDRENDER_CXX_FLAGS} -Werror")
  endif()
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
  set(LUSDRENDER_CXX_FLAGS "-Wall")
  if(NOT LIGHTUSD_NO_WERROR)
    set(LUSDRENDER_CXX_FLAGS "${LUSDRENDER_CXX_FLAGS} -Werror")
  endif()
endif()

# Project-owned C++ sources
set(LUSDRENDER_CXX_SOURCES
  lusdrender.cc
  lusdr_args.cc
  lusdr_lighting.cc
  lusdr_geom.cc
  lusdr_generated.cc
  lusdr_integrator.cc
  lusdr_thread.cc
  lusdr_scripting.cc
  lusdr_mcp.cc
  lusdr_stream.cc
  lusdr_core.cc
  lusdr_volume.cc
  lusdr_subd.cc
  lusdr_subd_gpu.cc
  lusdr_lod.cc
  lusdr_scene.cc
  lusdr_rt_lod.cc
  lusdr_gpu_common.cc
  lusdr_gpu_compute.cc
  lusdr_gsplat_cycles.cc
  lusdr_vulkan.cc
  lusdr_d3d.cc
  lusdr_hip.cc
  lusdr_cuda.cc
)
set_source_files_properties(${LUSDRENDER_CXX_SOURCES}
    PROPERTIES COMPILE_FLAGS "${LUSDRENDER_CXX_FLAGS}")

# Vendored C third-party code: suppress all warnings.
set_source_files_properties(
  ${PROJECT_SOURCE_DIR}/src/external/civetweb/civetweb.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_vk.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_vkew.c
  ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_hip.c
  ${PROJECT_SOURCE_DIR}/src/external/hipew/hipew.c
  PROPERTIES COMPILE_FLAGS "-w")

# When the project is built with QuickJS, enable lusdrender's -js (scripting)
# and -mcp (MCP stdio control) modes for memory-persistent / interactive
# rendering. Enable the tool's script host and link the stage-independent
# vendored JavaScript runtime.
if(LIGHTUSD_WITH_QJS)
  include(${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/lightusd-quickjs.cmake)
  lightusd_add_quickjs(${CMAKE_CURRENT_SOURCE_DIR}/../../src/external/quickjs-ng)
  target_link_libraries(lusdrender_obj lightusd_quickjs)
  target_compile_definitions(lusdrender_obj PRIVATE LIGHTUSD_WITH_QJS)
endif()

# The native MCP server (lusdr_mcp.cc) uses nlohmann/json, which needs
# exceptions; -mcpHttp also uses civetweb when LUSDRENDER_WITH_STREAM is on.
set_source_files_properties(lusdr_mcp.cc PROPERTIES COMPILE_OPTIONS
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fexceptions>;$<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:-Wno-thread-safety-negative>")
target_include_directories(lusdrender_obj PRIVATE
  ${PROJECT_SOURCE_DIR}/src/external/civetweb)

# --- WebSocket browser streaming server (-streamHttp) -----------------------
# Compile the vendored civetweb (websockets enabled) into lusdrender and enable
# lusdr_stream.cc. Frames are encoded via the shared image writer (JPEG/QOI/PNG).
option(LUSDRENDER_WITH_STREAM "Build the WebSocket browser streaming server" ON)
if(LUSDRENDER_WITH_STREAM)
  target_sources(lusdrender_obj PRIVATE
    ${PROJECT_SOURCE_DIR}/src/external/civetweb/civetweb.c)
  target_include_directories(lusdrender_obj PRIVATE
    ${PROJECT_SOURCE_DIR}/src/external/civetweb
    ${PROJECT_SOURCE_DIR}/src/external/jsonhpp)
  target_compile_definitions(lusdrender_obj PRIVATE
    LUSDRENDER_WITH_STREAM USE_WEBSOCKET=1 NO_SSL NO_CGI)
  # nlohmann/json (used to parse browser input) needs exceptions enabled.
  set_source_files_properties(lusdr_stream.cc PROPERTIES COMPILE_OPTIONS
    "-fexceptions;$<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:-Wno-thread-safety-negative>")
  # libc++ annotates std::mutex locking, but std::mutex cannot express !mu
  # contracts (it has no operator!). This condition_variable-based server uses
  # standard locks, not the project's annotated mutex wrapper. Disable only
  # the experimental negative-capability warning; keep other TSA diagnostics.
  if(Threads_FOUND)
    target_link_libraries(lusdrender_obj Threads::Threads)
  endif()
  target_link_libraries(lusdrender_obj ${CMAKE_DL_LIBS})
  if(WIN32)
    target_link_libraries(lusdrender_obj ws2_32)
  endif()
endif()

# --- LightRT Vulkan backend (optional, runtime-loaded via vkew) -------------
option(LUSDRENDER_WITH_VULKAN "Build the Vulkan GPU-interop backend" ON)
if(LUSDRENDER_WITH_VULKAN)
  set(LIGHTRT_VK_SRC ${PROJECT_SOURCE_DIR}/src/external/lightrt)
  # The LightRT compute loader and the shared raster backend's volk loader
  # coexist in lusdrender. Each must retain its own device dispatch pointers.
  set(vkew_header "${LIGHTRT_VK_SRC}/lightrt_vkew.h")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${vkew_header}")
  file(STRINGS "${vkew_header}" vkew_declarations REGEX "^extern PFN_vk")
  set(vkew_defines "")
  foreach(declaration IN LISTS vkew_declarations)
    if(declaration MATCHES "^extern PFN_vk[A-Za-z0-9_]+ (vk[A-Za-z0-9_]+)")
      string(APPEND vkew_defines "#define ${CMAKE_MATCH_1} lrt_${CMAKE_MATCH_1}\n")
    endif()
  endforeach()
  set(vkew_prefix "${CMAKE_CURRENT_BINARY_DIR}/lightrt_vk_prefix.h")
  file(GENERATE OUTPUT "${vkew_prefix}" CONTENT "${vkew_defines}")
  if(MSVC)
    set(vkew_force_include "/FI${vkew_prefix}")
  else()
    set(vkew_force_include -include "${vkew_prefix}")
  endif()
  set_property(SOURCE "${LIGHTRT_VK_SRC}/lightrt_c_vk.c"
                      "${LIGHTRT_VK_SRC}/lightrt_vkew.c"
               APPEND PROPERTY COMPILE_OPTIONS ${vkew_force_include})
  add_library(lightrt_c_vk STATIC
    ${LIGHTRT_VK_SRC}/lightrt_c_vk.c
    ${LIGHTRT_VK_SRC}/lightrt_c_vk.h
    ${LIGHTRT_VK_SRC}/lightrt_vkew.c
    ${LIGHTRT_VK_SRC}/lightrt_vkew.h)
  target_include_directories(lightrt_c_vk PUBLIC ${LIGHTRT_VK_SRC})
  target_compile_definitions(lightrt_c_vk PRIVATE VKEW_IMPLEMENTATION)
  target_link_libraries(lightrt_c_vk lightrt_c ${CMAKE_DL_LIBS})
  set_target_properties(lightrt_c_vk PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)

  target_sources(lusdrender_obj PRIVATE ${LIGHTRT_VK_SRC}/lightrt_c_vk.c
                                    ${LIGHTRT_VK_SRC}/lightrt_vkew.c)
  target_compile_definitions(lusdrender_obj PRIVATE HAVE_VULKAN=1)
  target_include_directories(lusdrender_obj PRIVATE ${LIGHTRT_VK_SRC})
endif()

# -subd direct on HIP / CUDA compiles the vendored lightrt_subd_kernel.h at
# runtime (hiprtc / nvrtc); embed it as a byte array so device and CPU kernels
# are the same source.
set(LUSDR_SUBD_KERNEL_HDR ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_subd_kernel.h)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${LUSDR_SUBD_KERNEL_HDR})
file(READ ${LUSDR_SUBD_KERNEL_HDR} _lusdr_subd_hex HEX)
string(LENGTH "${_lusdr_subd_hex}" _lusdr_subd_hexlen)
math(EXPR _lusdr_subd_len "${_lusdr_subd_hexlen} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _lusdr_subd_bytes "${_lusdr_subd_hex}")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/lusdr_subd_kernel_src.h.tmp
  "// Generated from src/external/lightrt/lightrt_subd_kernel.h; do not edit.\n"
  "#pragma once\n#include <cstddef>\n"
  "static const unsigned char kLusdrSubdKernelSrc[] = {${_lusdr_subd_bytes}};\n"
  "static const size_t kLusdrSubdKernelSrcSize = ${_lusdr_subd_len};\n")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/lusdr_subd_kernel_src.h.tmp
               ${CMAKE_CURRENT_BINARY_DIR}/lusdr_subd_kernel_src.h COPYONLY)
target_include_directories(lusdrender_obj PRIVATE ${CMAKE_CURRENT_BINARY_DIR}
    ${PROJECT_SOURCE_DIR}/src/external/hipew)

# --- LightRT HIP/ROCm backend (optional, runtime-loaded via hipew) ----------
# A GPU compute trace path mirroring the Vulkan one. The trace kernel is compiled
# at runtime with hiprtc; libamdhip64 + libhiprtc are opened at runtime via hipew,
# so there is NO link-time ROCm dependency and a build with no ROCm still runs
# (the -hip flag then reports the backend unavailable and falls back).
option(LUSDRENDER_WITH_HIP "Build the HIP/ROCm GPU-interop backend" ON)
if(LUSDRENDER_WITH_HIP AND NOT WIN32)
  set(LIGHTRT_HIP_SRC ${PROJECT_SOURCE_DIR}/src/external/lightrt)
  set(HIPEW_SRC ${PROJECT_SOURCE_DIR}/src/external/hipew)
  target_sources(lusdrender_obj PRIVATE ${LIGHTRT_HIP_SRC}/lightrt_c_hip.c
                                    ${HIPEW_SRC}/hipew.c)
  target_compile_definitions(lusdrender_obj PRIVATE HAVE_HIP=1)
  target_include_directories(lusdrender_obj PRIVATE ${LIGHTRT_HIP_SRC} ${HIPEW_SRC})
  target_link_libraries(lusdrender_obj ${CMAKE_DL_LIBS})
endif()

# LightRT 3D Gaussian splat primitive: CPU BVH vs brute force, chunking, and
# the Vulkan / HIP kernels (each skipped at runtime when no device exists).
if(LIGHTUSD_BUILD_TESTS)
  add_executable(test_lightrt_gsplat
    ${PROJECT_SOURCE_DIR}/src/external/lightrt/test_gsplat.c)
  target_link_libraries(test_lightrt_gsplat PRIVATE lightrt_c)
  if(TARGET lightrt_c_vk)
    target_link_libraries(test_lightrt_gsplat PRIVATE lightrt_c_vk)
    target_compile_definitions(test_lightrt_gsplat PRIVATE HAVE_VULKAN=1)
  endif()
  if(LUSDRENDER_WITH_HIP AND NOT WIN32)
    target_sources(test_lightrt_gsplat PRIVATE
      ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_c_hip.c
      ${PROJECT_SOURCE_DIR}/src/external/hipew/hipew.c)
    target_include_directories(test_lightrt_gsplat PRIVATE
      ${PROJECT_SOURCE_DIR}/src/external/hipew)
    target_compile_definitions(test_lightrt_gsplat PRIVATE HAVE_HIP=1)
    target_link_libraries(test_lightrt_gsplat PRIVATE ${CMAKE_DL_LIBS})
  endif()
  set_target_properties(test_lightrt_gsplat PROPERTIES C_STANDARD 11)
  add_test(NAME lightrt-gsplat COMMAND test_lightrt_gsplat)
  set_tests_properties(lightrt-gsplat PROPERTIES TIMEOUT 120
                       LABELS "lightrt;gsplat;gpu")

  # Analytic ruled-ribbon primitives: bilinear equivalence, fp64 oracle, edge
  # cases, seams, occlusion parity, serialization and refit (CPU).
  add_executable(test_lightrt_ribbon
    ${PROJECT_SOURCE_DIR}/src/external/lightrt/test_ribbon.c)
  target_link_libraries(test_lightrt_ribbon PRIVATE lightrt_c)
  set_target_properties(test_lightrt_ribbon PROPERTIES C_STANDARD 11)
  # Render-time cubic spans against the same curves stored as segments.
  add_executable(test_lightrt_cubic_curves
    ${PROJECT_SOURCE_DIR}/src/external/lightrt/test_cubic_curves.c)
  target_link_libraries(test_lightrt_cubic_curves PRIVATE lightrt_c)
  set_target_properties(test_lightrt_cubic_curves PROPERTIES C_STANDARD 11)
  if(NOT MSVC)
    # The test evaluates the polyline itself: same rounding as the SSE kernel.
    target_compile_options(test_lightrt_cubic_curves PRIVATE -ffp-contract=off)
  endif()
  add_test(NAME lightrt-cubic-curves COMMAND test_lightrt_cubic_curves)
  set_tests_properties(lightrt-cubic-curves PROPERTIES TIMEOUT 120 LABELS "lightrt")
  # Curve coverage of a ray footprint against supersampled hits.
  add_executable(test_lightrt_curve_cover
    ${PROJECT_SOURCE_DIR}/src/external/lightrt/test_curve_cover.c)
  target_link_libraries(test_lightrt_curve_cover PRIVATE lightrt_c)
  set_target_properties(test_lightrt_curve_cover PROPERTIES C_STANDARD 11)
  add_test(NAME lightrt-curve-cover COMMAND test_lightrt_curve_cover)
  set_tests_properties(lightrt-curve-cover PROPERTIES TIMEOUT 120 LABELS "lightrt")
  # Borrowed instance placements against copied instances.
  add_executable(test_lightrt_tlas_placements
    ${PROJECT_SOURCE_DIR}/src/external/lightrt/test_tlas_placements.c)
  target_link_libraries(test_lightrt_tlas_placements PRIVATE lightrt_c)
  set_target_properties(test_lightrt_tlas_placements PROPERTIES C_STANDARD 11)
  add_test(NAME lightrt-tlas-placements COMMAND test_lightrt_tlas_placements)
  set_tests_properties(lightrt-tlas-placements PROPERTIES TIMEOUT 120 LABELS "lightrt")
  # The ribbon kernel shared with the CUDA/HIP programs, against brute force.
  add_executable(test_lightrt_ribbon_kernel
    ${PROJECT_SOURCE_DIR}/src/external/lightrt/test_ribbon_kernel.c)
  target_include_directories(test_lightrt_ribbon_kernel PRIVATE
    ${PROJECT_SOURCE_DIR}/src/external/lightrt)
  if(NOT MSVC)
    target_link_libraries(test_lightrt_ribbon_kernel PRIVATE m)
  endif()
  set_target_properties(test_lightrt_ribbon_kernel PROPERTIES C_STANDARD 11)
  add_test(NAME lightrt-ribbon-kernel COMMAND test_lightrt_ribbon_kernel)
  set_tests_properties(lightrt-ribbon-kernel PROPERTIES TIMEOUT 120 LABELS "lightrt")
  # Its GLSL port: the same constants, and the same results on a Vulkan device.
  # With a glslang the current source is run, else the checked-in SPIR-V.
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME lightrt-ribbon-glsl-constants
      COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/src/external/lightrt/check_ribbon_glsl.py
              ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_ribbon_kernel.h
              ${PROJECT_SOURCE_DIR}/src/external/lightrt/vk/shaders/ribbon_kernel.glsl)
    set_tests_properties(lightrt-ribbon-glsl-constants PROPERTIES LABELS "lightrt;ribbon;cpu")
  endif()
  if(TARGET lightrt_c_vk AND NOT WIN32)
    set(_lrt_dir ${PROJECT_SOURCE_DIR}/src/external/lightrt)
    add_executable(test_lightrt_ribbon_vk ${_lrt_dir}/test_ribbon_vk.c ${_lrt_dir}/lightrt_vkew.c)
    target_include_directories(test_lightrt_ribbon_vk PRIVATE ${_lrt_dir})
    set_property(SOURCE ${_lrt_dir}/test_ribbon_vk.c
                 APPEND PROPERTY COMPILE_OPTIONS ${vkew_force_include})
    set_target_properties(test_lightrt_ribbon_vk PROPERTIES C_STANDARD 11)
    target_link_libraries(test_lightrt_ribbon_vk PRIVATE lightrt_c ${CMAKE_DL_LIBS} m)
    find_program(LIGHTUSD_GLSLANG_VALIDATOR glslangValidator)
    set(_ribbon_spv)
    if(LIGHTUSD_GLSLANG_VALIDATOR)
      set(_ribbon_spv ${CMAKE_CURRENT_BINARY_DIR}/ribbon_vk_test.spv)
      add_custom_command(TARGET test_lightrt_ribbon_vk POST_BUILD
        COMMAND ${LIGHTUSD_GLSLANG_VALIDATOR} -V --target-env vulkan1.2 -I${_lrt_dir}
                -o ${_ribbon_spv} ${_lrt_dir}/ribbon_vk_test.comp)
      set_property(TARGET test_lightrt_ribbon_vk APPEND PROPERTY LINK_DEPENDS
        ${_lrt_dir}/vk/shaders/ribbon_kernel.glsl ${_lrt_dir}/ribbon_vk_test.comp)
    endif()
    add_test(NAME lightrt-ribbon-vk COMMAND test_lightrt_ribbon_vk ${_ribbon_spv})
    set_tests_properties(lightrt-ribbon-vk PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120
                         LABELS "lightrt;ribbon;vulkan;gpu")
  endif()
  add_test(NAME lightrt-ribbon COMMAND test_lightrt_ribbon)
  set_tests_properties(lightrt-ribbon PROPERTIES TIMEOUT 300
                       LABELS "lightrt;ribbon;cpu")
endif()

# The viewer defines this GUI-free target before pulling lusdrender in for its
# CPU LightRT dependency. Reuse its CUDA/NVRTC renderer and material ABI here.
if(TARGET lightusd_gpu_rt_common)
  target_link_libraries(lusdrender_obj lightusd_gpu_rt_common)
  target_compile_definitions(lusdrender_obj PRIVATE HAVE_CUDA_RT=1)
  target_include_directories(lusdrender_obj PRIVATE
      ${PROJECT_SOURCE_DIR}/examples/lusdview
      ${PROJECT_SOURCE_DIR}/examples/common)
endif()

include(${PROJECT_SOURCE_DIR}/examples/lusdview/metal/offscreen.cmake)
if(TARGET lightusd_metal_preview)
  target_sources(lusdrender_obj PRIVATE lusdr_raster.cc)
  target_compile_definitions(lusdrender_obj PRIVATE HAVE_SHARED_METAL_RASTER=1)
  target_link_libraries(lusdrender_obj lightusd_metal_preview)
endif()

# --- LightRT Direct3D 11 backend (Windows only) ----------------------------
# A D3D11 compute trace path mirroring the Vulkan one (the trace shader is
# decompiled from the Vulkan SPIR-V via SPIRV-Cross). d3d11 + d3dcompiler +
# dxgi ship with Windows, so no SDK is required. Useful where the AMD amdvlk
# Vulkan path mis-renders but the D3D driver is solid.
option(LUSDRENDER_WITH_D3D11 "Build the Direct3D 11 GPU-interop backend" ON)
if(LUSDRENDER_WITH_D3D11 AND WIN32)
  set(LIGHTRT_D3D_SRC ${PROJECT_SOURCE_DIR}/src/external/lightrt)
  target_sources(lusdrender_obj PRIVATE ${LIGHTRT_D3D_SRC}/lightrt_c_d3d11.cpp)
  target_include_directories(lusdrender_obj PRIVATE ${LIGHTRT_D3D_SRC})
  target_compile_definitions(lusdrender_obj PRIVATE HAVE_D3D11=1)
  target_link_libraries(lusdrender_obj d3d11 dxgi d3dcompiler)
endif()

# Direct3D 12 compute trace (-d3d12): same trace shader and host shading as the
# D3D11 and Vulkan compute paths, on a D3D12 compute queue. d3d12 ships with
# Windows 10+; the headers and import library come with the Windows SDK.
option(LUSDRENDER_WITH_D3D12 "Build the Direct3D 12 GPU-interop backend" ON)
if(LUSDRENDER_WITH_D3D12 AND WIN32)
  set(LIGHTRT_D3D_SRC ${PROJECT_SOURCE_DIR}/src/external/lightrt)
  target_sources(lusdrender_obj PRIVATE ${LIGHTRT_D3D_SRC}/lightrt_c_d3d12.cpp)
  target_include_directories(lusdrender_obj PRIVATE ${LIGHTRT_D3D_SRC})
  target_compile_definitions(lusdrender_obj PRIVATE HAVE_D3D12=1)
  target_link_libraries(lusdrender_obj d3d12 dxgi d3dcompiler)
endif()

# MinGW (e.g. llvm-mingw): statically link the C++/runtime support libs so the
# .exe is self-contained and needs no libc++.dll / libunwind.dll /
# libwinpthread-1.dll alongside it (mirrors lusdview). Windows system DLLs and
# the UCRT stay dynamic. Opt out with -DLUSDRENDER_STATIC_RUNTIME=OFF.
if(MINGW)
  option(LUSDRENDER_STATIC_RUNTIME
         "Statically link the MinGW C++/unwind/pthread runtime into lusdrender" ON)
  if(LUSDRENDER_STATIC_RUNTIME)
    target_link_options(lusdrender PRIVATE -static)
    message(STATUS "lusdrender: static C++ runtime (-static) for MinGW build")
  endif()
endif()

# ---------------------------------------------------------------------------
# Tests (CPU checks run headless; GPU checks skip with 77 without a device).
# ---------------------------------------------------------------------------
if(LIGHTUSD_BUILD_TESTS)
  # Host API: an asset translator renders exactly like the equivalent USD.
  add_executable(lusdrender-host-translator tests/host_translator_main.cc)
  target_link_libraries(lusdrender-host-translator lusdrender_obj)

  add_executable(lusdrender-storage tests/storage_test.cc)
  target_link_libraries(lusdrender-storage lusdrender_obj)
  add_test(NAME tool-lusdrender-storage COMMAND $<TARGET_FILE:lusdrender-storage>)
  set_tests_properties(tool-lusdrender-storage PROPERTIES LABELS "lusdrender;cpu")

  add_executable(lusdrender-texture-addressing check_texture_addressing.cc)
  target_compile_features(lusdrender-texture-addressing PRIVATE cxx_std_17)
  target_link_libraries(lusdrender-texture-addressing PRIVATE lightusd_core)
  target_include_directories(lusdrender-texture-addressing PRIVATE
    ${PROJECT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/src/external ${PROJECT_SOURCE_DIR}/src/external/lightrt
    ${PROJECT_SOURCE_DIR}/examples/common ${PROJECT_SOURCE_DIR}/examples/lusdview)
  add_test(NAME tool-lusdrender-texture-addressing
    COMMAND $<TARGET_FILE:lusdrender-texture-addressing>)
  set_tests_properties(tool-lusdrender-texture-addressing PROPERTIES LABELS "lusdrender;cpu;texture")
  set(LUSDR_MTLX_BSDF_DIR
      ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender)
  add_executable(lusdrender-texture-sampling
    tests/texture_sampling.c
    ${LUSDR_MTLX_BSDF_DIR}/texture.c
    ${LUSDR_MTLX_BSDF_DIR}/color.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_doc.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_eval.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_xml.c
    ${LUSDR_MTLX_BSDF_DIR}/third_party_impl.c)
  target_include_directories(lusdrender-texture-sampling PRIVATE
    ${LUSDR_MTLX_BSDF_DIR}
    ${PROJECT_SOURCE_DIR}/src/external)
  target_compile_features(lusdrender-texture-sampling PRIVATE c_std_11)
  if(UNIX)
    target_link_libraries(lusdrender-texture-sampling PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-texture-sampling
    COMMAND $<TARGET_FILE:lusdrender-texture-sampling>
            ${CMAKE_CURRENT_BINARY_DIR}/texture-sampling.ppm)
  set_tests_properties(tool-lusdrender-texture-sampling PROPERTIES
    TIMEOUT 30 LABELS "lusdrender;cpu;materialx;texture")

  # Skinned OBJ (skeleton lines + FBX animation sidecar) at two time codes.
  if(LIGHTUSD_WITH_USDFBX)
    add_test(NAME tool-lusdrender-obj-skel
      COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/obj-skel/render_smoke.py
              $<TARGET_FILE:lusdrender> ${CMAKE_CURRENT_BINARY_DIR}/obj-skel-render)
    set_tests_properties(tool-lusdrender-obj-skel PROPERTIES TIMEOUT 120 LABELS "lusdrender;obj;skel")
  endif()

  # Verified binary32 special values versus MtlxSpec/Binary32Special.lean.
  add_executable(lusdrender-mtlx-vf-special tests/mtlx_vf_special.c)
  target_link_libraries(lusdrender-mtlx-vf-special PRIVATE lightusd_verified_graph_math)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-vf-special PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-mtlx-vf-special
    COMMAND $<TARGET_FILE:lusdrender-mtlx-vf-special>)
  set_tests_properties(tool-lusdrender-mtlx-vf-special PROPERTIES
    TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "lusdrender;cpu;materialx")

  # --energy-mode conservative: certified glass R/T scale never creates energy.
  add_executable(lusdrender-mtlx-cert-energy
    tests/mtlx_cert_energy.c ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-cert-energy PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-cert-energy PRIVATE c_std_11)
  target_compile_definitions(lusdrender-mtlx-cert-energy PRIVATE _POSIX_C_SOURCE=200809L)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-cert-energy PRIVATE m)
  endif()
  if(Threads_FOUND)
    target_link_libraries(lusdrender-mtlx-cert-energy PRIVATE Threads::Threads)
  endif()
  add_test(NAME tool-lusdrender-mtlx-cert-energy
    COMMAND $<TARGET_FILE:lusdrender-mtlx-cert-energy>)
  set_tests_properties(tool-lusdrender-mtlx-cert-energy PROPERTIES
    TIMEOUT 300 LABELS "lusdrender;cpu;material;materialx")

  # --layering graph diagnostic: transmission-only scaling, physical default unchanged.
  add_executable(lusdrender-mtlx-layering-graph
    tests/mtlx_layering_graph.c ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-layering-graph PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-layering-graph PRIVATE c_std_11)
  target_compile_definitions(lusdrender-mtlx-layering-graph PRIVATE _POSIX_C_SOURCE=200809L)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-layering-graph PRIVATE m)
  endif()
  if(Threads_FOUND)
    target_link_libraries(lusdrender-mtlx-layering-graph PRIVATE Threads::Threads)
  endif()
  add_test(NAME tool-lusdrender-mtlx-layering-graph
    COMMAND $<TARGET_FILE:lusdrender-mtlx-layering-graph>)
  set_tests_properties(tool-lusdrender-mtlx-layering-graph PROPERTIES
    TIMEOUT 300 LABELS "lusdrender;cpu;material;materialx")

  # Measured binary32 lobe-evaluation error behind the conservative-mode reserve.
  add_executable(lusdrender-mtlx-f32-lobe-error
    tests/mtlx_f32_lobe_error.c ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-f32-lobe-error PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-f32-lobe-error PRIVATE c_std_11)
  target_compile_definitions(lusdrender-mtlx-f32-lobe-error PRIVATE _POSIX_C_SOURCE=200809L)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-f32-lobe-error PRIVATE m)
  endif()
  if(Threads_FOUND)
    target_link_libraries(lusdrender-mtlx-f32-lobe-error PRIVATE Threads::Threads)
  endif()
  add_test(NAME tool-lusdrender-mtlx-f32-lobe-error
    COMMAND $<TARGET_FILE:lusdrender-mtlx-f32-lobe-error>)
  set_tests_properties(tool-lusdrender-mtlx-f32-lobe-error PROPERTIES
    TIMEOUT 120 LABELS "lusdrender;cpu;materialx")

  # --energy-mode conservative creates no energy for any swept material (sampler estimate).
  add_executable(lusdrender-mtlx-conservative-sweep
    tests/mtlx_conservative_sweep.c ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-conservative-sweep PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-conservative-sweep PRIVATE c_std_11)
  target_compile_definitions(lusdrender-mtlx-conservative-sweep PRIVATE _POSIX_C_SOURCE=200809L)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-conservative-sweep PRIVATE m)
  endif()
  if(Threads_FOUND)
    target_link_libraries(lusdrender-mtlx-conservative-sweep PRIVATE Threads::Threads)
  endif()
  add_test(NAME tool-lusdrender-mtlx-conservative-sweep
    COMMAND $<TARGET_FILE:lusdrender-mtlx-conservative-sweep>)
  set_tests_properties(tool-lusdrender-mtlx-conservative-sweep PROPERTIES
    TIMEOUT 600 LABELS "lusdrender;cpu;material;materialx")

  # Partially transmissive OpenPBR seen from inside: diffuse respects TIR reflection.
  add_executable(lusdrender-mtlx-interior-energy
    tests/mtlx_interior_energy.c ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-interior-energy PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-interior-energy PRIVATE c_std_11)
  target_compile_definitions(lusdrender-mtlx-interior-energy PRIVATE _POSIX_C_SOURCE=200809L)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-interior-energy PRIVATE m)
  endif()
  if(Threads_FOUND)
    target_link_libraries(lusdrender-mtlx-interior-energy PRIVATE Threads::Threads)
  endif()
  add_test(NAME tool-lusdrender-mtlx-interior-energy
    COMMAND $<TARGET_FILE:lusdrender-mtlx-interior-energy>)
  set_tests_properties(tool-lusdrender-mtlx-interior-energy PROPERTIES
    TIMEOUT 300 LABELS "lusdrender;cpu;material;materialx")

  # Thin film on glass: transmission uses 1 - the film Fresnel (no energy creation).
  add_executable(lusdrender-mtlx-film-energy
    tests/mtlx_film_energy.c ${LUSDR_MTLX_BSDF_DIR}/bsdf.c
    ${LUSDR_MTLX_BSDF_DIR}/passive_film.c)
  target_include_directories(lusdrender-mtlx-film-energy PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-film-energy PRIVATE c_std_11)
  target_compile_definitions(lusdrender-mtlx-film-energy PRIVATE _POSIX_C_SOURCE=200809L)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-film-energy PRIVATE m)
  endif()
  if(Threads_FOUND)
    target_link_libraries(lusdrender-mtlx-film-energy PRIVATE Threads::Threads)
  endif()
  add_test(NAME tool-lusdrender-mtlx-film-energy
    COMMAND $<TARGET_FILE:lusdrender-mtlx-film-energy>)
  set_tests_properties(tool-lusdrender-mtlx-film-energy PROPERTIES
    TIMEOUT 300 LABELS "lusdrender;cpu;material;materialx")

  add_executable(lusdrender-mtlx-conductor-mixture
    tests/mtlx_conductor_mixture.c tests/mtlx_texture_stub.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_doc.c ${LUSDR_MTLX_BSDF_DIR}/mtlx_xml.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_eval.c ${LUSDR_MTLX_BSDF_DIR}/color.c
    ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-conductor-mixture PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-conductor-mixture PRIVATE c_std_11)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-conductor-mixture PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-mtlx-conductor-mixture
    COMMAND $<TARGET_FILE:lusdrender-mtlx-conductor-mixture>)
  set_tests_properties(tool-lusdrender-mtlx-conductor-mixture PROPERTIES
    TIMEOUT 30 LABELS "lusdrender;cpu;material;materialx")

  add_executable(lusdrender-mtlx-conductor-response
    tests/mtlx_conductor_response.c ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-conductor-response PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-conductor-response PRIVATE c_std_11)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-conductor-response PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-mtlx-conductor-response
    COMMAND $<TARGET_FILE:lusdrender-mtlx-conductor-response>)
  set_tests_properties(tool-lusdrender-mtlx-conductor-response PROPERTIES
    TIMEOUT 30 LABELS "lusdrender;cpu;material;materialx")

  add_executable(lusdrender-mtlx-volume-lobes
    tests/mtlx_volume_lobes.c tests/mtlx_texture_stub.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_doc.c ${LUSDR_MTLX_BSDF_DIR}/mtlx_xml.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_eval.c ${LUSDR_MTLX_BSDF_DIR}/color.c)
  target_include_directories(lusdrender-mtlx-volume-lobes PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-volume-lobes PRIVATE c_std_11)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-volume-lobes PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-mtlx-volume-lobes
    COMMAND $<TARGET_FILE:lusdrender-mtlx-volume-lobes>)
  set_tests_properties(tool-lusdrender-mtlx-volume-lobes PROPERTIES
    TIMEOUT 30 LABELS "lusdrender;cpu;materialx;volume")

  add_executable(lusdrender-mtlx-sheen-mixture
    tests/mtlx_sheen_mixture.c tests/mtlx_texture_stub.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_doc.c ${LUSDR_MTLX_BSDF_DIR}/mtlx_xml.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_eval.c ${LUSDR_MTLX_BSDF_DIR}/color.c
    ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-sheen-mixture PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-sheen-mixture PRIVATE c_std_11)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-sheen-mixture PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-mtlx-sheen-mixture
    COMMAND $<TARGET_FILE:lusdrender-mtlx-sheen-mixture>)
  set_tests_properties(tool-lusdrender-mtlx-sheen-mixture PROPERTIES
    TIMEOUT 30 LABELS "lusdrender;cpu;material;materialx")

  # Adversarially deep MaterialX graphs and XML must not overflow the stack.
  add_executable(lusdrender-mtlx-deep-graph
    tests/mtlx_deep_graph.c
    tests/mtlx_texture_stub.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_doc.c ${LUSDR_MTLX_BSDF_DIR}/mtlx_xml.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_eval.c ${LUSDR_MTLX_BSDF_DIR}/color.c
    ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-deep-graph PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-deep-graph PRIVATE c_std_11)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-deep-graph PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-mtlx-deep-graph
    COMMAND $<TARGET_FILE:lusdrender-mtlx-deep-graph>)
  # Building and parsing the 50,000-node graph can exceed a minute on CI hosts.
  set_tests_properties(tool-lusdrender-mtlx-deep-graph PROPERTIES
    TIMEOUT 180 LABELS "lusdrender;cpu;material;materialx")

  add_executable(lusdrender-mtlx-diffuse-mixture
    tests/mtlx_diffuse_mixture.c
    tests/mtlx_texture_stub.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_doc.c ${LUSDR_MTLX_BSDF_DIR}/mtlx_xml.c
    ${LUSDR_MTLX_BSDF_DIR}/mtlx_eval.c ${LUSDR_MTLX_BSDF_DIR}/color.c
    ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-mtlx-diffuse-mixture PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-mtlx-diffuse-mixture PRIVATE c_std_11)
  if(NOT WIN32)
    target_link_libraries(lusdrender-mtlx-diffuse-mixture PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-mtlx-diffuse-mixture
    COMMAND $<TARGET_FILE:lusdrender-mtlx-diffuse-mixture>)
  set_tests_properties(tool-lusdrender-mtlx-diffuse-mixture PROPERTIES
    TIMEOUT 30 LABELS "lusdrender;cpu;material;materialx")

  add_executable(lusdrender-bsdf-rough-diffuse
    tests/bsdf_rough_diffuse.c ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-bsdf-rough-diffuse PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-bsdf-rough-diffuse PRIVATE c_std_11)
  if(NOT WIN32)
    target_link_libraries(lusdrender-bsdf-rough-diffuse PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-bsdf-rough-diffuse
    COMMAND $<TARGET_FILE:lusdrender-bsdf-rough-diffuse>)
  set_tests_properties(tool-lusdrender-bsdf-rough-diffuse PROPERTIES
    TIMEOUT 30 LABELS "lusdrender;cpu;material;materialx")

  add_executable(lusdrender-bsdf-eon-response
    tests/bsdf_eon_response.c ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-bsdf-eon-response PRIVATE ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-bsdf-eon-response PRIVATE c_std_11)
  if(NOT WIN32)
    target_link_libraries(lusdrender-bsdf-eon-response PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-bsdf-eon-response
    COMMAND $<TARGET_FILE:lusdrender-bsdf-eon-response>)
  set_tests_properties(tool-lusdrender-bsdf-eon-response PROPERTIES
    TIMEOUT 30 LABELS "lusdrender;cpu;material;materialx")

  add_executable(lusdrender-bsdf-white-furnace
    tests/bsdf_white_furnace.c
    ${LUSDR_MTLX_BSDF_DIR}/bsdf.c ${LUSDR_MTLX_BSDF_DIR}/certified_bsdf.c)
  target_include_directories(lusdrender-bsdf-white-furnace PRIVATE
    ${LUSDR_MTLX_BSDF_DIR})
  target_compile_features(lusdrender-bsdf-white-furnace PRIVATE c_std_11)
  if(UNIX)
    target_link_libraries(lusdrender-bsdf-white-furnace PRIVATE m)
  endif()
  add_test(NAME tool-lusdrender-bsdf-white-furnace
    COMMAND $<TARGET_FILE:lusdrender-bsdf-white-furnace>)
  set_tests_properties(tool-lusdrender-bsdf-white-furnace PROPERTIES
    TIMEOUT 30 LABELS "lusdrender;cpu;material;white-furnace")

  if(LIGHTUSD_PYTHON_EXECUTABLE)
    set(LUSDR_PYTHON "${LIGHTUSD_PYTHON_EXECUTABLE}")
  else()
    find_program(LUSDR_PYTHON NAMES python3 python)
  endif()
  if(LUSDR_PYTHON)
    add_test(NAME tool-lusdrender-host-translator
             COMMAND ${LUSDR_PYTHON}
                     ${CMAKE_CURRENT_SOURCE_DIR}/check_host_translator.py
                     "$<TARGET_FILE:lusdrender-host-translator>"
                     "$<TARGET_FILE:lusdrender>"
                     ${CMAKE_BINARY_DIR}/tools/lusdrender)
    set_tests_properties(tool-lusdrender-host-translator PROPERTIES
                         TIMEOUT 300 LABELS "lusdrender;cpu")
    add_test(NAME tool-lusdrender-usdrecord-sidedness
             COMMAND ${LUSDR_PYTHON}
                     ${CMAKE_CURRENT_SOURCE_DIR}/check_usdrecord_sidedness.py
                     "$<TARGET_FILE:lusdrender>"
                     ${CMAKE_BINARY_DIR}/tools/lusdrender)
    set_tests_properties(tool-lusdrender-usdrecord-sidedness PROPERTIES
                         TIMEOUT 300 LABELS "lusdrender;cpu")
    add_test(NAME tool-lusdrender-usdrecord-look
             COMMAND ${LUSDR_PYTHON}
                     ${CMAKE_CURRENT_SOURCE_DIR}/check_usdrecord_look.py
                     "$<TARGET_FILE:lusdrender>"
                     ${CMAKE_BINARY_DIR}/tools/lusdrender)
    set_tests_properties(tool-lusdrender-usdrecord-look PROPERTIES
                         TIMEOUT 300 LABELS "lusdrender;cpu")
    add_test(NAME tool-lusdrender-mcp
             COMMAND ${LUSDR_PYTHON}
                     ${CMAKE_CURRENT_SOURCE_DIR}/check_mcp.py
                     "$<TARGET_FILE:lusdrender>"
                     ${CMAKE_BINARY_DIR}/tools/lusdrender)
    set_tests_properties(tool-lusdrender-mcp PROPERTIES
                         TIMEOUT 600 LABELS "lusdrender;cpu")
    add_test(NAME tool-lusdrender-frames-update
             COMMAND ${LUSDR_PYTHON}
                     ${CMAKE_CURRENT_SOURCE_DIR}/check_frames_update.py
                     "$<TARGET_FILE:lusdrender>"
                     ${CMAKE_BINARY_DIR}/tools/lusdrender)
    set_tests_properties(tool-lusdrender-frames-update PROPERTIES
                         TIMEOUT 600 LABELS "lusdrender;cpu")
    add_test(NAME tool-lusdrender-usdrecord-aovs
             COMMAND ${LUSDR_PYTHON}
                     ${CMAKE_CURRENT_SOURCE_DIR}/check_usdrecord_aovs.py
                     "$<TARGET_FILE:lusdrender>"
                     ${CMAKE_BINARY_DIR}/tools/lusdrender)
    set_tests_properties(tool-lusdrender-usdrecord-aovs PROPERTIES
                         TIMEOUT 300 LABELS "lusdrender;cpu")
    if(TARGET lusdcat)
      # Deeply nested scenes (prim/variant nesting, ~1000-level composed
      # namespace) must fail cleanly or load, not overflow the stack.
      add_test(NAME tool-lusdrender-stack-depth
               COMMAND ${LUSDR_PYTHON}
                       ${CMAKE_CURRENT_SOURCE_DIR}/check_stack_depth.py
                       "$<TARGET_FILE:lusdcat>" "$<TARGET_FILE:lusdrender>"
                       ${CMAKE_BINARY_DIR}/tools/lusdrender)
      set_tests_properties(tool-lusdrender-stack-depth PROPERTIES
                           TIMEOUT 600 LABELS "lusdrender;cpu")
    endif()
    if(WIN32 AND LUSDRENDER_WITH_D3D11 AND LUSDRENDER_WITH_D3D12 AND
       LUSDRENDER_WITH_VULKAN)
      add_test(NAME tool-lusdrender-d3d-parity
               COMMAND ${LUSDR_PYTHON}
                       ${CMAKE_CURRENT_SOURCE_DIR}/check_d3d_parity.py
                       "$<TARGET_FILE:lusdrender>"
                       ${CMAKE_BINARY_DIR}/tools/lusdrender)
      set_tests_properties(tool-lusdrender-d3d-parity PROPERTIES
                           TIMEOUT 600 SKIP_RETURN_CODE 77 LABELS "lusdrender;gpu")
    endif()
  endif()
  if(TARGET lusdrender AND LUSDR_PYTHON)
    add_test(NAME tool-view-control-headless
      COMMAND ${LUSDR_PYTHON} -m unittest discover
              -s ${PROJECT_SOURCE_DIR}/tools/view_control -p test_headless.py)
    set_tests_properties(tool-view-control-headless PROPERTIES
      TIMEOUT 30 WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
      LABELS "tools;headless;mcp")
    # MuJoCo consumer matrix (source MJCF vs converted USD). Skips (77) unless
    # LIGHTUSD_MUJOCO_WORKER / LIGHTUSD_MUJOCO_USD_PLUGIN point at a build made by
    # tools/view_control/setup_mujoco_usd.sh.
    add_test(NAME tool-mujoco-usd-matrix
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/view_control/check_mujoco_usd_matrix.py)
    set_tests_properties(tool-mujoco-usd-matrix PROPERTIES
      TIMEOUT 600 SKIP_RETURN_CODE 77 WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
      LABELS "tools;physics;mujoco")
    set(LUSDR_SPARSE_QJS_ARG)
    if(LIGHTUSD_WITH_QJS)
      set(LUSDR_SPARSE_QJS_ARG --with-qjs)
    endif()
    # Blender Cycles Gaussian splat kernel port (--gsplat-kernel cycles).
    # The compare test skips (77) unless LIGHTUSD_BLENDER names Blender 5.3+.
    add_test(NAME tool-lusdrender-gsplat-cycles-smoke
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tests/gsplat/check_cycles_compare.py
              "$<TARGET_FILE:lusdrender>" smoke)
    set_tests_properties(tool-lusdrender-gsplat-cycles-smoke PROPERTIES
                         TIMEOUT 120 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;gsplat")
    add_test(NAME tool-lusdrender-gsplat-blender-roundtrip
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tests/gsplat/check_cycles_compare.py
              "$<TARGET_FILE:lusdrender>" roundtrip)
    set_tests_properties(tool-lusdrender-gsplat-blender-roundtrip PROPERTIES
                         TIMEOUT 900 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;gsplat;blender")
    add_test(NAME tool-lusdrender-gsplat-cycles-blender
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tests/gsplat/check_cycles_compare.py
              "$<TARGET_FILE:lusdrender>" compare)
    set_tests_properties(tool-lusdrender-gsplat-cycles-blender PROPERTIES
                         TIMEOUT 600 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;gsplat;blender")
    add_test(NAME tool-lusdrender-gsplat-blender-variants
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tests/gsplat/check_cycles_compare.py
              "$<TARGET_FILE:lusdrender>" variants)
    set_tests_properties(tool-lusdrender-gsplat-blender-variants PROPERTIES
                         TIMEOUT 1800 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;gsplat;blender")
    # Mixed mesh + splat scene: splat shadows, camera-ray transmittance and
    # splat emission lighting a Lambert plane, against Blender direct light.
    add_test(NAME tool-lusdrender-gsplat-blender-mixed
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tests/gsplat/check_mixed_scene.py
              "$<TARGET_FILE:lusdrender>")
    set_tests_properties(tool-lusdrender-gsplat-blender-mixed PROPERTIES
                         TIMEOUT 1800 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;gsplat;blender")
    add_test(NAME tool-lusdrender-gsplat-blender-mixed-motion
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tests/gsplat/check_mixed_scene.py
              "$<TARGET_FILE:lusdrender>" --motion)
    set_tests_properties(tool-lusdrender-gsplat-blender-mixed-motion PROPERTIES
                         TIMEOUT 1800 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;gsplat;blender")
    add_test(NAME tool-lusdrender-gsplat-blender-mixed-camera-motion
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tests/gsplat/check_mixed_scene.py
              "$<TARGET_FILE:lusdrender>" --camera-motion)
    set_tests_properties(tool-lusdrender-gsplat-blender-mixed-camera-motion PROPERTIES
                         TIMEOUT 1800 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;gsplat;blender")
    # Scene -> gsplat fast preset: cold hotel_01 conversion within 10 s and a
    # non-blank render (skips unless -DLIGHTUSD_PRESET_SCENE names the scene).
    # Serial: it is a timing budget.
    # PointInstancer prototypes under an invisible scope are still drawn by the
    # instancer (full Caldera terrain clutter).
    if(TARGET lusdpreview)
      add_test(NAME tool-lusdpreview-sharded-replay
        COMMAND ${LUSDR_PYTHON}
                "${PROJECT_SOURCE_DIR}/tools/lusdpreview/check-sharded-replay.py"
                $<TARGET_FILE:lusdpreview>
                "${PROJECT_SOURCE_DIR}/tests/usda/preview-instancer-invisible-protos.usda")
      set_tests_properties(tool-lusdpreview-sharded-replay PROPERTIES
                           TIMEOUT 180 LABELS "lusdpreview")
      add_test(NAME tool-lusdpreview-instancer-invisible-protos
        COMMAND sh -c "rm -rf \"$2\" && \"$1\" \"$3\" \"$2\" --preset fast --refresh --preview-cache-dir \"$2.cache\""
                lusdpreview-protos
                $<TARGET_FILE:lusdpreview>
                "${CMAKE_CURRENT_BINARY_DIR}/preview-instancer-invisible-protos-out"
                "${PROJECT_SOURCE_DIR}/tests/usda/preview-instancer-invisible-protos.usda")
      set_tests_properties(tool-lusdpreview-instancer-invisible-protos PROPERTIES
                           PASS_REGULAR_EXPRESSION "instances=3 samples=96 "
                           FAIL_REGULAR_EXPRESSION "skipped:;preview failed"
                           TIMEOUT 60 LABELS "lusdpreview")
    endif()
    set(LIGHTUSD_PRESET_SCENE "" CACHE FILEPATH
        "Scene for the fast-preset timing test (Caldera hotel_01.usd)")
    if(TARGET lusdpreview)
      add_test(NAME tool-lusdpreview-fast-preset-timing
        COMMAND ${CMAKE_COMMAND} -E env "LIGHTUSD_PRESET_SCENE=${LIGHTUSD_PRESET_SCENE}"
                ${LUSDR_PYTHON}
                ${PROJECT_SOURCE_DIR}/tools/lusdpreview/check-preset-timing.py
                "$<TARGET_FILE:lusdpreview>" "$<TARGET_FILE:lusdrender>")
      set_tests_properties(tool-lusdpreview-fast-preset-timing PROPERTIES
                           TIMEOUT 600 SKIP_RETURN_CODE 77 RUN_SERIAL TRUE
                           LABELS "lusdpreview;timing")
    endif()
    # Mixed scenes against checked-in Blender references (no Blender).
    foreach(_gs_mix "" "--motion" "--camera-motion")
      string(REPLACE "--" "-" _gs_mix_name "${_gs_mix}")
      add_test(NAME tool-lusdrender-gsplat-mixed-refs${_gs_mix_name}
        COMMAND ${LUSDR_PYTHON}
                ${PROJECT_SOURCE_DIR}/tests/gsplat/check_mixed_scene.py
                "$<TARGET_FILE:lusdrender>" ${_gs_mix} --refs)
      set_tests_properties(tool-lusdrender-gsplat-mixed-refs${_gs_mix_name}
                           PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77
                           LABELS "lusdrender;cpu;gsplat")
      foreach(_backend vk hip)
        add_test(NAME tool-lusdrender-gsplat-mixed-refs${_gs_mix_name}-${_backend}
          COMMAND ${LUSDR_PYTHON}
                  ${PROJECT_SOURCE_DIR}/tests/gsplat/check_mixed_scene.py
                  "$<TARGET_FILE:lusdrender>" ${_gs_mix} --refs --backend ${_backend})
        set_tests_properties(tool-lusdrender-gsplat-mixed-refs${_gs_mix_name}-${_backend}
                             PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77
                             LABELS "lusdrender;gpu;gsplat" RESOURCE_LOCK lightusd_gpu_device)
      endforeach()
    endforeach()
    # The variants against checked-in Blender references (tests/gsplat/refs):
    # runs without Blender. Regenerate the references with
    # check_cycles_compare.py LUSDRENDER variants --write-refs --lusdcat LUSDCAT.
    add_test(NAME tool-lusdrender-gsplat-cycles-refs
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tests/gsplat/check_cycles_compare.py
              "$<TARGET_FILE:lusdrender>" refs)
    set_tests_properties(tool-lusdrender-gsplat-cycles-refs PROPERTIES
                         TIMEOUT 900 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;gsplat")
    # The same checks through the LightRT Vulkan / HIP splat kernels (skip
    # when the backend has no device).
    foreach(_gs_backend vk hip)
      add_test(NAME tool-lusdrender-gsplat-cycles-refs-${_gs_backend}
        COMMAND ${LUSDR_PYTHON}
                ${PROJECT_SOURCE_DIR}/tests/gsplat/check_cycles_compare.py
                "$<TARGET_FILE:lusdrender>" refs --backend ${_gs_backend})
      set_tests_properties(tool-lusdrender-gsplat-cycles-refs-${_gs_backend}
                           PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77
                           LABELS "lusdrender;gpu;gsplat")
      add_test(NAME tool-lusdrender-gsplat-cycles-smoke-${_gs_backend}
        COMMAND ${LUSDR_PYTHON}
                ${PROJECT_SOURCE_DIR}/tests/gsplat/check_cycles_compare.py
                "$<TARGET_FILE:lusdrender>" smoke --backend ${_gs_backend})
      set_tests_properties(tool-lusdrender-gsplat-cycles-smoke-${_gs_backend}
                           PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77
                           LABELS "lusdrender;gpu;gsplat")
      add_test(NAME tool-lusdrender-gsplat-blender-roundtrip-${_gs_backend}
        COMMAND ${LUSDR_PYTHON}
                ${PROJECT_SOURCE_DIR}/tests/gsplat/check_cycles_compare.py
                "$<TARGET_FILE:lusdrender>" roundtrip --backend ${_gs_backend})
      set_tests_properties(tool-lusdrender-gsplat-blender-roundtrip-${_gs_backend}
                           PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77
                           LABELS "lusdrender;gpu;gsplat;blender")
    endforeach()
    add_test(
      NAME tool-lusdrender-sparse-volume-cpu
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_sparse_volume.py
              "$<TARGET_FILE:lusdrender>" ${LUSDR_SPARSE_QJS_ARG})
    set_tests_properties(tool-lusdrender-sparse-volume-cpu PROPERTIES
                         TIMEOUT 180 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;volume")
    add_test(NAME tool-lusdrender-materialx-volume-cpu
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_materialx_volume.py
              "$<TARGET_FILE:lusdrender>")
    set_tests_properties(tool-lusdrender-materialx-volume-cpu PROPERTIES
                         TIMEOUT 180 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;volume;materialx")
    add_test(NAME tool-lusdrender-instanced-back-faces
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_instanced_back_faces.py
              "$<TARGET_FILE:lusdrender>"
              ${CMAKE_BINARY_DIR}/tools/lusdrender/instanced-back-faces)
    set_tests_properties(tool-lusdrender-instanced-back-faces PROPERTIES
                         TIMEOUT 60 LABELS "lusdrender;cpu;instancing;regression")
    add_test(NAME tool-lusdrender-instanced-back-faces-vk
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_instanced_back_faces.py
              "$<TARGET_FILE:lusdrender>"
              ${CMAKE_BINARY_DIR}/tools/lusdrender/instanced-back-faces-vk vulkan)
    set_tests_properties(tool-lusdrender-instanced-back-faces-vk PROPERTIES
                         TIMEOUT 180 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;gpu;vkr;instancing;regression")
    # Skipped without such a device.
    foreach(gpu cuda vkr)
      add_test(NAME tool-lusdrender-path-surfaces-${gpu}
        COMMAND ${LUSDR_PYTHON}
                ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_gpu_path_surfaces.py
                "$<TARGET_FILE:lusdrender>"
                ${CMAKE_BINARY_DIR}/tools/lusdrender/path-surfaces-${gpu} -${gpu})
      set_tests_properties(tool-lusdrender-path-surfaces-${gpu} PROPERTIES
                           TIMEOUT 300 SKIP_RETURN_CODE 77
                           LABELS "lusdrender;gpu;${gpu};material;regression")
    endforeach()
    # Needs LRT_VDB_SAMPLES (the OpenVDB sample files); skipped without.
    add_test(NAME tool-lusdrender-volume-path-cpu
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_volume_path.py
              "$<TARGET_FILE:lusdrender>")
    set_tests_properties(tool-lusdrender-volume-path-cpu PROPERTIES
                         TIMEOUT 300 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;volume;materialx")
    add_test(
      NAME tool-lusdrender-smoke
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_lusdrender_smoke.py
              "$<TARGET_FILE:lusdrender>"
              ${PROJECT_SOURCE_DIR}
              ${CMAKE_BINARY_DIR}/tools/lusdrender
    )
    # This smoke mixes CPU assertions with optional HIP/Vulkan requests, so
    # exclude it from explicitly CPU-only profiles even when those backends
    # happen to be installed on the test host.
    set_tests_properties(tool-lusdrender-smoke PROPERTIES
                         LABELS "lusdrender;cpu;gpu")

    add_test(
      NAME tool-lusdrender-analytic-primitives
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_analytic_primitives.py
              "$<TARGET_FILE:lusdrender>"
              ${CMAKE_BINARY_DIR}/tools/lusdrender/analytic-primitives)
    set_tests_properties(tool-lusdrender-analytic-primitives PROPERTIES
                         TIMEOUT 90 LABELS "lusdrender;cpu;geometry;regression")

    add_test(
      NAME tool-lusdrender-cpu-preview-opacity
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_cpu_preview_opacity.py
              "$<TARGET_FILE:lusdrender>"
              ${CMAKE_BINARY_DIR}/tools/lusdrender/cpu-preview-opacity)
    set_tests_properties(tool-lusdrender-cpu-preview-opacity PROPERTIES
                         TIMEOUT 60 LABELS "lusdrender;cpu;material;regression")

    # MaterialX-in-MTL (tinyobjloader mtlx-mtl.md): .mtlx -> mtl lines ->
    # tobj_mtlx -> .mtlx renders pixel-identically, and the OBJ importer's
    # UsdShade network renders like the .mtlx bound through a USD reference.
    add_executable(lusdr_mtlx_mtl_dump
                   ${PROJECT_SOURCE_DIR}/tests/mtlx-mtl/mtlx_dump.c
                   ${PROJECT_SOURCE_DIR}/src/external/tinyobjloader-c/tobj_mtlx.c)
    target_include_directories(lusdr_mtlx_mtl_dump PRIVATE ${PROJECT_SOURCE_DIR}/src)
    add_test(
      NAME tool-lusdrender-mtlx-mtl
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tests/mtlx-mtl/run_mtlx_mtl.py --usd
              --lusdrender "$<TARGET_FILE:lusdrender>"
              --mtlx-dump "$<TARGET_FILE:lusdr_mtlx_mtl_dump>"
              --mtlx2mtl ${PROJECT_SOURCE_DIR}/tests/mtlx-mtl/mtlx2mtl.py
              --size 48 --samples 1
              ${PROJECT_SOURCE_DIR}/data/materialx/StandardSurface/standard_surface_copper.mtlx
              ${PROJECT_SOURCE_DIR}/data/materialx/StandardSurface/standard_surface_brass_tiled.mtlx
              ${PROJECT_SOURCE_DIR}/data/materialx/StandardSurface/standard_surface_greysphere_calibration.mtlx
              ${PROJECT_SOURCE_DIR}/data/materialx/StandardSurface/standard_surface_wood_tiled.mtlx
              ${PROJECT_SOURCE_DIR}/data/materialx/UsdPreviewSurface/usd_preview_surface_gold.mtlx
              ${PROJECT_SOURCE_DIR}/web/demo/public/assets/mtlx/open_pbr_red_metal.mtlx)
    set_tests_properties(tool-lusdrender-mtlx-mtl PROPERTIES
                         TIMEOUT 300 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;cpu;materialx;mtlx;obj")

    add_test(
      NAME tool-lusdrender-materialx-cpu-graph
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_materialx_cpu_graph.py
              "$<TARGET_FILE:lusdrender>" ${PROJECT_SOURCE_DIR})
    set_tests_properties(tool-lusdrender-materialx-cpu-graph PROPERTIES
                         TIMEOUT 45 LABELS "lusdrender;cpu;materialx;graph")

    add_test(
      NAME tool-lusdrender-materialx-validation
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_materialx_validation.py
              "$<TARGET_FILE:lusdrender>" ${PROJECT_SOURCE_DIR}
              ${CMAKE_BINARY_DIR}/tools/lusdrender/materialx-validation)
    set_tests_properties(tool-lusdrender-materialx-validation PROPERTIES
                         TIMEOUT 45 LABELS "lusdrender;cpu;materialx;validation")

    add_test(
      NAME tool-lusdrender-materialx-flake-parity
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_materialx_flake_parity.py
              "$<TARGET_FILE:lusdrender>")
    set_tests_properties(tool-lusdrender-materialx-flake-parity PROPERTIES
                         TIMEOUT 100 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;gpu;materialx;graph;parity")

    add_test(
      NAME tool-lusdrender-materialx-projection-parity
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_materialx_projection_parity.py
              "$<TARGET_FILE:lusdrender>")
    set_tests_properties(tool-lusdrender-materialx-projection-parity PROPERTIES
                         TIMEOUT 100 SKIP_RETURN_CODE 77
                         LABELS "lusdrender;gpu;materialx;graph;parity")

    # The legacy (eager tydra) path handles every .usda/.usdz; it used to drop
    # every UsdUVTexture and render a flat constant base color.
    add_test(
      NAME tool-lusdrender-legacy-texture
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_legacy_texture.py
              "$<TARGET_FILE:lusdrender>"
              ${PROJECT_SOURCE_DIR}
              ${CMAKE_BINARY_DIR}/tools/lusdrender
    )
    set_tests_properties(tool-lusdrender-legacy-texture
                         PROPERTIES SKIP_RETURN_CODE 77)

    add_test(
      NAME tool-lusdrender-colorspace-regression
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_colorspace_regression.py
              "$<TARGET_FILE:lusdrender>"
              ${PROJECT_SOURCE_DIR}
              --output ${CMAKE_BINARY_DIR}/tools/lusdrender/colorspace-regression
    )
    set_tests_properties(tool-lusdrender-colorspace-regression
                         PROPERTIES SKIP_RETURN_CODE 77)

    # Analytic oracle for the usd-assets ColorSpaceTests/UsdPreviewSurface tile grid
    # (all 25 tiles must equal the asset's stated {200,100,50}); skips (77)
    # without the usd-assets checkout or a Vulkan renderer.
    add_test(
      NAME tool-lusdrender-uvtexture-colorspace-tiles
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_uvtexture_colorspace_tiles.py
              "$<TARGET_FILE:lusdrender>"
              --output ${CMAKE_BINARY_DIR}/tools/lusdrender/uvtexture-colorspace-tiles
    )
    set_tests_properties(tool-lusdrender-uvtexture-colorspace-tiles
                         PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240
                         LABELS "lusdrender;gpu;colorspace")

    # Vulkan descriptor-path Ptex oracle: a real Island quad mesh rendered with
    # -vkr, every visible pixel's base colour checked against OpenPtex. Skips (77)
    # without the Island corpus, OpenPtex sources (LIGHTUSD_PTEX_INCLUDE), g++ or
    # Vulkan.
    add_test(
      NAME tool-lusdrender-vkr-ptex-openptex
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_vkr_ptex.py
              "$<TARGET_FILE:lusdrender>"
              --output ${CMAKE_BINARY_DIR}/tools/lusdrender/vkr-ptex-openptex
    )
    set_tests_properties(tool-lusdrender-vkr-ptex-openptex
                         PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 900
                         LABELS "lusdrender;gpu;ptex")

    # -autoframe on a FLAT scene (a quad / ground plane) used to frame it exactly
    # edge-on and render black.
    add_test(
      NAME tool-lusdrender-autoframe-flat
      COMMAND ${LUSDR_PYTHON}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_autoframe_flat.py
              "$<TARGET_FILE:lusdrender>"
              ${PROJECT_SOURCE_DIR}
              ${CMAKE_BINARY_DIR}/tools/lusdrender
    )
    set_tests_properties(tool-lusdrender-autoframe-flat
                         PROPERTIES SKIP_RETURN_CODE 77)
  endif()

  # lusdrender's shell regressions in tools/lusdrender/tests/. These existed for
  # a long time with NO add_test() anywhere, so nothing ran them and the docs
  # cited ctest names that did not resolve; run-degraded-material.sh had been
  # segfaulting (infinite MtlxConverter <-> ConvertMaterial recursion) unnoticed.
  # Each takes the binary as $1 and exits 77 to skip.
  #
  # Only the hermetic ones are registered: run-gpu-render.sh needs a GPU, and
  # run-large-scene-profiles.sh / run-material-resolver.sh /
  # run-alpha-blend-sort-external.sh need external multi-GB asset corpora.
  #
  # bash is required (Git Bash/WSL on Windows). Without this find_program guard
  # -- mirroring LUSDR_PYTHON's guard on the smoke tests above -- ctest can't
  # find/launch the COMMAND at all on a native Windows box with neither on
  # PATH, which fails hard rather than the intended SKIP_RETURN_CODE 77 skip
  # (that property only takes effect once the test process actually runs).
  find_program(LUSDR_BASH NAMES bash)
  if(TARGET lusdrender AND LUSDR_BASH)
    add_test(
      NAME tool-lusdrender-gpu-render
      COMMAND ${LIGHTUSD_BASH_CMD}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/tests/run-gpu-render.sh
              "$<TARGET_FILE:lusdrender>")
    set_tests_properties(tool-lusdrender-gpu-render PROPERTIES
                         SKIP_RETURN_CODE 77 LABELS "lusdrender;gpu;rt;materialx;openpbr")
    if(LUSDR_PYTHON)
      add_test(
        NAME tool-lusdrender-materialx-openpbr-parity
        COMMAND ${LUSDR_PYTHON}
                ${PROJECT_SOURCE_DIR}/tools/lusdrender/check_materialx_openpbr_parity.py
                "$<TARGET_FILE:lusdrender>" ${PROJECT_SOURCE_DIR})
      set_tests_properties(tool-lusdrender-materialx-openpbr-parity PROPERTIES
                           SKIP_RETURN_CODE 77
                           TIMEOUT 180
                           RESOURCE_LOCK lusdview_semantic_gpu
                           LABELS "lusdrender;gpu;rt;materialx;openpbr;parity")
      add_test(
        NAME tool-lusdrender-openpbr-subsurface
        COMMAND ${LUSDR_PYTHON}
                ${PROJECT_SOURCE_DIR}/tests/feat/openpbr-furnace/check_subsurface.py
                "$<TARGET_FILE:lusdrender>"
                "${CMAKE_CURRENT_BINARY_DIR}/subsurface-check")
      set_tests_properties(tool-lusdrender-openpbr-subsurface PROPERTIES
                           SKIP_RETURN_CODE 77
                           TIMEOUT 240
                           LABELS "lusdrender;cpu;materialx;openpbr")
      # Analytic white-furnace response on the CPU and Vulkan raster paths.
      # Exposes the OpenPBR sphere set to ctest without requiring OpenUSD.
      add_test(
        NAME tool-lusdrender-openpbr-furnace
        COMMAND ${LUSDR_PYTHON}
                ${PROJECT_SOURCE_DIR}/tests/feat/openpbr-furnace/check_lusdrender.py
                --lusdrender "$<TARGET_FILE:lusdrender>" --require-gpu)
      set_tests_properties(tool-lusdrender-openpbr-furnace PROPERTIES
                           SKIP_RETURN_CODE 77
                           TIMEOUT 900
                           RESOURCE_LOCK lusdview_semantic_gpu
                           LABELS "lusdrender;gpu;raster;materialx;openpbr;furnace")
    endif()
    set(LUSDR_SHELL_TESTS
        backplate
        backface-material
        camera-modes
        cli-robustness
        gpu-test-status
        cmyk-jpeg-texture
        degraded-material
        diagnostic-material
        diagnostic-material-gpu
        diagnostic-opacity
        diagnostic-opacity-chunks-gpu
        diagnostic-opacity-cpu-chunks
        diagnostic-opacity-gpu
        dome-format
        dome-ibl-gpu
        double-sided-cull
        frames-framespec
        geomsubset-materials
        hermite-curves
        mixed-flat-curve-gpu
        ibl-specular-bound
        instancer-invisible-ids
        instancer-orientation
        light-double-count
        light-normalize
        light-shadow-enable
        material-shading-bsdf-sample
        mesh-light-gaps
        mtlx-usdz-texture-equivalence
        mtlx-usdz-udim-equivalence
        opacity-texture-alpha
        payload-mask
        ribbon-curves
        curve-primvar-counts
        curve-mem-profile
        curve-filter
        purpose-filtering
        purpose-visibility
        shaped-area-lights
        sphere-light-nee
        subdivision-schemes
        subd-direct
        textureless-dome
        texture-value-modifiers
        texture-value-modifiers-gpu
        texture-chunk-uvs-gpu
        timecode-blendshape-animation
        timecode-normals-animation
        capture-normals
        timecode-points-animation
        timecode-transform-animation
        transparency
        usdrender-settings
        usdz-texture-equivalence
        uv-set-routing
        gaussian-carrier-dispatch
        gaussian-schema-aliases
        vk-instanced-lifetime
        vk-data-aovs
        vk-instanced-curves
        vk-blas-batches
        vk-ray-tiling)
    foreach(t ${LUSDR_SHELL_TESTS})
      add_test(
        NAME tool-lusdrender-${t}
        COMMAND ${LIGHTUSD_BASH_CMD}
                ${PROJECT_SOURCE_DIR}/tools/lusdrender/tests/run-${t}.sh
                "$<TARGET_FILE:lusdrender>"
      )
      set_tests_properties(tool-lusdrender-${t} PROPERTIES SKIP_RETURN_CODE 77)
      if(t MATCHES "gpu|^vk-blas-batches$|^vk-instanced-curves$|^vk-data-aovs$|^vk-instanced-lifetime$|^vk-ray-tiling$|^hermite-curves$|^gaussian-carrier-dispatch$")
        set_tests_properties(tool-lusdrender-${t} PROPERTIES
                             LABELS "lusdrender;gpu")
      else()
        set_tests_properties(tool-lusdrender-${t} PROPERTIES
                             LABELS "lusdrender;cpu")
      endif()
    endforeach()

    # run-material-resolver.sh takes the binary via $LUSDRENDER (its positional
    # args are options) and skips itself when USD_ASSETS_ROOT is unset, so it is
    # safe to register: it runs on machines that have the corpus, skips on those
    # that don't. README.md already told people to run it by this ctest name.
    add_test(
      NAME tool-lusdrender-material-resolver
      COMMAND ${LIGHTUSD_BASH_CMD} ${PROJECT_SOURCE_DIR}/tools/lusdrender/tests/run-material-resolver.sh
    )
    set_tests_properties(tool-lusdrender-material-resolver
                         PROPERTIES SKIP_RETURN_CODE 77
                         ENVIRONMENT "LUSDRENDER=$<TARGET_FILE:lusdrender>")

    add_test(
      NAME tool-lusdrender-alpha-blend-sort-external
      COMMAND ${LIGHTUSD_BASH_CMD}
              ${PROJECT_SOURCE_DIR}/tools/lusdrender/tests/run-alpha-blend-sort-external.sh
              "$<TARGET_FILE:lusdrender>"
    )
    set_tests_properties(tool-lusdrender-alpha-blend-sort-external
                         PROPERTIES SKIP_RETURN_CODE 77)
  endif()
endif()

if(LIGHTUSD_BUILD_TESTS AND LIGHTUSD_WITH_QJS AND LUSDR_PYTHON)
  add_test(NAME tool-lusdrender-qjs
    COMMAND ${LUSDR_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/check_qjs.py
      $<TARGET_FILE:lusdrender>)
  set_tests_properties(tool-lusdrender-qjs PROPERTIES LABELS "tools;scripting;core" TIMEOUT 120)
endif()
