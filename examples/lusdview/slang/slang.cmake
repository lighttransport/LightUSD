# lusdview Slang kernel toolchain (M0 of doc/d3d12-slang-plan.md).
#
# Opt-in: -DLUSDVIEW_WITH_SLANG=ON. Finds slangc (LUSDVIEW_SLANG_ROOT or PATH)
# and, for DXIL, DXC's dxcompiler library (LUSDVIEW_DXC_ROOT, or the Windows
# SDK / Slang's bundled copy on Windows). The existing CUDA-C kernel and GLSL
# shaders are untouched; nothing links the Slang outputs yet.
#
#   lusdview_slang_kernel(<name> SOURCE <file.slang> ENTRY <fn>
#                         TARGETS spirv dxil hlsl metal cuda)
# compiles one compute entry point per target into
#   ${CMAKE_CURRENT_BINARY_DIR}/slang/<name>.<ext> and an embedded header
#   <name>_<target>.h (symbol k<Name><Target>, k...Size),
# and collects everything in the custom target lusdview_slang_kernels.

set(LUSDVIEW_SLANG_ROOT "" CACHE PATH "Slang release root (contains bin/slangc)")
set(LUSDVIEW_DXC_ROOT "" CACHE PATH "DXC release root (contains lib/ or bin/ dxcompiler)")

find_program(LUSDVIEW_SLANGC slangc
  HINTS ${LUSDVIEW_SLANG_ROOT} ENV SLANG_ROOT
  PATH_SUFFIXES bin)
if(NOT LUSDVIEW_SLANGC)
  message(FATAL_ERROR "LUSDVIEW_WITH_SLANG=ON but slangc was not found; set LUSDVIEW_SLANG_ROOT")
endif()
execute_process(COMMAND ${LUSDVIEW_SLANGC} -v OUTPUT_VARIABLE _slang_ver ERROR_VARIABLE _slang_ver
                OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE)
message(STATUS "lusdview: slangc ${_slang_ver} (${LUSDVIEW_SLANGC})")

# DXIL needs dxcompiler (+ dxil on Windows) loadable by slangc.
set(_dxc_dir "")
if(LUSDVIEW_DXC_ROOT)
  foreach(_sub lib bin bin/x64)
    if(EXISTS "${LUSDVIEW_DXC_ROOT}/${_sub}/libdxcompiler.so" OR
       EXISTS "${LUSDVIEW_DXC_ROOT}/${_sub}/dxcompiler.dll" OR
       EXISTS "${LUSDVIEW_DXC_ROOT}/${_sub}/libdxcompiler.dylib")
      set(_dxc_dir "${LUSDVIEW_DXC_ROOT}/${_sub}")
      break()
    endif()
  endforeach()
endif()
set(LUSDVIEW_SLANG_HAVE_DXIL OFF)
if(_dxc_dir OR WIN32)
  set(LUSDVIEW_SLANG_HAVE_DXIL ON)
endif()
find_program(LUSDVIEW_SPIRV_VAL spirv-val HINTS ENV VULKAN_SDK PATH_SUFFIXES bin)
set(_dxc_hints ${LUSDVIEW_DXC_ROOT})
if(WIN32)
  # dxc.exe ships with the Windows 10/11 SDK (newest version last).
  file(GLOB _kits_dxc "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin/10.*/x64/dxc.exe")
  list(SORT _kits_dxc)
  foreach(_k ${_kits_dxc})
    get_filename_component(_kd "${_k}" DIRECTORY)
    list(INSERT _dxc_hints 0 "${_kd}")
  endforeach()
endif()
find_program(LUSDVIEW_DXC dxc HINTS ${_dxc_hints} PATH_SUFFIXES bin bin/x64)

set(LUSDVIEW_SLANG_DIR ${CMAKE_CURRENT_SOURCE_DIR}/slang)
set(LUSDVIEW_SLANG_OUT ${CMAKE_CURRENT_BINARY_DIR}/slang)
file(MAKE_DIRECTORY ${LUSDVIEW_SLANG_OUT})
file(GLOB_RECURSE LUSDVIEW_SLANG_MODULES CONFIGURE_DEPENDS ${LUSDVIEW_SLANG_DIR}/rt/*.slang)
add_custom_target(lusdview_slang_kernels ALL)

function(lusdview_slang_kernel name)
  cmake_parse_arguments(K "" "SOURCE;ENTRY" "TARGETS" ${ARGN})
  string(SUBSTRING "${name}" 0 1 _h)
  string(TOUPPER "${_h}" _h)
  string(SUBSTRING "${name}" 1 -1 _t)
  set(_sym "k${_h}${_t}")
  set(_outs "")
  foreach(tgt IN LISTS K_TARGETS)
    set(_extra "")
    if(tgt STREQUAL "spirv")
      set(_ext spv)
      set(_args -target spirv -profile spirv_1_5 -emit-spirv-directly)
    elseif(tgt STREQUAL "dxil")
      if(NOT LUSDVIEW_SLANG_HAVE_DXIL)
        message(STATUS "lusdview: ${name}: no DXC (set LUSDVIEW_DXC_ROOT); skipping dxil")
        continue()
      endif()
      set(_ext dxil)
      set(_args -target dxil -profile sm_6_6)
      if(_dxc_dir)
        list(APPEND _args -dxc-path ${_dxc_dir})
      endif()
    elseif(tgt STREQUAL "hlsl")
      set(_ext hlsl)
      set(_args -target hlsl -profile sm_6_6)
    elseif(tgt STREQUAL "metal")
      set(_ext metal)
      set(_args -target metal)
    elseif(tgt STREQUAL "cuda")
      set(_ext cu)
      set(_args -target cuda)
    else()
      message(FATAL_ERROR "lusdview_slang_kernel: unknown target ${tgt}")
    endif()
    set(_bin ${LUSDVIEW_SLANG_OUT}/${name}.${_ext})
    string(TOUPPER "${tgt}" _tu)
    string(SUBSTRING "${_tu}" 0 1 _a)
    string(SUBSTRING "${tgt}" 1 -1 _b)
    set(_hdr ${LUSDVIEW_SLANG_OUT}/${name}_${tgt}.h)
    add_custom_command(OUTPUT ${_bin} ${_hdr}
      COMMAND ${LUSDVIEW_SLANGC} -I ${LUSDVIEW_SLANG_DIR} ${LUSDVIEW_SLANG_DIR}/${K_SOURCE}
              -entry ${K_ENTRY} -stage compute ${_args} -o ${_bin}
      COMMAND ${CMAKE_COMMAND} -DINPUT=${_bin} -DOUTPUT=${_hdr} -DSYMBOL=${_sym}${_a}${_b}
              -P ${LUSDVIEW_SLANG_DIR}/embed_words.cmake
      DEPENDS ${LUSDVIEW_SLANG_DIR}/${K_SOURCE} ${LUSDVIEW_SLANG_MODULES}
              ${LUSDVIEW_SLANG_DIR}/embed_words.cmake
      COMMENT "slangc ${name} -> ${tgt}"
      VERBATIM)
    list(APPEND _outs ${_bin} ${_hdr})
  endforeach()
  add_custom_target(lusdview_slang_${name} DEPENDS ${_outs})
  add_dependencies(lusdview_slang_kernels lusdview_slang_${name})
endfunction()

lusdview_slang_kernel(smoke SOURCE rt/entry/smoke.slang ENTRY smoke
                      TARGETS spirv dxil hlsl metal cuda)
lusdview_slang_kernel(core_smoke SOURCE rt/entry/core_smoke.slang ENTRY coreSmoke
                      TARGETS spirv dxil hlsl metal cuda)

set(LUSDVIEW_SLANG_SWBVH_HEADERS "")
# M2 native Slang: probe kernel (camera rays + BVH traversal) on the compute-
# BVH layout, plus the glslang reference (raytrace_swbvh.comp with
# LUSDVIEW_SW_PROBE_HITT). LUSDVIEW_RT_SLANG=native|probe selects them.
set(_native_bin ${LUSDVIEW_SLANG_OUT}/swbvh_native.spv)
set(_native_hdr ${LUSDVIEW_SLANG_OUT}/swbvh_native_slang.h)
add_custom_command(OUTPUT ${_native_bin} ${_native_hdr}
  COMMAND ${LUSDVIEW_SLANGC} -I ${LUSDVIEW_SLANG_DIR} ${LUSDVIEW_SLANG_DIR}/rt/entry/swbvh_probe.slang
          -entry main -stage compute -target spirv -profile spirv_1_5 -fvk-use-scalar-layout
          -o ${_native_bin}
  COMMAND ${CMAKE_COMMAND} -DINPUT=${_native_bin} -DOUTPUT=${_native_hdr} -DSYMBOL=kSlangSwbvhNative
          -P ${LUSDVIEW_SLANG_DIR}/embed_words.cmake
  DEPENDS ${LUSDVIEW_SLANG_DIR}/rt/entry/swbvh_probe.slang ${LUSDVIEW_SLANG_MODULES}
  COMMENT "slangc swbvh_probe.slang (native)" VERBATIM)
list(APPEND LUSDVIEW_SLANG_SWBVH_HEADERS ${_native_hdr})
# Native Slang production path tracers (path = no MaterialX graph, path_full =
# with it), ported from raytrace_swbvh.comp; replace Path/PathFull under
# LUSDVIEW_RT_SLANG=native.
foreach(_np path:kSlangSwbvhPathNative path_full:kSlangSwbvhPathFullNative
               preview:kSlangSwbvhPreviewNative preview_full:kSlangSwbvhPreviewFullNative)
  string(REPLACE ":" ";" _np "${_np}")
  list(GET _np 0 _npn)
  list(GET _np 1 _nps)
  # The MaterialX variant is built at -O0: Slang's default optimizer inlines
  # the graph evaluator and texture samplers into one huge function, which the
  # NVIDIA driver (620.70) compiles into code that MMU-faults (Xid 13) and AMD
  # drivers time out on. -O0 keeps functions separate like glslang does;
  # its output is bit-identical to glslang on the 5060 Ti.
  set(_npath_opt "")
  if(_npn STREQUAL "path_full" OR _npn STREQUAL "preview_full")
    set(_npath_opt -O0)
  endif()
  set(_npath_bin ${LUSDVIEW_SLANG_OUT}/swbvh_${_npn}_native.spv)
  set(_npath_hdr ${LUSDVIEW_SLANG_OUT}/swbvh_${_npn}_native_slang.h)
  add_custom_command(OUTPUT ${_npath_bin} ${_npath_hdr}
    COMMAND ${LUSDVIEW_SLANGC} ${_npath_opt} -I ${LUSDVIEW_SLANG_DIR} ${LUSDVIEW_SLANG_DIR}/rt/vk/swbvh_${_npn}.slang
            -entry main -stage compute -target spirv -profile spirv_1_5 -fvk-use-scalar-layout
            -warnings-disable 41012,41018,41035 -o ${_npath_bin}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_npath_bin} -DOUTPUT=${_npath_hdr} -DSYMBOL=${_nps}
            -P ${LUSDVIEW_SLANG_DIR}/embed_words.cmake
    DEPENDS ${LUSDVIEW_SLANG_DIR}/rt/vk/swbvh_${_npn}.slang ${LUSDVIEW_SLANG_MODULES}
    COMMENT "slangc swbvh_${_npn}.slang (native path tracer)" VERBATIM)
  list(APPEND LUSDVIEW_SLANG_SWBVH_HEADERS ${_npath_hdr})
endforeach()
find_program(LUSDVIEW_GLSLANG glslangValidator HINTS ENV VULKAN_SDK PATH_SUFFIXES bin)
if(LUSDVIEW_GLSLANG)
  set(_probe_bin ${LUSDVIEW_SLANG_OUT}/swbvh_probe_glsl.spv)
  set(_probe_hdr ${LUSDVIEW_SLANG_OUT}/swbvh_probe_glsl.h)
  add_custom_command(OUTPUT ${_probe_bin} ${_probe_hdr}
    COMMAND ${LUSDVIEW_GLSLANG} -V --target-env vulkan1.1 -DLUSDVIEW_SW_DISABLE_MTLX=1
            -DLUSDVIEW_SW_PROBE_HITT=1 ${CMAKE_CURRENT_SOURCE_DIR}/vk/shaders/raytrace_swbvh.comp
            -o ${_probe_bin}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_probe_bin} -DOUTPUT=${_probe_hdr} -DSYMBOL=kGlslSwbvhProbe
            -P ${LUSDVIEW_SLANG_DIR}/embed_words.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/vk/shaders/raytrace_swbvh.comp
    COMMENT "glslang raytrace_swbvh.comp (probe reference)" VERBATIM)
  list(APPEND LUSDVIEW_SLANG_SWBVH_HEADERS ${_probe_hdr})
  set(LUSDVIEW_HAVE_GLSL_PROBE ON)
endif()
# D3D12 (M3): the same two path tracers as DXIL, with LUSDVIEW_SW_D3D12 (row
# band offset at b1; D3D12 has no dispatch base). Registers follow Slang's
# automatic HLSL mapping of the Vulkan bindings (see d3d12/d3d12_raytracer.cc).
set(LUSDVIEW_SLANG_D3D12_HEADERS "")
if(LUSDVIEW_SLANG_HAVE_DXIL)
  foreach(_np path:kSlangSwbvhPathDxil path_full:kSlangSwbvhPathFullDxil)
    string(REPLACE ":" ";" _np "${_np}")
    list(GET _np 0 _npn)
    list(GET _np 1 _nps)
    set(_dx_args -target dxil -profile sm_6_6)
    if(_dxc_dir)
      list(APPEND _dx_args -dxc-path ${_dxc_dir})
    endif()
    set(_dx_bin ${LUSDVIEW_SLANG_OUT}/swbvh_${_npn}_d3d12.dxil)
    set(_dx_hdr ${LUSDVIEW_SLANG_OUT}/swbvh_${_npn}_d3d12.h)
    add_custom_command(OUTPUT ${_dx_bin} ${_dx_hdr}
      # -O0 (DXC -Od): the optimized DXIL is one fully inlined function that
      # the AMD RX 570 D3D12 driver did not finish compiling in 10+ minutes;
      # -Od compiles in ~30 s (same lesson as the Vulkan MaterialX variant).
      COMMAND ${LUSDVIEW_SLANGC} -O0 -DLUSDVIEW_SW_D3D12=1 -I ${LUSDVIEW_SLANG_DIR}
              ${LUSDVIEW_SLANG_DIR}/rt/vk/swbvh_${_npn}.slang
              -entry main -stage compute ${_dx_args}
              -warnings-disable 41012,41018,41035 -o ${_dx_bin}
      COMMAND ${CMAKE_COMMAND} -DINPUT=${_dx_bin} -DOUTPUT=${_dx_hdr} -DSYMBOL=${_nps}
              -P ${LUSDVIEW_SLANG_DIR}/embed_words.cmake
      DEPENDS ${LUSDVIEW_SLANG_DIR}/rt/vk/swbvh_${_npn}.slang ${LUSDVIEW_SLANG_MODULES}
      COMMENT "slangc swbvh_${_npn}.slang -> DXIL (D3D12)" VERBATIM)
    list(APPEND LUSDVIEW_SLANG_D3D12_HEADERS ${_dx_hdr})
  endforeach()
  # Wavefront kernels (rt/wf/path_wf.slang, WF_KERNEL 0-4): Slang -> HLSL ->
  # dxc -O3. Each kernel is small enough for the AMD D3D12 compiler to
  # optimize in seconds. DXC -O1 (what slangc -O1/-O2 hand to DXC) crashes
  # that compiler on these kernels; -O3 and -Od do not. The trace and walk
  # kernels have a no-alpha-mask variant for scenes without cutouts.
  set(LUSDVIEW_SLANG_HAVE_WF OFF)
  if(LUSDVIEW_DXC)
    set(LUSDVIEW_SLANG_HAVE_WF ON)
    set(_wf_src ${LUSDVIEW_SLANG_DIR}/rt/wf/path_wf.slang)
    foreach(_w init:0:0 trace:1:0 surface:2:0 shade:3:0 walk:4:0 shadow:5:0 sort:6:0 trace_nomask:1:1 walk_nomask:4:1)
      string(REPLACE ":" ";" _w "${_w}")
      list(GET _w 0 _wn)
      list(GET _w 1 _wk)
      list(GET _w 2 _wnomask)
      set(_wf_defs -DLUSDVIEW_SW_D3D12=1 -DWF_KERNEL=${_wk} -DWF_STACK=32)
      if(_wnomask)
        list(APPEND _wf_defs -DWF_NO_ALPHA_MASK=1)
      endif()
      string(REPLACE "_" ";" _wparts "${_wn}")
      set(_wsym "kSlangWf")
      foreach(_p ${_wparts})
        string(SUBSTRING "${_p}" 0 1 _p0)
        string(TOUPPER "${_p0}" _p0)
        string(SUBSTRING "${_p}" 1 -1 _p1)
        string(APPEND _wsym "${_p0}${_p1}")
      endforeach()
      string(APPEND _wsym "Dxil")
      set(_wf_hlsl ${LUSDVIEW_SLANG_OUT}/wf_${_wn}.hlsl)
      set(_wf_bin ${LUSDVIEW_SLANG_OUT}/wf_${_wn}.dxil)
      set(_wf_hdr ${LUSDVIEW_SLANG_OUT}/wf_${_wn}.h)
      add_custom_command(OUTPUT ${_wf_bin} ${_wf_hdr}
        COMMAND ${LUSDVIEW_SLANGC} -O2 ${_wf_defs} -I ${LUSDVIEW_SLANG_DIR} ${_wf_src}
                -entry main -stage compute -target hlsl -profile sm_6_6
                -warnings-disable 41012,41018,41035 -o ${_wf_hlsl}
        COMMAND ${LUSDVIEW_DXC} -T cs_6_6 -E main -O3 -HV 2021 ${_wf_hlsl} -Fo ${_wf_bin}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${_wf_bin} -DOUTPUT=${_wf_hdr} -DSYMBOL=${_wsym}
                -P ${LUSDVIEW_SLANG_DIR}/embed_words.cmake
        DEPENDS ${_wf_src} ${LUSDVIEW_SLANG_DIR}/rt/wf/wf_trace.slangh
                ${LUSDVIEW_SLANG_DIR}/rt/vk/swbvh_path_shared.slang ${LUSDVIEW_SLANG_MODULES}
        COMMENT "slangc + dxc -O3 path_wf.slang (${_wn}) -> DXIL (D3D12 wavefront)" VERBATIM)
      list(APPEND LUSDVIEW_SLANG_D3D12_HEADERS ${_wf_hdr})
    endforeach()
  else()
    message(STATUS "lusdview: dxc not found; D3D12 wavefront kernels disabled (megakernel only)")
  endif()
  add_custom_target(lusdview_slang_d3d12 DEPENDS ${LUSDVIEW_SLANG_D3D12_HEADERS})
  add_dependencies(lusdview_slang_kernels lusdview_slang_d3d12)
endif()
add_custom_target(lusdview_slang_swbvh DEPENDS ${LUSDVIEW_SLANG_SWBVH_HEADERS})
add_dependencies(lusdview_slang_kernels lusdview_slang_swbvh)

# Validate the generated code with the vendor tools that are available.
if(BUILD_TESTING OR LIGHTUSD_BUILD_TESTS)
  add_test(NAME lusdview_slang_smoke
    COMMAND ${CMAKE_COMMAND}
      -DOUT=${LUSDVIEW_SLANG_OUT} -DSPIRV_VAL=${LUSDVIEW_SPIRV_VAL} -DDXC=${LUSDVIEW_DXC}
      -DHAVE_DXIL=${LUSDVIEW_SLANG_HAVE_DXIL}
      -P ${LUSDVIEW_SLANG_DIR}/check_smoke.cmake)
endif()
