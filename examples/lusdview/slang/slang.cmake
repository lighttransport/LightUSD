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
find_program(LUSDVIEW_DXC dxc HINTS ${LUSDVIEW_DXC_ROOT} PATH_SUFFIXES bin bin/x64)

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
              -P ${CMAKE_CURRENT_SOURCE_DIR}/cuda/embed_binary.cmake
      DEPENDS ${LUSDVIEW_SLANG_DIR}/${K_SOURCE} ${LUSDVIEW_SLANG_MODULES}
              ${CMAKE_CURRENT_SOURCE_DIR}/cuda/embed_binary.cmake
      COMMENT "slangc ${name} -> ${tgt}"
      VERBATIM)
    list(APPEND _outs ${_bin} ${_hdr})
  endforeach()
  add_custom_target(lusdview_slang_${name} DEPENDS ${_outs})
  add_dependencies(lusdview_slang_kernels lusdview_slang_${name})
endfunction()

lusdview_slang_kernel(smoke SOURCE rt/entry/smoke.slang ENTRY smoke
                      TARGETS spirv dxil hlsl metal cuda)

# Validate the generated code with the vendor tools that are available.
if(BUILD_TESTING OR LIGHTUSD_BUILD_TESTS)
  add_test(NAME lusdview_slang_smoke
    COMMAND ${CMAKE_COMMAND}
      -DOUT=${LUSDVIEW_SLANG_OUT} -DSPIRV_VAL=${LUSDVIEW_SPIRV_VAL} -DDXC=${LUSDVIEW_DXC}
      -DHAVE_DXIL=${LUSDVIEW_SLANG_HAVE_DXIL}
      -P ${LUSDVIEW_SLANG_DIR}/check_smoke.cmake)
endif()
