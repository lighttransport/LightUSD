# lusdview - OpenGL/Vulkan USD viewer example.
# Configured from the top-level lightusd CMake, so PROJECT_SOURCE_DIR is the
# lightusd repo root.

set(EXAMPLE_TARGET "lusdview")
set(COMMON_DIR ${PROJECT_SOURCE_DIR}/examples/common)

# ---------------------------------------------------------------------------
# Dependencies
# ---------------------------------------------------------------------------
set(OpenGL_GL_PREFERENCE GLVND)
find_package(OpenGL REQUIRED)

# Bundled GLFW (guard against another example also adding it).
if(NOT TARGET glfw)
  set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
  set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
  add_subdirectory(${COMMON_DIR}/glfw-3.3.6 ${CMAKE_BINARY_DIR}/_deps/lusdview-glfw EXCLUDE_FROM_ALL)
endif()

# Vulkan backend. Entry points are resolved at runtime via the vendored volk
# meta-loader (examples/common/volk) — we do NOT link the Vulkan SDK loader, so
# no find_package(Vulkan) / Vulkan::Vulkan dependency. Only a build-time glslang
# is needed to compile the GLSL shaders to SPIR-V; if it is missing the Vulkan
# backend is skipped and the app builds GL-only.
#
# find_package(Vulkan) is still probed (QUIET) purely so vulkan.cmake can fall
# back to the SDK's glslangValidator when no local/system one is found.
option(LIGHTUSD_WITH_ZSTD_COMPRESSION
       "Enable Zstd-supercompressed KTX2 upload in the viewer" ON)
option(LUSDVIEW_WITH_VULKAN "Build the Vulkan backend (runtime-loaded via volk)" ON)
set(LUSDVIEW_RT_PTEXTURE_IMAGE_CAP "256" CACHE STRING
    "Maximum source texture slots available to Vulkan RT compressed Ptex sampling")
if(NOT LUSDVIEW_RT_PTEXTURE_IMAGE_CAP MATCHES "^[1-9][0-9]*$")
  message(FATAL_ERROR "LUSDVIEW_RT_PTEXTURE_IMAGE_CAP must be a positive integer")
endif()
find_package(Vulkan QUIET)

# Optional NVIDIA OptiX backend. OptiX is a driver API and is loaded at runtime;
# the build only consumes headers from a separately installed/pinned optix-dev
# checkout. We intentionally do not copy the SDK headers into this repository
# because current releases contain a mixture of BSD and proprietary headers.
set(LIGHTUSD_LUSDVIEW_OPTIX "AUTO" CACHE STRING
    "Build OptiX support for CUDA RT: AUTO, ON, or OFF")
set_property(CACHE LIGHTUSD_LUSDVIEW_OPTIX PROPERTY STRINGS AUTO ON OFF)
string(TOUPPER "${LIGHTUSD_LUSDVIEW_OPTIX}" _lusdview_optix_mode)
if(NOT _lusdview_optix_mode MATCHES "^(AUTO|ON|OFF)$")
  message(FATAL_ERROR
      "LIGHTUSD_LUSDVIEW_OPTIX must be AUTO, ON, or OFF")
endif()

set(LUSDVIEW_HAVE_OPTIX OFF)
if(NOT _lusdview_optix_mode STREQUAL "OFF")
  set(OptiX_ROOT "" CACHE PATH
      "Path to a local NVIDIA optix-dev/OptiX SDK checkout")
  find_path(LUSDVIEW_OPTIX_INCLUDE_DIR optix_function_table.h
      HINTS ${OptiX_ROOT} ENV OptiX_ROOT ENV OPTIX_ROOT
      PATH_SUFFIXES include)
  find_path(LUSDVIEW_CUDA_INCLUDE_DIR cuda.h
      HINTS ENV CUDA_PATH ENV CUDA_HOME
      PATHS /usr/local/cuda /opt/cuda
      PATH_SUFFIXES include targets/x86_64-linux/include)
  if(LUSDVIEW_OPTIX_INCLUDE_DIR AND LUSDVIEW_CUDA_INCLUDE_DIR)
    set(LUSDVIEW_HAVE_OPTIX ON)
    message(STATUS
        "lusdview OptiX: enabled (${LUSDVIEW_OPTIX_INCLUDE_DIR})")
  elseif(_lusdview_optix_mode STREQUAL "ON")
    message(FATAL_ERROR
        "OptiX was requested but optix_function_table.h or cuda.h was not found. "
        "Set OptiX_ROOT to a local optix-dev checkout and CUDA_PATH to a CUDA toolkit.")
  else()
    message(STATUS
        "lusdview OptiX: disabled (set OptiX_ROOT to optix-dev and CUDA_PATH if needed)")
  endif()
endif()

# Optional native file dialog (needs GTK3 on Linux). Skipped if unavailable.
set(LUSDVIEW_HAVE_NFD OFF)
if(WIN32 OR APPLE)
  set(LUSDVIEW_HAVE_NFD ON)
else()
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(GTK3 QUIET gtk+-3.0)
    if(GTK3_FOUND)
      set(LUSDVIEW_HAVE_NFD ON)
    endif()
  endif()
endif()

# ---------------------------------------------------------------------------
# Sources
# ---------------------------------------------------------------------------
set(LUSDVIEW_SOURCES
    main.cc
    app.cc
    config.cc
    scene_optimize.cc
    incremental_scene_update.cc
    core_scene_loader.cc
    core_mesh_adapter.cc
    viewer_document.cc
    public_stage_queries.cc
    physics_preview.cc
    preview_cache.cc
    texture_residency_policy.cc
    dome_light.cc
    mesh_build.cc
    gpu_budget_lod.cc
    rt_lod.cc
    parametric_tess.cc
    ${PROJECT_SOURCE_DIR}/examples/vchar/autorigger_client.cc
    vchar_control_map.cc
    ${COMMON_DIR}/light3d/camera-nav.cc
    camera_stereo.cc
    frame_packet.cc
    gui.cc
    compare_panel.cc
    gui_style.cc
    gl/gl_util.cc
    gl/gl_renderer.cc
    cpu/cpu_raytracer.cc
    lod_stream.cc)

set(LUSDVIEW_COMMON_SOURCES
    ${COMMON_DIR}/glad/src/glad.c
    ${COMMON_DIR}/imgui/imgui.cpp
    ${COMMON_DIR}/imgui/imgui_draw.cpp
    ${COMMON_DIR}/imgui/imgui_tables.cpp
    ${COMMON_DIR}/imgui/imgui_widgets.cpp
    ${COMMON_DIR}/imgui/imgui_impl_glfw.cpp
    ${COMMON_DIR}/imgui/imgui_impl_opengl3.cpp
    ${COMMON_DIR}/light3d/camera.cpp
    ${COMMON_DIR}/light3d/material.cpp
    ${COMMON_DIR}/light3d/texture.cpp)

if(MSVC)
  list(APPEND LUSDVIEW_COMMON_SOURCES
       ${COMMON_DIR}/light3d/material.rc)
endif()

# hipew intentionally uses variables named like HIP entry points. Keep those
# loader variables out of the executable's dynamic symbol table so a directly
# compiled HIP translation unit resolves hipGetDeviceCount/etc. to libamdhip64
# rather than interposing on hipew's function-pointer variables.
if(UNIX AND NOT APPLE)
  set_source_files_properties(${PROJECT_SOURCE_DIR}/src/external/hipew/hipew.c
                              PROPERTIES COMPILE_OPTIONS "-fvisibility=hidden")
endif()

set(LUSDVIEW_LIGHTRT_MTLX_DIR ${PROJECT_SOURCE_DIR}/src/external/lightrt/mtlxrender)

# ---------------------------------------------------------------------------
# CUDA/HIP trace kernel source (shared by cuda/cuda_raytracer.cc and
# hip/hip_raytracer.cc, compiled at runtime by NVRTC/hiprtc). Its single
# on-disk copy is raytracer_kernel_src.txt (plain CUDA C, no C++ wrapper).
#
# - MSVC: embedded as a Win32 RCDATA resource (raytracer_kernel_resource.rc)
#   and loaded at runtime (kernel_resource.cc), because a single MSVC string
#   literal is capped at ~16,380 bytes (C2026), well under this kernel's size.
# - Everyone else: GCC/Clang have no such limit, so it's wrapped as a plain
#   C++ raw-string literal and `#include`d directly. That wrapped file is
#   generated here (re-run cmake after editing raytracer_kernel_src.txt).
# ---------------------------------------------------------------------------
if(NOT MSVC)
  set(LUSDVIEW_KERNEL_SRC_TXT ${CMAKE_CURRENT_SOURCE_DIR}/raytracer_kernel_src.txt)
  set(LUSDVIEW_KERNEL_INC_GEN ${CMAKE_CURRENT_BINARY_DIR}/generated/raytracer_kernel.inc)
  # The generated literal participates in the CUDA/HIP persistent-cache key.
  # Make a kernel edit trigger CMake regeneration automatically; otherwise an
  # ordinary `cmake --build` can silently keep compiling/loading stale PTX.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
               ${LUSDVIEW_KERNEL_SRC_TXT})
  # --subd-direct: the HIP program includes LightRT's Bezier-clipping kernel
  # (passed to hiprtc as the header "lightrt_subd_kernel.h").
  set(LUSDVIEW_SUBD_KERNEL_HDR
      ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_subd_kernel.h)
  # --ribbon-curves: likewise the ribbon intersectors.
  set(LUSDVIEW_RIBBON_KERNEL_HDR
      ${PROJECT_SOURCE_DIR}/src/external/lightrt/lightrt_ribbon_kernel.h)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
               ${LUSDVIEW_SUBD_KERNEL_HDR} ${LUSDVIEW_RIBBON_KERNEL_HDR})
  file(READ ${LUSDVIEW_KERNEL_SRC_TXT} LUSDVIEW_KERNEL_SRC_CONTENT)
  file(READ ${LUSDVIEW_SUBD_KERNEL_HDR} LUSDVIEW_SUBD_KERNEL_CONTENT)
  file(READ ${LUSDVIEW_RIBBON_KERNEL_HDR} LUSDVIEW_RIBBON_KERNEL_CONTENT)
  file(WRITE ${LUSDVIEW_KERNEL_INC_GEN}
       "const char* kKernelSrc = R\"CUDA(${LUSDVIEW_KERNEL_SRC_CONTENT})CUDA\";\n"
       "const char* kSubdKernelHdr = R\"SUBD(${LUSDVIEW_SUBD_KERNEL_CONTENT})SUBD\";\n"
       "const char* kRibbonKernelHdr = R\"SUBD(${LUSDVIEW_RIBBON_KERNEL_CONTENT})SUBD\";\n")
  include(${CMAKE_CURRENT_SOURCE_DIR}/cuda/moving_curves_kernel.cmake)
  lusdview_write_curves_kernel(${CMAKE_CURRENT_BINARY_DIR}/generated)
endif()

if(MSVC)
  enable_language(RC)
endif()

# GUI-independent GPU ray-tracing core shared by lusdview and lusdrender.
# Keep all scene/material packing and runtime shader implementations behind one
# target so the CLI renderer cannot drift from the viewer's OpenPBR/MaterialX
# ABI.  In particular this target has no GLFW, ImGui, OpenGL, or X11 dependency.
include(${PROJECT_SOURCE_DIR}/cmake/lightusd-ptex.cmake)
set(LIGHTUSD_GPU_RT_COMMON_SOURCES
    lighting_ies.cc
    ${PROJECT_SOURCE_DIR}/src/ptx-loader.cc
    ${LIGHTUSD_PTEX_C_SOURCES}
    ${LIGHTUSD_PTEX_C_FILE_SOURCES}
    ptex_atlas.cc
    texture_tools.cc
    displacement_bake.cc
    rt_bvh.cc
    rt_scene_build.cc
    subd_words.cc
    subd_raster.cc
    ribbon_curves.cc
    moving_curves.cc
    sw_bvh_scene.cc
    cuda/cuda_raytracer.cc
    cuda/cuda_moving_curves.cc
    cuda/cuda_swept_spheres.cc
    hip/hip_raytracer.cc
    ${COMMON_DIR}/light3d/math.cpp
    ${COMMON_DIR}/cuew/cuew.c
    ${PROJECT_SOURCE_DIR}/src/external/hipew/hipew.c)
if(LUSDVIEW_HAVE_OPTIX)
  find_program(LUSDVIEW_NVCC_EXECUTABLE NAMES nvcc
      HINTS ENV CUDA_PATH ENV CUDA_HOME
      PATH_SUFFIXES bin)
  if(NOT LUSDVIEW_NVCC_EXECUTABLE)
    message(FATAL_ERROR "OptiX support requires nvcc to generate embedded OptiX IR")
  endif()
  set(LUSDVIEW_OPTIX_IR
      ${CMAKE_CURRENT_BINARY_DIR}/generated/lusdview_optix_device.optixir)
  set(LUSDVIEW_OPTIX_IR_HEADER
      ${CMAKE_CURRENT_BINARY_DIR}/generated/lusdview_optix_device_ir.hh)
  add_custom_command(
      OUTPUT ${LUSDVIEW_OPTIX_IR} ${LUSDVIEW_OPTIX_IR_HEADER}
      COMMAND ${LUSDVIEW_NVCC_EXECUTABLE} --std=c++17 --optix-ir
              -I${LUSDVIEW_OPTIX_INCLUDE_DIR}
              -I${LUSDVIEW_CUDA_INCLUDE_DIR}
              ${CMAKE_CURRENT_SOURCE_DIR}/cuda/optix_device.cu
              -o ${LUSDVIEW_OPTIX_IR}
      COMMAND ${CMAKE_COMMAND}
              -DINPUT=${LUSDVIEW_OPTIX_IR}
              -DOUTPUT=${LUSDVIEW_OPTIX_IR_HEADER}
              -DSYMBOL=kLusdviewOptixDeviceIr
              -P ${CMAKE_CURRENT_SOURCE_DIR}/cuda/embed_binary.cmake
      DEPENDS cuda/optix_device.cu cuda/optix_launch_abi.hh cuda/embed_binary.cmake
      VERBATIM
      COMMENT "Generating embedded lusdview OptiX IR")
  add_custom_target(lusdview_optix_ir DEPENDS ${LUSDVIEW_OPTIX_IR_HEADER})
  list(APPEND LIGHTUSD_GPU_RT_COMMON_SOURCES cuda/optix_runtime.cc)
endif()
if(MSVC)
  list(APPEND LIGHTUSD_GPU_RT_COMMON_SOURCES kernel_resource.cc)
endif()

# Apple: run the HIP/CUDA path-tracing kernel on Metal. metal/metal_hip_shim.mm
# serves the hipew entry points with Metal (MSL runtime compile of the same
# kernel source), so `--hip` / `--metal-rt` path-traces on Apple GPUs.
if(APPLE)
  option(LUSDVIEW_WITH_METAL_RT "Path-trace the HIP kernel on Metal (Apple)" ON)
endif()
if(APPLE AND LUSDVIEW_WITH_METAL_RT)
  list(APPEND LIGHTUSD_GPU_RT_COMMON_SOURCES metal/metal_hip_shim.mm)
  set_source_files_properties(metal/metal_hip_shim.mm PROPERTIES
      COMPILE_OPTIONS "-fobjc-arc")
endif()
# OpenCL: the same kernel through any OpenCL GPU driver, selected at runtime
# (--opencl-rt / LUSDVIEW_RT_API=opencl). The ICD loader is opened at runtime.
# Slang kernel toolchain (doc/d3d12-slang-plan.md, M0): opt-in, builds and
# validates the Slang kernels only; nothing links them yet.
option(LUSDVIEW_WITH_SLANG "Build the Slang RT kernels (needs slangc)" OFF)
if(LUSDVIEW_WITH_SLANG)
  include(${CMAKE_CURRENT_SOURCE_DIR}/slang/slang.cmake)
endif()
option(LUSDVIEW_WITH_OPENCL_RT "Path-trace the HIP kernel on OpenCL (runtime-selected)" ON)
if(LUSDVIEW_WITH_OPENCL_RT)
  list(APPEND LIGHTUSD_GPU_RT_COMMON_SOURCES opencl/opencl_hip_shim.cc)
endif()
add_library(lightusd_gpu_rt_common STATIC ${LIGHTUSD_GPU_RT_COMMON_SOURCES})
if(LUSDVIEW_WITH_OPENCL_RT)
  target_compile_definitions(lightusd_gpu_rt_common PRIVATE LUSDVIEW_WITH_OPENCL_RT=1)
  if(NOT WIN32)
    target_link_libraries(lightusd_gpu_rt_common PUBLIC ${CMAKE_DL_LIBS})
  endif()
endif()
if(APPLE AND LUSDVIEW_WITH_METAL_RT)
  target_compile_definitions(lightusd_gpu_rt_common PRIVATE LUSDVIEW_WITH_METAL_RT=1)
  target_link_libraries(lightusd_gpu_rt_common PUBLIC
      "-framework Metal" "-framework Foundation")
endif()
if(MSVC)
  # The linker drops resources compiled into a static library, so the kernel
  # source resource must be compiled into each executable that links this one.
  target_sources(lightusd_gpu_rt_common INTERFACE
                 ${CMAKE_CURRENT_SOURCE_DIR}/raytracer_kernel_resource.rc)
endif()
target_compile_features(lightusd_gpu_rt_common PUBLIC cxx_std_17)
# cuda_swept_spheres.cc loads Vulkan by itself; it needs only these headers.
target_include_directories(lightusd_gpu_rt_common PRIVATE
    ${COMMON_DIR}/vulkan-headers/include ${CMAKE_CURRENT_SOURCE_DIR}/vk/shaders/embedded)
if(UNIX)
  target_link_libraries(lightusd_gpu_rt_common PUBLIC ${CMAKE_DL_LIBS})
endif()
target_include_directories(lightusd_gpu_rt_common PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/src/external
    ${COMMON_DIR}
    ${COMMON_DIR}/cuew
    ${PROJECT_SOURCE_DIR}/src/external/hipew
    ${PROJECT_SOURCE_DIR}/src/external/lightrt)
if(LUSDVIEW_HAVE_OPTIX)
  add_dependencies(lightusd_gpu_rt_common lusdview_optix_ir)
  target_include_directories(lightusd_gpu_rt_common PRIVATE
      ${LUSDVIEW_OPTIX_INCLUDE_DIR}
      ${LUSDVIEW_CUDA_INCLUDE_DIR})
  target_compile_definitions(lightusd_gpu_rt_common PUBLIC LUSDVIEW_HAVE_OPTIX=1)
endif()
if(NOT MSVC)
  target_include_directories(lightusd_gpu_rt_common PRIVATE
      ${CMAKE_CURRENT_BINARY_DIR}/generated)
endif()
# lightrt_c (defined by tools/lusdrender, included below) provides the
# LightRT Gaussian splat BVH used by BuildGsplatGpuData.
target_link_libraries(lightusd_gpu_rt_common PUBLIC
    lightusd_render_material lightusd_preview_images tydra lightusd_core lightrt_c
    ${CMAKE_DL_LIBS})
if(Threads_FOUND)
  target_link_libraries(lightusd_gpu_rt_common PUBLIC Threads::Threads)
endif()
if(LIGHTUSD_WITH_TEXTOOLS)
  target_link_libraries(lightusd_gpu_rt_common PUBLIC lightusd_textools)
  target_compile_definitions(lightusd_gpu_rt_common PRIVATE
      LUSDVIEW_WITH_TEXTOOLS=1)
  if(LIGHTUSD_WITH_ZSTD_COMPRESSION)
    target_compile_definitions(lightusd_gpu_rt_common PRIVATE
        LIGHTUSD_WITH_ZSTD_COMPRESSION)
  endif()
endif()

add_executable(${EXAMPLE_TARGET}
    ${LUSDVIEW_SOURCES}
    ${LUSDVIEW_COMMON_SOURCES})
# vchar is a profile of the same native runtime. Keeping one executable image is
# deliberate: GL/Vulkan raster, Vulkan ray query, skinning, morphing and hair
# must not acquire a second implementation. argv[0] selects the focused UI and
# capability policy. The copy is emitted next to lusdview for scripts/packages.
add_custom_command(TARGET ${EXAMPLE_TARGET} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:${EXAMPLE_TARGET}>
            $<TARGET_FILE_DIR:${EXAMPLE_TARGET}>/vchar$<TARGET_FILE_SUFFIX:${EXAMPLE_TARGET}>
    COMMENT "Creating vchar virtual-human renderer profile")
if(NOT MSVC)
  target_include_directories(${EXAMPLE_TARGET} PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
endif()

# Helper: apply -Weverything (Clang) / -Wall (GCC) to a C++ target's CXX sources.
function(lusdview_set_warning_flags target)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(_flags_list
        -Weverything -Wno-poison-system-directories -Wno-padded
        -Wno-c++98-compat -Wno-c++98-compat-pedantic
        -Wno-documentation -Wno-documentation-unknown-command
        -Wno-unused-member-function -Wno-switch-enum -Wno-exit-time-destructors
        -Wno-global-constructors
        -Wno-sign-conversion -Wno-float-equal -Wno-old-style-cast
        -Wno-double-promotion -Wno-missing-prototypes
        -Wno-covered-switch-default -Wno-zero-as-null-pointer-constant
        -Wno-nrvo -Wno-weak-vtables
        -Wno-reserved-macro-identifier -Wno-reserved-identifier
        -Wno-tautological-unsigned-zero-compare -Wno-unknown-warning-option
        -Wno-undef -Wno-implicit-int-float-conversion
        -Wno-implicit-float-conversion -Wno-shorten-64-to-32
        -Wno-ms-bitfield-padding -Wno-mismatched-tags)
    if(${CMAKE_CXX_COMPILER_VERSION} VERSION_GREATER 16)
      list(APPEND _flags_list -Wno-unsafe-buffer-usage)
    endif()
    if(${CMAKE_CXX_COMPILER_VERSION} VERSION_GREATER 17)
      list(APPEND _flags_list -Wno-switch-default)
    endif()
    if(LIGHTUSD_HAS_WTHREAD_SAFETY_NEGATIVE)
      list(APPEND _flags_list -Wno-thread-safety-negative)
    endif()
    if(NOT LIGHTUSD_NO_WERROR)
      list(APPEND _flags_list -Werror)
    endif()
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    set(_flags_list -Wall)
    if(NOT LIGHTUSD_NO_WERROR)
      list(APPEND _flags_list -Werror)
    endif()
  endif()
  target_compile_options(${target} PRIVATE
      $<$<COMPILE_LANGUAGE:CXX>:${_flags_list}>)
endfunction()

if(LIGHTUSD_BUILD_TESTS)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME lusdview-control-unit
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
          -s ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/view_control -p test_control.py)
    set_tests_properties(lusdview-control-unit PROPERTIES
        LABELS "lusdview;mcp" TIMEOUT 30
        ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  endif()
  if(LUSDVIEW_HAVE_OPTIX)
    add_executable(lusdview_optix_runtime_test
        tests/optix_runtime_test.cc
        cuda/optix_runtime.cc)
    target_compile_features(lusdview_optix_runtime_test PRIVATE cxx_std_17)
    lusdview_set_warning_flags(lusdview_optix_runtime_test)
    target_include_directories(lusdview_optix_runtime_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${LUSDVIEW_OPTIX_INCLUDE_DIR}
        ${LUSDVIEW_CUDA_INCLUDE_DIR})
    target_link_libraries(lusdview_optix_runtime_test PRIVATE ${CMAKE_DL_LIBS})
    add_test(NAME lusdview_optix_runtime_test
        COMMAND lusdview_optix_runtime_test)
    set_tests_properties(lusdview_optix_runtime_test PROPERTIES
        LABELS "lusdview;gpu;optix"
        SKIP_RETURN_CODE 77)
    add_test(NAME lusdview-optix-integration
        COMMAND ${CMAKE_COMMAND} -E env
          LUSDVIEW=$<TARGET_FILE:lusdview>
          ${CMAKE_CURRENT_SOURCE_DIR}/tests/run-optix-integration.sh)
    set_tests_properties(lusdview-optix-integration PROPERTIES
        LABELS "lusdview;gpu;optix"
        SKIP_RETURN_CODE 77
        TIMEOUT 180
        WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  endif()

  add_executable(lusdview_ptex_atlas_test
      tests/ptex_atlas_test.cc
      ptex_atlas.cc
      displacement_bake.cc)
  target_compile_features(lusdview_ptex_atlas_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_ptex_atlas_test)
  target_include_directories(lusdview_ptex_atlas_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external
      ${COMMON_DIR})
  target_compile_definitions(lusdview_ptex_atlas_test PRIVATE
      LIGHTUSD_PTEX_MIP_FIXTURE_DIR="${PROJECT_SOURCE_DIR}/tests/usdc/ptex-mip")
  target_link_libraries(lusdview_ptex_atlas_test PRIVATE
      tydra lightusd_core lightusd_preview_images)

  add_executable(lusdview_bvh_test tests/bvh_test.cc rt_bvh.cc)
  target_compile_features(lusdview_bvh_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_bvh_test)
  target_include_directories(lusdview_bvh_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME lusdview_bvh COMMAND lusdview_bvh_test)

  add_executable(lusdview_curve_lod_test tests/curve_lod_test.cc moving_curves.cc)
  target_compile_features(lusdview_curve_lod_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_curve_lod_test)
  target_include_directories(lusdview_curve_lod_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external
      ${COMMON_DIR}
      ${COMMON_DIR}/render-material)
  if(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(lusdview_curve_lod_test PRIVATE Threads::Threads)
  endif()
  add_test(NAME lusdview_curve_lod COMMAND lusdview_curve_lod_test)

  add_executable(lusdview_mtlx_graph_opt_test
      tests/mtlx_graph_opt_test.cc
      ${COMMON_DIR}/render-material/mtlx_graph_opt.cc)
  target_compile_features(lusdview_mtlx_graph_opt_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_mtlx_graph_opt_test)
  target_include_directories(lusdview_mtlx_graph_opt_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external
      ${COMMON_DIR}
      ${COMMON_DIR}/render-material)
  add_test(NAME lusdview_mtlx_graph_opt COMMAND lusdview_mtlx_graph_opt_test)

  add_executable(lusdview_lightrt_bridge_test
      tests/lightrt_bridge_test.cc
      lighting_ies.cc
      rt_scene_build.cc
      subd_words.cc
      subd_raster.cc
      ribbon_curves.cc
      moving_curves.cc
      rt_bvh.cc
      texture_tools.cc
      ptex_atlas.cc
      ${PROJECT_SOURCE_DIR}/src/ptx-loader.cc
      ${LIGHTUSD_PTEX_C_SOURCES}
      ${LIGHTUSD_PTEX_C_FILE_SOURCES}
      ${PROJECT_SOURCE_DIR}/src/image-loader.cc
      ${PROJECT_SOURCE_DIR}/src/io-util.cc
      ${PROJECT_SOURCE_DIR}/src/external/miniz.c
      displacement_bake.cc)
  target_compile_features(lusdview_lightrt_bridge_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_lightrt_bridge_test)
  target_include_directories(lusdview_lightrt_bridge_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external
      ${PROJECT_SOURCE_DIR}/src/external/lightrt
      ${COMMON_DIR})
  target_link_libraries(lusdview_lightrt_bridge_test PRIVATE tydra lightusd_preview_images
                        lightrt_c)
  if(MSVC)
    # main() keeps ~1 MB of locals; the Windows default stack is 1 MB (Linux: 8 MB).
    target_link_options(lusdview_lightrt_bridge_test PRIVATE /STACK:16777216)
  endif()
  if(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(lusdview_lightrt_bridge_test PRIVATE Threads::Threads)
  endif()

  add_executable(lusdview_lightrt_mtlx_eval_test
      tests/lightrt_mtlx_eval_test.c
      ${LUSDVIEW_LIGHTRT_MTLX_DIR}/color.c
      ${LUSDVIEW_LIGHTRT_MTLX_DIR}/mtlx_doc.c
      ${LUSDVIEW_LIGHTRT_MTLX_DIR}/mtlx_eval.c
      ${LUSDVIEW_LIGHTRT_MTLX_DIR}/mtlx_xml.c
      ${LUSDVIEW_LIGHTRT_MTLX_DIR}/texture.c
      ${LUSDVIEW_LIGHTRT_MTLX_DIR}/third_party_impl.c)
  target_compile_features(lusdview_lightrt_mtlx_eval_test PRIVATE c_std_11)
  target_include_directories(lusdview_lightrt_mtlx_eval_test PRIVATE
      ${LUSDVIEW_LIGHTRT_MTLX_DIR}
      ${PROJECT_SOURCE_DIR}/src/external)
  if(UNIX AND NOT APPLE)
    target_link_libraries(lusdview_lightrt_mtlx_eval_test PRIVATE m)
  endif()

  foreach(mtlx_suite graph_connection graph_evaluation)
    add_executable(lusdview_lightrt_mtlx_${mtlx_suite}_test
        tests/lightrt_mtlx_${mtlx_suite}_test.c
        ${LUSDVIEW_LIGHTRT_MTLX_DIR}/color.c
        ${LUSDVIEW_LIGHTRT_MTLX_DIR}/mtlx_doc.c
        ${LUSDVIEW_LIGHTRT_MTLX_DIR}/mtlx_eval.c
        ${LUSDVIEW_LIGHTRT_MTLX_DIR}/mtlx_xml.c
        ${LUSDVIEW_LIGHTRT_MTLX_DIR}/texture.c
        ${LUSDVIEW_LIGHTRT_MTLX_DIR}/third_party_impl.c)
    target_compile_features(lusdview_lightrt_mtlx_${mtlx_suite}_test PRIVATE c_std_11)
    target_include_directories(lusdview_lightrt_mtlx_${mtlx_suite}_test PRIVATE
        ${LUSDVIEW_LIGHTRT_MTLX_DIR}
        ${PROJECT_SOURCE_DIR}/src/external)
    if(UNIX AND NOT APPLE)
      target_link_libraries(lusdview_lightrt_mtlx_${mtlx_suite}_test PRIVATE m)
    endif()
  endforeach()

  add_executable(lusdview_shading_normal_test
      tests/shading_normal_test.cc)
  target_compile_features(lusdview_shading_normal_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_shading_normal_test)
  target_include_directories(lusdview_shading_normal_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external
      ${COMMON_DIR})

  add_executable(lusdview_camera_nav_test
      tests/camera_nav_test.cc
      ${COMMON_DIR}/light3d/camera-nav.cc
      ${COMMON_DIR}/light3d/math.cpp)
  target_compile_features(lusdview_camera_nav_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_camera_nav_test)
  target_include_directories(lusdview_camera_nav_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${COMMON_DIR})

  add_executable(lusdview_camera_stereo_test
      tests/camera_stereo_test.cc
      camera_stereo.cc)
  target_compile_features(lusdview_camera_stereo_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_camera_stereo_test)
  target_include_directories(lusdview_camera_stereo_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external
      ${COMMON_DIR})

  add_executable(lusdview_preview_cache_test
      tests/preview_cache_test.cc
      preview_cache.cc)
  target_compile_features(lusdview_preview_cache_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_preview_cache_test)
  target_include_directories(lusdview_preview_cache_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external)
  target_link_libraries(lusdview_preview_cache_test PRIVATE lightusd_c)

  add_executable(lusdview_vchar_control_map_test
      tests/vchar_control_map_test.cc vchar_control_map.cc)
  target_compile_features(lusdview_vchar_control_map_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_vchar_control_map_test)
  target_include_directories(lusdview_vchar_control_map_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(lusdview_vchar_control_map_test PRIVATE lightusd_c lightusd_preview_images tydra lightusd_core)

  add_executable(lusdview_public_stage_queries_test
      tests/public_stage_queries_test.cc public_stage_queries.cc)
  target_compile_features(lusdview_public_stage_queries_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_public_stage_queries_test)
  target_include_directories(lusdview_public_stage_queries_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(lusdview_public_stage_queries_test PRIVATE lightusd_c)

  add_executable(lusdview_core_mesh_adapter_test
      tests/core_mesh_adapter_test.cc core_mesh_adapter.cc)
  target_compile_features(lusdview_core_mesh_adapter_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_core_mesh_adapter_test)
  target_include_directories(lusdview_core_mesh_adapter_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(lusdview_core_mesh_adapter_test PRIVATE
      lightusd_render_c tydra)

  add_executable(lusdview_document_test tests/viewer_document_test.cc viewer_document.cc)
  target_compile_features(lusdview_document_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_document_test)
  target_include_directories(lusdview_document_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(lusdview_document_test PRIVATE lightusd_c)

  add_executable(lusdview_texture_residency_policy_test
      tests/texture_residency_policy_test.cc
      texture_residency_policy.cc)
  target_compile_features(lusdview_texture_residency_policy_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_texture_residency_policy_test)
  target_include_directories(lusdview_texture_residency_policy_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR})

  add_executable(lusdview_incremental_scene_update_test
      tests/incremental_scene_update_test.cc
      incremental_scene_update.cc)
  target_compile_features(lusdview_incremental_scene_update_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_incremental_scene_update_test)
  target_include_directories(lusdview_incremental_scene_update_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external
      ${COMMON_DIR})

  add_executable(lusdview_lod_stream_test
      tests/lod_stream_test.cc
      lod_stream.cc
      ${PROJECT_SOURCE_DIR}/src/external/hipew/hipew.c)
  target_compile_features(lusdview_lod_stream_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_lod_stream_test)
  target_include_directories(lusdview_lod_stream_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external/hipew)
  target_link_libraries(lusdview_lod_stream_test PRIVATE
      lightusd_c ${CMAKE_DL_LIBS})

  add_executable(lusdview_rt_lod_test
      tests/rt_lod_test.cc
      rt_lod.cc
      ${COMMON_DIR}/light3d/camera.cpp
      ${COMMON_DIR}/light3d/math.cpp)
  target_compile_features(lusdview_rt_lod_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_rt_lod_test)
  target_include_directories(lusdview_rt_lod_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${COMMON_DIR})

  add_executable(lusdview_scene_safety_test
      tests/scene_safety_test.cc
      scene_optimize.cc
      ${LUSDVIEW_LIGHTRT_MTLX_DIR}/bsdf.c
      ${LUSDVIEW_LIGHTRT_MTLX_DIR}/certified_bsdf.c)
  target_compile_features(lusdview_scene_safety_test PRIVATE cxx_std_17)
  lusdview_set_warning_flags(lusdview_scene_safety_test)
  target_include_directories(lusdview_scene_safety_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PROJECT_SOURCE_DIR}/src
      ${PROJECT_SOURCE_DIR}/src/external
      ${COMMON_DIR})
  target_link_libraries(lusdview_scene_safety_test PRIVATE
      tydra lightusd_preview_images lightusd_core)
  if(UNIX AND NOT APPLE)
    target_link_libraries(lusdview_scene_safety_test PRIVATE Threads::Threads)
  endif()

  foreach(material_test
      lusdview_lightrt_bridge_test lusdview_scene_safety_test)
    target_link_libraries(${material_test} PRIVATE lightusd_render_material)
  endforeach()

  # Register the lusdview unit tests with ctest. They were built here but never
  # registered (this file had no add_test at all), so a regression in any of
  # them went unnoticed. Works because the top-level CMakeLists.txt calls
  # enable_testing() before this subdirectory is added. All are self-contained
  # (no GPU/display) and take no arguments; non-zero exit == failure.
  foreach(tv_test
      lusdview_ptex_atlas_test
      lusdview_lightrt_bridge_test
      lusdview_lightrt_mtlx_eval_test
      lusdview_lightrt_mtlx_graph_connection_test
      lusdview_lightrt_mtlx_graph_evaluation_test
      lusdview_camera_nav_test
      lusdview_camera_stereo_test
      lusdview_shading_normal_test
      lusdview_preview_cache_test
      lusdview_vchar_control_map_test
      lusdview_document_test
      lusdview_core_mesh_adapter_test
      lusdview_public_stage_queries_test
      lusdview_texture_residency_policy_test
      lusdview_incremental_scene_update_test
      lusdview_lod_stream_test
      lusdview_rt_lod_test
      lusdview_scene_safety_test)
    add_test(NAME ${tv_test} COMMAND ${tv_test})
    set_tests_properties(${tv_test} PROPERTIES
      LABELS "lusdview"
      WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    if(COMMAND add_sanitizers)
      add_sanitizers(${tv_test})
    endif()
  endforeach()

  find_program(LUSDVIEW_PYTHON NAMES python3 python)
  if(LUSDVIEW_PYTHON)
    add_test(NAME lusdview-gpu-material-abi
      COMMAND ${LUSDVIEW_PYTHON}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_gpu_material_abi.py
        ${PROJECT_SOURCE_DIR})
    set_tests_properties(lusdview-gpu-material-abi PROPERTIES LABELS "lusdview")
  endif()
endif()

# Vendored texture tools (tir/texcomp/texpipe/envmap). All calls are routed
# through texture_tools.cc and guarded by LUSDVIEW_WITH_TEXTOOLS, so the app
# builds unchanged when LIGHTUSD_WITH_TEXTOOLS=OFF. Applied to every target
# that compiles mesh_build.cc / texture_tools.cc.
if(LIGHTUSD_WITH_TEXTOOLS)
  set(LUSDVIEW_TEXTOOLS_CONSUMERS ${EXAMPLE_TARGET})
  if(LIGHTUSD_BUILD_TESTS)
    list(APPEND LUSDVIEW_TEXTOOLS_CONSUMERS
        lusdview_lightrt_bridge_test
        lusdview_scene_safety_test)
  endif()
  # The core library no longer carries the legacy bundled Zstd object.
  # Compressed KTX2 upload still needs it in the viewer's texture helpers.
  if(LIGHTUSD_WITH_ZSTD_COMPRESSION AND NOT TARGET lusdview_zstd)
    add_library(lusdview_zstd STATIC ${PROJECT_SOURCE_DIR}/src/external/zstd.c)
    target_compile_definitions(lusdview_zstd PRIVATE ZSTD_DISABLE_ASM=1)
    if(NOT MSVC)
      target_compile_options(lusdview_zstd PRIVATE -w)
    endif()
  endif()
  foreach(tt_consumer IN LISTS LUSDVIEW_TEXTOOLS_CONSUMERS)
    target_link_libraries(${tt_consumer} PRIVATE lightusd_textools)
    target_compile_definitions(${tt_consumer} PRIVATE LUSDVIEW_WITH_TEXTOOLS=1)
    # Zstd-supercompressed KTX2 (scheme 2) is emitted by usd-texcomp.
    if(LIGHTUSD_WITH_ZSTD_COMPRESSION)
      target_compile_definitions(${tt_consumer} PRIVATE LIGHTUSD_WITH_ZSTD_COMPRESSION)
      target_link_libraries(${tt_consumer} PRIVATE lusdview_zstd)
    endif()
  endforeach()
endif()

if(COMMAND add_sanitizers)
  add_sanitizers(${EXAMPLE_TARGET})
endif()

target_compile_features(${EXAMPLE_TARGET} PRIVATE cxx_std_17)

# lusdview uses no C++ RTTI and (outside the optional MCP server) no C++
# exceptions; disable both to match the lightusd library build (LIGHTUSD_CXX_RTTI
# / _EXCEPTIONS default Off). Scoped to C++ so vendored C sources (glad.c, cuew,
# civetweb.c, ...) don't warn. The MCP server TUs re-enable exceptions below.
if(NOT LIGHTUSD_CXX_RTTI)
  if(MSVC)
    target_compile_options(${EXAMPLE_TARGET}
                           PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/GR->)
  else()
    target_compile_options(${EXAMPLE_TARGET}
                           PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
  endif()
endif()
if(NOT LIGHTUSD_CXX_EXCEPTIONS)
  if(MSVC)
    target_compile_options(${EXAMPLE_TARGET}
                           PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHs-c->)
  else()
    target_compile_options(${EXAMPLE_TARGET}
                           PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>)
  endif()
endif()

target_include_directories(${EXAMPLE_TARGET} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/src/external
    ${COMMON_DIR}
    ${COMMON_DIR}/cuew
    ${PROJECT_SOURCE_DIR}/src/external/hipew
    ${COMMON_DIR}/glad/include
    ${COMMON_DIR}/imgui)

# Source defaults used only by the opt-in persistent-process live-reload loop.
# They are compile-time development hints; packaged builds may override every
# path through the MCP shader_reload tool.
target_compile_definitions(${EXAMPLE_TARGET} PRIVATE
    LUSDVIEW_DEFAULT_VK_SHADER_SOURCE="${CMAKE_CURRENT_SOURCE_DIR}/vk/shaders/raytrace.comp"
    LUSDVIEW_DEFAULT_VK_SW_SHADER_SOURCE="${CMAKE_CURRENT_SOURCE_DIR}/vk/shaders/raytrace_swbvh.comp"
    LUSDVIEW_DEFAULT_GPU_KERNEL_SOURCE="${CMAKE_CURRENT_SOURCE_DIR}/raytracer_kernel_src.txt")

target_link_libraries(${EXAMPLE_TARGET} PRIVATE
    lightusd_gpu_rt_common
    lightusd_preview_images tydra lightusd_core
    glfw
    OpenGL::GL
    ${CMAKE_DL_LIBS})

# --- core lazy loader + Tydra converter (large-scene preview path) -----
# Mirrors tools/lusdrender/CMakeLists.txt: build the core libs on demand (with
# the std::thread parallel-compose path forced on) and link them. Used by
# core_scene_loader.cc (the --core OpenGL mesh preview).
set(LIGHTUSD_ENABLE_THREAD ON CACHE BOOL "" FORCE)
if(NOT TARGET lightusd_core)
  add_subdirectory(${PROJECT_SOURCE_DIR}/src
                   ${CMAKE_BINARY_DIR}/lusdview_core_build)
endif()
if(NOT TARGET tydra)
  add_subdirectory(${PROJECT_SOURCE_DIR}/src/tydra
                   ${CMAKE_BINARY_DIR}/lusdview_tydra_build)
endif()
target_link_libraries(${EXAMPLE_TARGET} PRIVATE lightusd_render_c lightusd_core tydra)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_link_options(${EXAMPLE_TARGET} PRIVATE "LINKER:--gc-sections")
endif()

# CPU RT (cpu/cpu_raytracer.cc): reuse the vendored lightrt_c BVH library
# (src/external/lightrt/lightrt_c_tri.*) via the same CMake target
# tools/lusdrender already defines, instead of duplicating that build. The
# add_subdirectory also configures the lusdrender executable as a harmless
# side effect (the guard makes this idempotent when both are built together).
if(NOT TARGET lightrt_c)
  add_subdirectory(${PROJECT_SOURCE_DIR}/tools/lusdrender
                   ${CMAKE_BINARY_DIR}/lusdview_lightrt_c_build)
endif()
target_link_libraries(${EXAMPLE_TARGET} PRIVATE lightrt_c)

# --capture-backend lusdrender: headless captures rendered in-process by
# lusdrender's CPU path (lusdr_host.hh), so they match the lusdrender CLI.
option(LUSDVIEW_WITH_LUSDRENDER
       "lusdview: link lusdrender for --capture-backend lusdrender" ON)
if(LUSDVIEW_WITH_LUSDRENDER AND TARGET lusdrender_obj)
  target_link_libraries(${EXAMPLE_TARGET} PRIVATE lusdrender_obj)
  target_compile_definitions(${EXAMPLE_TARGET} PRIVATE LUSDVIEW_WITH_LUSDRENDER=1)
endif()

if(UNIX AND NOT APPLE)
  find_package(X11 REQUIRED)
  target_link_libraries(${EXAMPLE_TARGET} PRIVATE ${X11_LIBRARIES})
  find_package(Threads REQUIRED)
  target_link_libraries(${EXAMPLE_TARGET} PRIVATE Threads::Threads)
elseif(APPLE)
  target_link_libraries(${EXAMPLE_TARGET} PRIVATE
      "-framework Cocoa" "-framework IOKit" "-framework CoreVideo")
endif()

# MinGW (e.g. llvm-mingw): statically link the C++/runtime support libs so the
# .exe is self-contained and needs no libc++.dll / libunwind.dll /
# libwinpthread-1.dll alongside it. Only the toolchain runtime is pulled in
# statically; Windows system DLLs (kernel32, user32, ws2_32, …) and the UCRT
# stay dynamic. Opt out with -DLUSDVIEW_STATIC_RUNTIME=OFF.
if(MINGW)
  option(LUSDVIEW_STATIC_RUNTIME
         "Statically link the MinGW C++/unwind/pthread runtime into lusdview" ON)
  if(LUSDVIEW_STATIC_RUNTIME)
    target_link_options(${EXAMPLE_TARGET} PRIVATE -static)
    message(STATUS "lusdview: static C++ runtime (-static) for MinGW build")
  endif()
endif()

# ---------------------------------------------------------------------------
# Native Metal uses the vendored Apple metal-cpp header; only window attachment
# needs Objective-C++. Keep Apple frameworks and sources out of other platforms.
option(LUSDVIEW_WITH_METAL "Build the native Metal backend on macOS" ${APPLE})
if(LUSDVIEW_WITH_METAL)
  if(NOT APPLE)
    message(FATAL_ERROR "LUSDVIEW_WITH_METAL requires macOS")
  endif()
  target_sources(${EXAMPLE_TARGET} PRIVATE
      metal/metal_renderer.cc metal/metal_surface.mm)
  set_source_files_properties(metal/metal_surface.mm PROPERTIES
      COMPILE_OPTIONS "-fno-objc-arc")
  target_compile_definitions(${EXAMPLE_TARGET} PRIVATE HAVE_METAL=1)
  target_include_directories(${EXAMPLE_TARGET} SYSTEM PRIVATE ${COMMON_DIR}/metalcpp)
  target_link_libraries(${EXAMPLE_TARGET} PRIVATE lightusd_render_material
      "-framework Metal" "-framework QuartzCore" "-framework Cocoa" "-framework Foundation")
  if(LIGHTUSD_BUILD_TESTS)
    add_executable(lusdview_metal_renderer_test
        tests/metal_renderer_test.cc metal/metal_renderer.cc metal/metal_surface.mm
        ${COMMON_DIR}/imgui/imgui.cpp ${COMMON_DIR}/imgui/imgui_draw.cpp
        ${COMMON_DIR}/imgui/imgui_tables.cpp ${COMMON_DIR}/imgui/imgui_widgets.cpp
        ${COMMON_DIR}/imgui/imgui_impl_glfw.cpp)
    target_compile_features(lusdview_metal_renderer_test PRIVATE cxx_std_17)
    target_compile_definitions(lusdview_metal_renderer_test PRIVATE HAVE_METAL=1)
    target_include_directories(lusdview_metal_renderer_test SYSTEM PRIVATE ${COMMON_DIR}/metalcpp)
    target_include_directories(lusdview_metal_renderer_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/src/external ${COMMON_DIR} ${COMMON_DIR}/imgui)
    target_link_libraries(lusdview_metal_renderer_test PRIVATE glfw lightusd_render_material
        "-framework Metal" "-framework QuartzCore" "-framework Cocoa" "-framework Foundation")
    set_target_properties(lusdview_metal_renderer_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
      add_test(NAME lusdview-metal-viewer
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/metal_viewer_test.py
                  $<TARGET_FILE:lusdview> ${PROJECT_SOURCE_DIR})
      set_tests_properties(lusdview-metal-viewer PROPERTIES
          LABELS "lusdview;gpu;metal" SKIP_RETURN_CODE 77 TIMEOUT 150)
    endif()
    add_test(NAME lusdview-metal-renderer COMMAND lusdview_metal_renderer_test)
    set_tests_properties(lusdview-metal-renderer PROPERTIES
        LABELS "lusdview;gpu;metal" SKIP_RETURN_CODE 77 TIMEOUT 60)
  endif()
  message(STATUS "lusdview: native Metal backend ENABLED (vendored Metal.hpp)")
endif()

# Vulkan backend (optional) - SPIR-V generation + vk_renderer + imgui_impl_vulkan
# ---------------------------------------------------------------------------
option(LUSDVIEW_ENABLE_GL_THREAD
       "Build the dedicated GL/Vulkan render thread (--threaded)" ON)
if(LUSDVIEW_WITH_VULKAN)
  include(${CMAKE_CURRENT_SOURCE_DIR}/vk/vulkan.cmake)
endif()
if(WIN32 AND LUSDVIEW_WITH_SLANG AND LUSDVIEW_SLANG_HAVE_DXIL)
  include(${CMAKE_CURRENT_SOURCE_DIR}/d3d12/d3d12.cmake)
endif()

# ---------------------------------------------------------------------------
# Native file dialog (optional)
# ---------------------------------------------------------------------------
if(LUSDVIEW_HAVE_NFD)
  if(NOT TARGET nfd)
    add_subdirectory(${COMMON_DIR}/nativefiledialog-extended
                     ${CMAKE_BINARY_DIR}/_deps/lusdview-nfd EXCLUDE_FROM_ALL)
  endif()
  target_link_libraries(${EXAMPLE_TARGET} PRIVATE nfd)
  target_compile_definitions(${EXAMPLE_TARGET} PRIVATE HAVE_NFD=1)
  message(STATUS "lusdview: native file dialog ENABLED")
else()
  message(STATUS "lusdview: native file dialog disabled (pass a file on CLI)")
endif()

# ---------------------------------------------------------------------------
# Embedded MCP (Model Context Protocol) server: stdio + HTTP transports.
# Dependencies (nlohmann/json + civetweb) are vendored in lightusd/src/external,
# so this defaults ON (no system packages needed).
# ---------------------------------------------------------------------------
# civetweb HTTP/WebSocket server. Shared by the WebSocket image-stream server
# (always built) and the optional MCP server. Built with websockets ENABLED.
target_sources(${EXAMPLE_TARGET} PRIVATE stream/stream_server.cc)
# lusdrender_obj (--capture-backend lusdrender) already compiles civetweb with
# the same options (USE_WEBSOCKET=1 NO_SSL NO_CGI) for its stream/MCP servers.
if(NOT (LUSDVIEW_WITH_LUSDRENDER AND TARGET lusdrender_obj AND LUSDRENDER_WITH_STREAM))
  target_sources(${EXAMPLE_TARGET} PRIVATE
      ${PROJECT_SOURCE_DIR}/src/external/civetweb/civetweb.c)
endif()

# Runtime-generated index-only prototype LODs. Keep this viewer-private: the
# core library's optional LIGHTUSD_WITH_MESHOPT setting remains unchanged.
target_sources(${EXAMPLE_TARGET} PRIVATE prototype_lod.cc)
if(NOT LIGHTUSD_WITH_MESHOPT)
  target_sources(${EXAMPLE_TARGET} PRIVATE
      ${PROJECT_SOURCE_DIR}/src/external/meshoptimizer/allocator.cpp
      ${PROJECT_SOURCE_DIR}/src/external/meshoptimizer/simplifier.cpp
      ${PROJECT_SOURCE_DIR}/src/external/meshoptimizer/vcacheoptimizer.cpp)
endif()
target_compile_definitions(${EXAMPLE_TARGET} PRIVATE
    NO_SSL NO_CGI USE_WEBSOCKET=1
    LUSDVIEW_RT_PTEXTURE_IMAGE_CAP=${LUSDVIEW_RT_PTEXTURE_IMAGE_CAP})
target_link_libraries(${EXAMPLE_TARGET} PRIVATE ${CMAKE_DL_LIBS})
if(UNIX)
  find_package(Threads REQUIRED)
  target_link_libraries(${EXAMPLE_TARGET} PRIVATE Threads::Threads)
elseif(WIN32)
  target_link_libraries(${EXAMPLE_TARGET} PRIVATE ws2_32)  # civetweb Winsock
  if(MINGW)
    target_link_libraries(${EXAMPLE_TARGET} PRIVATE winpthread)
  endif()
endif()
# stream_server.cc uses nlohmann/json (needs exceptions when built -fno-exceptions).
if(NOT LIGHTUSD_CXX_EXCEPTIONS AND NOT MSVC)
  set_source_files_properties(stream/stream_server.cc
                              PROPERTIES COMPILE_OPTIONS "-fexceptions")
elseif(NOT LIGHTUSD_CXX_EXCEPTIONS AND MSVC)
  set_source_files_properties(stream/stream_server.cc
                              PROPERTIES COMPILE_OPTIONS "/EHsc")
endif()

option(LUSDVIEW_ENABLE_MCP "Build the embedded MCP server (stdio + HTTP)" ON)
if(LUSDVIEW_ENABLE_MCP)
  target_sources(${EXAMPLE_TARGET} PRIVATE
      mcp/mcp_server.cc mcp/mcp_http.cc mcp/mcp_stdio.cc mcp/app_mcp.cc
      # Core MCP tool schemas (a static table) for the document tools.
      ${PROJECT_SOURCE_DIR}/src/mcp/mcp-tool-schemas.cc)
  target_compile_definitions(${EXAMPLE_TARGET} PRIVATE LUSDVIEW_HAVE_MCP=1)
  # The MCP server uses try/catch around JSON-RPC; it needs C++ exceptions even
  # when the rest of lusdview is built -fno-exceptions.
  if(NOT LIGHTUSD_CXX_EXCEPTIONS AND NOT MSVC)
    set_source_files_properties(
        mcp/mcp_server.cc mcp/mcp_http.cc mcp/mcp_stdio.cc mcp/app_mcp.cc
        PROPERTIES COMPILE_OPTIONS "-fexceptions")
  elseif(NOT LIGHTUSD_CXX_EXCEPTIONS AND MSVC)
    set_source_files_properties(
        mcp/mcp_server.cc mcp/mcp_http.cc mcp/mcp_stdio.cc mcp/app_mcp.cc
        PROPERTIES COMPILE_OPTIONS "/EHsc")
  endif()
  message(STATUS "lusdview: embedded MCP server ENABLED (stdio + HTTP)")
else()
  message(STATUS "lusdview: embedded MCP server disabled")
endif()

# ---------------------------------------------------------------------------
# Experimental multi-threaded rendering (--threaded): a dedicated render thread owns
# the GL context / Vulkan queue so the UI loop never blocks on the GPU. Covers both
# the GL and Vulkan (raster + ray-query) backends; verified byte-identical to the
# single-threaded path. OFF by default — the single-threaded path is unchanged when
# off. See doc/threading-stage2.md. (Macro name kept GL_THREAD for compat.)
# ---------------------------------------------------------------------------
if(LUSDVIEW_ENABLE_GL_THREAD)
  target_compile_definitions(${EXAMPLE_TARGET} PRIVATE LUSDVIEW_ENABLE_GL_THREAD=1)
  if(UNIX)
    target_link_libraries(${EXAMPLE_TARGET} PRIVATE Threads::Threads)
  endif()
  message(STATUS "lusdview: experimental threaded GL/Vulkan render path ENABLED (--threaded)")
endif()

# ---------------------------------------------------------------------------
# Warning flags (same policy as the core library)
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(LUSDVIEW_CXX_FLAGS
      "-Weverything -Wno-poison-system-directories -Wno-padded -Wno-c++98-compat -Wno-c++98-compat-pedantic -Wno-documentation -Wno-documentation-unknown-command -Wno-unused-member-function -Wno-switch-enum -Wno-exit-time-destructors -Wno-global-constructors -Wno-sign-conversion -Wno-float-equal -Wno-old-style-cast -Wno-double-promotion -Wno-missing-prototypes -Wno-covered-switch-default -Wno-zero-as-null-pointer-constant -Wno-nrvo -Wno-weak-vtables -Wno-reserved-macro-identifier -Wno-reserved-identifier -Wno-tautological-unsigned-zero-compare -Wno-unknown-warning-option -Wno-undef -Wno-implicit-int-float-conversion -Wno-implicit-float-conversion -Wno-shorten-64-to-32 -Wno-ms-bitfield-padding -Wno-mismatched-tags"
  )
  if(${CMAKE_CXX_COMPILER_VERSION} VERSION_GREATER 16)
    set(LUSDVIEW_CXX_FLAGS "${LUSDVIEW_CXX_FLAGS} -Wno-unsafe-buffer-usage")
  endif()
  if(${CMAKE_CXX_COMPILER_VERSION} VERSION_GREATER 17)
    set(LUSDVIEW_CXX_FLAGS "${LUSDVIEW_CXX_FLAGS} -Wno-switch-default")
  endif()
  # Match the core library on Clang 21+: negative capabilities require explicit
  # annotations throughout the call graph, which the viewer does not promise.
  if(LIGHTUSD_HAS_WTHREAD_SAFETY_NEGATIVE)
    set(LUSDVIEW_CXX_FLAGS "${LUSDVIEW_CXX_FLAGS} -Wno-thread-safety-negative")
  endif()
  if(NOT LIGHTUSD_NO_WERROR)
    set(LUSDVIEW_CXX_FLAGS "${LUSDVIEW_CXX_FLAGS} -Werror")
  endif()
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
  set(LUSDVIEW_CXX_FLAGS "-Wall")
  if(NOT LIGHTUSD_NO_WERROR)
    set(LUSDVIEW_CXX_FLAGS "${LUSDVIEW_CXX_FLAGS} -Werror")
  endif()
endif()

# Apply -Weverything only to project-owned C++ sources in lusdview.
set_source_files_properties(${LUSDVIEW_SOURCES}
    PROPERTIES COMPILE_FLAGS "${LUSDVIEW_CXX_FLAGS}")

if(LUSDVIEW_WITH_METAL)
  set_source_files_properties(metal/metal_renderer.cc tests/metal_renderer_test.cc
      PROPERTIES COMPILE_FLAGS "${LUSDVIEW_CXX_FLAGS}")
endif()

# Vendored C/C++ third-party code: suppress all warnings.
set_source_files_properties(
    ${LUSDVIEW_COMMON_SOURCES}
    ${COMMON_DIR}/imgui/imgui_impl_vulkan.cpp
    ${PROJECT_SOURCE_DIR}/src/external/civetweb/civetweb.c
    PROPERTIES COMPILE_FLAGS "-w")

set_target_properties(${EXAMPLE_TARGET} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

if(LIGHTUSD_BUILD_TESTS)
  include(${CMAKE_CURRENT_LIST_DIR}/tests.cmake)
endif()

# macOS is outside the Linux/Windows lusdview test matrix: register the
# watertight checks for the two Apple GPU path tracers here.
if(APPLE AND LIGHTUSD_BUILD_TESTS)
  if(LUSDVIEW_WITH_METAL_RT)
    add_test(
      NAME lusdview-metal-watertight
      COMMAND ${CMAKE_COMMAND} -E env
              "LUSDVIEW=$<TARGET_FILE:lusdview>" WATERTIGHT_BACKEND=metal
              ${LIGHTUSD_BASH_CMD}
              "${PROJECT_SOURCE_DIR}/examples/lusdview/tests/run-watertight.sh"
    )
    set_tests_properties(lusdview-metal-watertight PROPERTIES
                         SKIP_RETURN_CODE 77 TIMEOUT 900
                         LABELS "lusdview;metal;rt")
  endif()
  if(LUSDVIEW_WITH_OPENCL_RT)
    add_test(
      NAME lusdview-opencl-watertight
      COMMAND ${CMAKE_COMMAND} -E env
              "LUSDVIEW=$<TARGET_FILE:lusdview>" WATERTIGHT_BACKEND=opencl
              ${LIGHTUSD_BASH_CMD}
              "${PROJECT_SOURCE_DIR}/examples/lusdview/tests/run-watertight.sh"
    )
    set_tests_properties(lusdview-opencl-watertight PROPERTIES
                         SKIP_RETURN_CODE 77 TIMEOUT 900
                         LABELS "lusdview;gpu;opencl;rt")
  endif()
endif()
