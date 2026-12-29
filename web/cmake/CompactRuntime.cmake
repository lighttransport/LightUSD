# SPDX-License-Identifier: Apache-2.0
# Link the shared parser and stage once. Every factory invocation still
# creates a fresh Emscripten instance with its own handles and linear memory.
set(TYDRA_LINK_FLAGS "${LIGHTUSD_FEATURE_EMCC_LINK_FLAGS}")
set(bridge "")
foreach(api validator-api core-api image-api render-delegate render-api render-api-core tydra-api)
  set(path "${PROJECT_SOURCE_DIR}/${api}.js")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
  file(READ "${path}" body)
  if(api STREQUAL "validator-api")
    string(APPEND bridge "if (Module['lightusdRole'] === 'validator') {\n")
  elseif(api STREQUAL "core-api")
    string(APPEND bridge "} else {\n")
  elseif(api STREQUAL "render-delegate")
    string(APPEND bridge "if (Module['lightusdRole'] === 'core') {\n")
  elseif(api STREQUAL "render-api")
    string(APPEND bridge "} else {\n")
  endif()
  string(APPEND bridge "${body}\n")
endforeach()
string(APPEND bridge "}\n}\n")
set(post "${CMAKE_CURRENT_BINARY_DIR}/compact-api.js")
file(GENERATE OUTPUT "${post}" CONTENT "${bridge}")
string(APPEND TYDRA_LINK_FLAGS " --post-js \"${post}\"")
set_property(TARGET lightusd_tydra_wasm APPEND PROPERTY LINK_DEPENDS "${post}")

foreach(role core validator)
  if(role STREQUAL "core")
    set(name "${BUILD_TARGET}")
  else()
    set(name "${VALIDATOR_OUTPUT}")
  endif()
  set(wrapper "${CMAKE_CURRENT_BINARY_DIR}/${name}.js")
  configure_file(cmake/compact-factory.js.in "${wrapper}" @ONLY)
  set(output "${OUTPUT_WASM_DIR}/${name}.js")
  add_custom_command(OUTPUT "${output}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${OUTPUT_WASM_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${wrapper}" "${output}"
    DEPENDS "${wrapper}" VERBATIM)
  add_custom_target(lightusd_${role}_wasm DEPENDS "${output}" lightusd_tydra_wasm)
  add_dependencies(lightusd_core_distribution lightusd_${role}_wasm)
endforeach()

# These archive members are unused by the browser ABI. Avoid compiling
# desktop encoders, shader execution, mesh authoring and session management.
# Keep the decoders and conversion code that actually feed the web exports.
function(lightusd_compact_exclude target pattern)
  if(TARGET ${target})
    get_target_property(files ${target} SOURCES)
    list(FILTER files EXCLUDE REGEX "${pattern}")
    set_property(TARGET ${target} PROPERTY SOURCES "${files}")
  endif()
endfunction()
lightusd_compact_exclude(lightusd_textools
  "/(tir_.*|envmap_.*|texpipe_(mip|disp|cube|alpha|normal|octa)|texcomp(_(astc|bc6h|etc2|eac))?)[.]c$")
lightusd_compact_exclude(lightusd_tinyvdb
  "/(tvdb_memory|tinyvdb_(sparse.*|mesh|tet.*|sdf_tree|winding|thread|lifecycle))[.]c$")
lightusd_compact_exclude(tydra "/lightrt/mtlxrender/.*[.]c$")
lightusd_compact_exclude(lightusd_render_impl "/render-session[.]cc$")
lightusd_compact_exclude(lightusd_render_data "/mesh-index[.]cc$")
lightusd_compact_exclude(lightusd_pcp "/batched-compose[.]cc$")
lightusd_compact_exclude(lightusd_core_impl
  "/(dependency-report|property-trace|change-set(-diff)?|prim-printer|physics-(resolve|query|collision)|usd-(render|semantics|ar|mtlx|lux|lod|media)|geom-boundable|usd-geom-model)[.]cc$")
