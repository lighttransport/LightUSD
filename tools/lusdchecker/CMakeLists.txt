cmake_minimum_required(VERSION 3.16)

# lusdchecker uses only the dependency-free core library. Build that target on
# demand when the top-level project has not enabled another core consumer.
if(NOT TARGET lightusd_core)
  add_subdirectory(${PROJECT_SOURCE_DIR}/src
                   ${CMAKE_BINARY_DIR}/lusdchecker_core_build)
endif()

add_library(lusdchecker_lib STATIC lusdchecker.cc checker-cli.cc checker-options.cc report.cc checker-memory.cc checker-media.cc)
target_link_libraries(lusdchecker_lib PUBLIC lightusd_validation)
target_compile_features(lusdchecker_lib PUBLIC cxx_std_17)
target_include_directories(lusdchecker_lib PUBLIC ${PROJECT_SOURCE_DIR}/src
                                               ${CMAKE_CURRENT_SOURCE_DIR})
add_executable(lusdchecker main.cc)
target_link_libraries(lusdchecker PRIVATE lusdchecker_lib)

if(COMMAND add_sanitizers)
  add_sanitizers(lusdchecker)
endif()

set_target_properties(lusdchecker PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

if(LIGHTUSD_BUILD_TESTS)
  add_executable(lusdchecker_custom_example custom-checker-example.cc)
  target_link_libraries(lusdchecker_custom_example PRIVATE lusdchecker_lib)
  add_test(NAME lusdchecker_validation_contracts
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test-validation.py $<TARGET_FILE:lusdchecker>
      --custom-checker $<TARGET_FILE:lusdchecker_custom_example>)
  # MuJoCo Menagerie MJCF -> USD physics verification (doc/mujoco-menagerie-physics-report.md).
  # Skips (exit 77) unless the dataset and the MuJoCo / usd-core python wheels are given:
  #   -DLIGHTUSD_MENAGERIE_DIR=<mujoco_menagerie checkout>
  #   -DLIGHTUSD_MENAGERIE_MUJOCO_PATH=<dir with the mujoco wheel>
  #   -DLIGHTUSD_MENAGERIE_USD_CORE=<usd-core site-packages>
  # (environment MUJOCO_MENAGERIE_DIR is the default for the first). The full dataset takes
  # minutes; the ctest runs a four-model subset, `--self-test` runs without any dataset.
  set(LIGHTUSD_MENAGERIE_DIR "$ENV{MUJOCO_MENAGERIE_DIR}" CACHE PATH "MuJoCo Menagerie checkout")
  set(LIGHTUSD_MENAGERIE_MUJOCO_PATH "" CACHE PATH "Directory holding the mujoco python wheel")
  set(LIGHTUSD_MENAGERIE_USD_CORE "" CACHE PATH "Site-packages of the stock usd-core wheel")
  add_test(NAME tool-menagerie-physics-self-test
    COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/mujoco-menagerie-physics.py --self-test)
  set_tests_properties(tool-menagerie-physics-self-test PROPERTIES LABELS "tools;physics")
  if(TARGET urdf-to-usd AND TARGET physics_snapshot_dump)
    if(LIGHTUSD_MENAGERIE_DIR)
      set(_menagerie "${LIGHTUSD_MENAGERIE_DIR}")
    else()
      set(_menagerie "/nonexistent-menagerie")
    endif()
    set(_menagerie_args --strict --jobs 4 --snapshot-tool $<TARGET_FILE:physics_snapshot_dump>
        --include "/(universal_robots_ur5e|franka_emika_panda|unitree_g1|trossen_wx250s)/")
    if(LIGHTUSD_MENAGERIE_MUJOCO_PATH)
      list(APPEND _menagerie_args --mujoco-path ${LIGHTUSD_MENAGERIE_MUJOCO_PATH})
    endif()
    if(LIGHTUSD_MENAGERIE_USD_CORE)
      list(APPEND _menagerie_args --usd-core ${LIGHTUSD_MENAGERIE_USD_CORE})
    endif()
    add_test(NAME tool-menagerie-physics
      COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/mujoco-menagerie-physics.py ${_menagerie}
              $<TARGET_FILE:urdf-to-usd> $<TARGET_FILE:lusdchecker> ${_menagerie_args})
    set_tests_properties(tool-menagerie-physics PROPERTIES
      SKIP_RETURN_CODE 77 LABELS "tools;physics;corpus" TIMEOUT 900)
  endif()

  # USD -> MJCF round trip (same dataset and variables): export the converted scenes with usd-to-mjcf and
  # compare the models MuJoCo compiles from the original and the export.
  add_test(NAME tool-menagerie-export-self-test
    COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/mujoco-menagerie-export.py --self-test)
  set_tests_properties(tool-menagerie-export-self-test PROPERTIES LABELS "tools;physics")
  if(TARGET urdf-to-usd AND TARGET usd-to-mjcf)
    if(LIGHTUSD_MENAGERIE_DIR)
      set(_menagerie "${LIGHTUSD_MENAGERIE_DIR}")
    else()
      set(_menagerie "/nonexistent-menagerie")
    endif()
    set(_export_args --strict --jobs 4
        --include "/(universal_robots_ur5e|franka_emika_panda|unitree_g1|trossen_wx250s|agility_cassie|flybody)/")
    if(LIGHTUSD_MENAGERIE_MUJOCO_PATH)
      list(APPEND _export_args --mujoco-path ${LIGHTUSD_MENAGERIE_MUJOCO_PATH})
    endif()
    add_test(NAME tool-menagerie-export
      COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/mujoco-menagerie-export.py ${_menagerie}
              $<TARGET_FILE:urdf-to-usd> $<TARGET_FILE:usd-to-mjcf> ${_export_args})
    set_tests_properties(tool-menagerie-export PROPERTIES
      SKIP_RETURN_CODE 77 LABELS "tools;physics;corpus" TIMEOUT 900)
  endif()

  # Dynamic parity: step the original MJCF and the exported one in MuJoCo with the same controls.
  add_test(NAME tool-menagerie-dynamics-self-test
    COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/mujoco-menagerie-dynamics.py --self-test)
  set_tests_properties(tool-menagerie-dynamics-self-test PROPERTIES LABELS "tools;physics")
  if(TARGET urdf-to-usd AND TARGET usd-to-mjcf)
    if(LIGHTUSD_MENAGERIE_DIR)
      set(_menagerie "${LIGHTUSD_MENAGERIE_DIR}")
    else()
      set(_menagerie "/nonexistent-menagerie")
    endif()
    set(_dyn_args --jobs 4
        --include "/(universal_robots_ur5e|franka_emika_panda|agility_cassie|flybody|shadow_dexee|agilex_piper|toddlerbot_2xc)/")
    if(LIGHTUSD_MENAGERIE_MUJOCO_PATH)
      list(APPEND _dyn_args --mujoco-path ${LIGHTUSD_MENAGERIE_MUJOCO_PATH})
    endif()
    add_test(NAME tool-menagerie-dynamics
      COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/mujoco-menagerie-dynamics.py ${_menagerie}
              $<TARGET_FILE:urdf-to-usd> $<TARGET_FILE:usd-to-mjcf> ${_dyn_args})
    set_tests_properties(tool-menagerie-dynamics PROPERTIES
      SKIP_RETURN_CODE 77 LABELS "tools;physics;corpus" TIMEOUT 900)
  endif()

  # Rangefinder casts vs MuJoCo's rangefinder sensor on a scene of primitives.
  add_test(NAME tool-sensor-rangefinder-self-test
    COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/sensor-rangefinder-mujoco.py --self-test)
  set_tests_properties(tool-sensor-rangefinder-self-test PROPERTIES LABELS "tools;physics")
  if(TARGET urdf-to-usd AND TARGET usd-sensors)
    add_test(NAME tool-sensor-rangefinder
      COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/sensor-rangefinder-mujoco.py $<TARGET_FILE:urdf-to-usd> $<TARGET_FILE:usd-sensors>)
    set_tests_properties(tool-sensor-rangefinder PROPERTIES SKIP_RETURN_CODE 77 LABELS "tools;physics")
    if(LIGHTUSD_MENAGERIE_MUJOCO_PATH)
      set_tests_properties(tool-sensor-rangefinder PROPERTIES ENVIRONMENT "PYTHONPATH=${LIGHTUSD_MENAGERIE_MUJOCO_PATH}")
    endif()
  endif()

  # Convex decomposition on real Menagerie meshes: coverage, no worse concavity, parts compile in MuJoCo.
  add_test(NAME tool-collision-gen-self-test
    COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/collision-gen-corpus.py --self-test)
  set_tests_properties(tool-collision-gen-self-test PROPERTIES SKIP_RETURN_CODE 77 LABELS "tools;physics")
  if(TARGET usd-collision-gen)
    if(LIGHTUSD_MENAGERIE_DIR)
      set(_cg_menagerie "${LIGHTUSD_MENAGERIE_DIR}")
    else()
      set(_cg_menagerie "/nonexistent-menagerie")
    endif()
    add_test(NAME tool-collision-gen-corpus
      COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/collision-gen-corpus.py ${_cg_menagerie} $<TARGET_FILE:usd-collision-gen> --strict)
    set_tests_properties(tool-collision-gen-corpus PROPERTIES SKIP_RETURN_CODE 77 LABELS "tools;physics;corpus" TIMEOUT 900)
    if(LIGHTUSD_MENAGERIE_MUJOCO_PATH)
      set_tests_properties(tool-collision-gen-corpus PROPERTIES ENVIRONMENT "PYTHONPATH=${LIGHTUSD_MENAGERIE_MUJOCO_PATH}")
    endif()
  endif()

  # Mass properties from collider shapes vs MuJoCo's own geom-derived inertia on the converted scenes.
  add_test(NAME tool-mass-properties-self-test
    COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/mass-properties-mujoco.py --self-test)
  set_tests_properties(tool-mass-properties-self-test PROPERTIES LABELS "tools;physics")
  if(TARGET urdf-to-usd AND TARGET usd-to-mjcf AND TARGET usd-mass-props)
    if(LIGHTUSD_MENAGERIE_DIR)
      set(_menagerie "${LIGHTUSD_MENAGERIE_DIR}")
    else()
      set(_menagerie "/nonexistent-menagerie")
    endif()
    set(_mass_args --jobs 4 --include "/(universal_robots_ur5e|franka_emika_panda|unitree_g1|trossen_wx250s|agility_cassie|flybody)/")
    if(LIGHTUSD_MENAGERIE_MUJOCO_PATH)
      list(APPEND _mass_args --mujoco-path ${LIGHTUSD_MENAGERIE_MUJOCO_PATH})
    endif()
    add_test(NAME tool-mass-properties
      COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/mass-properties-mujoco.py ${_menagerie}
              $<TARGET_FILE:urdf-to-usd> $<TARGET_FILE:usd-to-mjcf> $<TARGET_FILE:usd-mass-props> ${_mass_args})
    set_tests_properties(tool-mass-properties PROPERTIES
      SKIP_RETURN_CODE 77 LABELS "tools;physics;corpus" TIMEOUT 600)
  endif()

  # Sim-readiness lint of the converted Menagerie scenes: no errors (importer defects), score floor.
  if(TARGET urdf-to-usd AND TARGET simready-lint)
    if(LIGHTUSD_MENAGERIE_DIR)
      set(_menagerie "${LIGHTUSD_MENAGERIE_DIR}")
    else()
      set(_menagerie "/nonexistent-menagerie")
    endif()
    add_test(NAME tool-menagerie-simready-lint
      COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/simready-lint-corpus.py ${_menagerie}
              $<TARGET_FILE:urdf-to-usd> $<TARGET_FILE:simready-lint> --jobs 4
              --include "/(universal_robots_ur5e|franka_emika_panda|unitree_g1|trossen_wx250s|agility_cassie|flybody)/")
    set_tests_properties(tool-menagerie-simready-lint PROPERTIES
      SKIP_RETURN_CODE 77 LABELS "tools;physics;corpus" TIMEOUT 600)
  endif()

  add_test(NAME lusdchecker_definition_export
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test-export-definitions.py)
  add_test(NAME lusdchecker_definition_tables
    COMMAND python3 ${PROJECT_SOURCE_DIR}/scripts/generate-checker-definitions.py --check)
  add_test(NAME lusdchecker_valid
    COMMAND lusdchecker --groups core
            ${PROJECT_SOURCE_DIR}/tests/usda/cube.usda)
  set_tests_properties(lusdchecker_valid PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED")

  add_test(NAME lusdchecker_invalid
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule core.layer.metersPerUnit -- $<TARGET_FILE:lusdchecker> --groups core
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/invalid-layer.usda)

  # Joint body targets: an uncomposed target below a composition arc may be supplied
  # by composition (no finding); a target that is only a typeless `over` is unresolved.
  add_test(NAME lusdchecker_physics_joint_target_under_arc
    COMMAND lusdchecker --groups physics
            ${PROJECT_SOURCE_DIR}/tests/usda/validation/valid/physics-joint-target-under-arc.usda)
  set_tests_properties(lusdchecker_physics_joint_target_under_arc PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED")
  # Plane colliders are static or kinematic only.
  add_test(NAME lusdchecker_physics_plane_dynamic
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule physics.collider.planeDynamic -- $<TARGET_FILE:lusdchecker> --groups physics
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/collider-plane-dynamic.usda)
  add_test(NAME lusdchecker_physics_plane_static
    COMMAND lusdchecker --groups physics ${CMAKE_CURRENT_SOURCE_DIR}/testdata/collider-plane-static.usda)
  set_tests_properties(lusdchecker_physics_plane_static PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED")
  # Physics rules apply only to prims the stage traverses: the same faults under `over`, `class` and an inactive
  # prim are silent (as in OpenUSD), and reported under a `def`. The off-stage file is also run composed.
  foreach(mode layer composed)
    set(_composed "")
    if(mode STREQUAL "composed")
      set(_composed --composed -s)
    endif()
    add_test(NAME lusdchecker_physics_off_stage_${mode}
      COMMAND lusdchecker --groups physics ${_composed} ${PROJECT_SOURCE_DIR}/tests/usda/validation/checker-physics/physics-off-stage.usda)
    set_tests_properties(lusdchecker_physics_off_stage_${mode} PROPERTIES PASS_REGULAR_EXPRESSION "Result: PASSED")
    foreach(rule physics.joint.bodyTarget physics.mass physics.collider.planeDynamic)
      add_test(NAME lusdchecker_physics_on_stage_${mode}_${rule}
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule ${rule} -- $<TARGET_FILE:lusdchecker> --groups physics ${_composed}
                ${PROJECT_SOURCE_DIR}/tests/usda/validation/checker-physics/physics-on-stage.usda)
    endforeach()
    # An `over` that fills in a child supplied by an arc is defined by composition: still checked.
    add_test(NAME lusdchecker_physics_over_under_arc_${mode}
      COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule physics.joint.bodyTarget -- $<TARGET_FILE:lusdchecker> --groups physics ${_composed}
              ${PROJECT_SOURCE_DIR}/tests/usda/validation/checker-physics/physics-over-under-arc.usda)
  endforeach()
  # A joint's targets as composition leaves them: dropped when an inner external reference cannot express them,
  # kept through an internal reference; a target that names no prim has no body, whatever lies above it.
  add_test(NAME lusdchecker_physics_joint_nested_reference
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule physics.joint.noEnabledRigidBody -- $<TARGET_FILE:lusdchecker> --groups physics --composed -s
            ${PROJECT_SOURCE_DIR}/tests/usda/validation/checker-physics/joint-nested-ref.usda)
  add_test(NAME lusdchecker_physics_joint_internal_reference
    COMMAND lusdchecker --groups physics --composed -s ${PROJECT_SOURCE_DIR}/tests/usda/validation/checker-physics/joint-internal-ref.usda)
  set_tests_properties(lusdchecker_physics_joint_internal_reference PROPERTIES PASS_REGULAR_EXPRESSION "Result: PASSED")
  add_test(NAME lusdchecker_physics_joint_missing_target_under_body
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule physics.joint.noEnabledRigidBody -- $<TARGET_FILE:lusdchecker> --groups physics
            ${PROJECT_SOURCE_DIR}/tests/usda/validation/checker-physics/joint-missing-target-under-body.usda)
  add_test(NAME lusdchecker_physics_joint_target_over_only
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule physics.joint.bodyTarget -- $<TARGET_FILE:lusdchecker> --groups physics
            ${PROJECT_SOURCE_DIR}/tests/usda/validation/invalid/physics-joint-target-over-only.usda)

  # usdLuxValidators:EncapsulationRulesValidator and usdMediaValidators:* (see
  # tests/checker-parity.py for the comparison with the reference usdchecker).
  add_test(NAME lusdchecker_lux_encapsulation_valid
    COMMAND lusdchecker --groups lux
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/lux-encapsulation-valid.usda)
  set_tests_properties(lusdchecker_lux_encapsulation_valid PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED - no issues found")
  foreach(_rule lightUnderConnectable lightFilterUnderMaterial
                connectableInNonContainer invalidConnectableHierarchy)
    add_test(NAME lusdchecker_lux_encapsulation_${_rule}
      COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1
              --rule lux.encapsulation.${_rule} -- $<TARGET_FILE:lusdchecker> --groups lux
              ${CMAKE_CURRENT_SOURCE_DIR}/testdata/lux-encapsulation-invalid.usda)
  endforeach()
  add_test(NAME lusdchecker_media_authorship_inputs
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1
            --rule core.media.authorshipInputsPaired -- $<TARGET_FILE:lusdchecker> --groups core
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/media-authorship-inputs.usda)
  # Shadowed / duplicate applications exist only in the prim stack: --composed.
  foreach(_case shadow duplicate)
    add_test(NAME lusdchecker_media_authorship_${_case}
      COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 0
              --rule core.media.authorshipApplication -- $<TARGET_FILE:lusdchecker> --groups core
              --composed --skip-variants
              ${CMAKE_CURRENT_SOURCE_DIR}/testdata/media-authorship-${_case}.usda)
  endforeach()

  # PhysicsJointChecker.JointNoEnabledRigidBody: both targets are disabled or non-bodies.
  add_test(NAME lusdchecker_physics_joint_no_enabled_body
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule physics.joint.noEnabledRigidBody -- $<TARGET_FILE:lusdchecker> --groups physics
            ${PROJECT_SOURCE_DIR}/tests/usda/validation/invalid/physics-joint-no-enabled-body.usda)

  add_test(NAME lusdchecker_physics_mjc_tendon_sidesites
    COMMAND lusdchecker --groups physics
            ${PROJECT_SOURCE_DIR}/tests/usda/validation/valid/physics-mjc-tendon-sidesites.usda)
  set_tests_properties(lusdchecker_physics_mjc_tendon_sidesites PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED - no issues found")

  add_test(NAME lusdchecker_physics_mjc_sidesites_bad
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule physics.extension.mjc.array -- $<TARGET_FILE:lusdchecker> --groups physics
            ${PROJECT_SOURCE_DIR}/tests/usda/validation/invalid/physics-mjc-sidesites-bad.usda)

  add_test(NAME lusdchecker_json
    COMMAND lusdchecker --json --groups core
            ${PROJECT_SOURCE_DIR}/tests/usda/cube.usda)
  set_tests_properties(lusdchecker_json PROPERTIES
    PASS_REGULAR_EXPRESSION "\"valid\":true")

  add_test(NAME lusdchecker_usdc
    COMMAND lusdchecker --core-only
            ${PROJECT_SOURCE_DIR}/tests/usdc/cone-000.usdc)

  add_test(NAME lusdchecker_usdz
    COMMAND lusdchecker --core-only
            ${PROJECT_SOURCE_DIR}/models/cube.usdz)

  add_test(NAME lusdchecker_strict_warning
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule core.composition.over -- $<TARGET_FILE:lusdchecker> --strict --core-only
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/warning-only.usda)

  add_test(NAME lusdchecker_materialx
    COMMAND lusdchecker
            ${PROJECT_SOURCE_DIR}/tests/feat/mtlx/data/basic_openpbr.mtlx)

  add_test(NAME lusdchecker_materialx_invalid
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule shade.materialX.nodeReference -- $<TARGET_FILE:lusdchecker>
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/missing-materialx-node.mtlx)

  add_test(NAME lusdchecker_composed
    COMMAND lusdchecker --composed --groups core
            ${PROJECT_SOURCE_DIR}/tests/usda/aousd-defaultprim-reference.usda)

  add_test(NAME lusdchecker_composed_missing_reference
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule core.composition.error -- $<TARGET_FILE:lusdchecker> --composed --groups core
            ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/feat/lusdchecker/missing-reference.usda)

  add_test(NAME lusdchecker_schema_placement
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule geom.primitive.size -- $<TARGET_FILE:lusdchecker> --groups geom,physics
            ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/feat/lusdchecker/invalid-schema-placement.usda)

  add_test(NAME lusdchecker_composed_type_mismatch
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule core.composition.attributeTypeMismatch -- $<TARGET_FILE:lusdchecker> --composed --groups core
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/type-mismatch-root.usda)

  add_test(NAME lusdchecker_package_regressions
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/test-package.py
            $<TARGET_FILE:lusdchecker>)

  add_test(NAME lusdchecker_crate_structure
    COMMAND lusdchecker --groups crate
            ${PROJECT_SOURCE_DIR}/tests/usdc/cone-000.usdc)
  set_tests_properties(lusdchecker_crate_structure PROPERTIES
    PASS_REGULAR_EXPRESSION "Checked rule groups: crate")

  add_test(NAME lusdchecker_require_all_groups
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule checker.coverage.skipped -- $<TARGET_FILE:lusdchecker> --require-all-groups --all
            ${PROJECT_SOURCE_DIR}/tests/usda/cube.usda)

  add_test(NAME lusdchecker_unselected_variant
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule geom.mesh.topology.index -- $<TARGET_FILE:lusdchecker> --groups geom
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/invalid-variant-body.usda)

  add_test(NAME lusdchecker_unknown_api_schema
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule core.apiSchema.unknown -- $<TARGET_FILE:lusdchecker> --strict --groups core
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/unknown-api-schema.usda)

  add_test(NAME lusdchecker_relationship_variability
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule core.relationship.variability -- $<TARGET_FILE:lusdchecker> --strict --groups core
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/varying-relationship.usda)

  # --- ARKit / RealityKit profile -----------------------------------------
  add_test(NAME lusdchecker_arkit_clean
    COMMAND lusdchecker --arkit
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/arkit-clean.usda)
  set_tests_properties(lusdchecker_arkit_clean PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED - no issues found")

  add_test(NAME lusdchecker_arkit_violations
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule arkit.normalMap.scaleBias -- $<TARGET_FILE:lusdchecker> --arkit
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/arkit-violations.usda)

  # PASS_REGULAR_EXPRESSION ignores the exit status, so this asserts the rule
  # ids reported for the same (failing) asset.
  add_test(NAME lusdchecker_arkit_violation_rules
    COMMAND lusdchecker --arkit
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/arkit-violations.usda)
  set_tests_properties(lusdchecker_arkit_violation_rules PROPERTIES
    PASS_REGULAR_EXPRESSION "arkit.normalMap.scaleBias")

  # The ARKit profile is opt-in: --all must not report arkit.* rules. (The
  # asset still draws always-on usdchecker-parity warnings — missing stage
  # metadata, unresolvable textures, shade.normalMap — so assert the absence
  # of arkit.* ids, not a clean pass.)
  add_test(NAME lusdchecker_arkit_opt_in
    COMMAND lusdchecker --all
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/arkit-violations.usda)
  set_tests_properties(lusdchecker_arkit_opt_in PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED"
    FAIL_REGULAR_EXPRESSION "\\[arkit\\.")

  add_test(NAME lusdchecker_arkit_json
    COMMAND lusdchecker --arkit --json
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/arkit-clean.usda)
  set_tests_properties(lusdchecker_arkit_json PROPERTIES
    PASS_REGULAR_EXPRESSION "\"checkedGroups\":\\[.*\"arkit\"\\]")

  add_test(NAME lusdchecker_arkit_package
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule arkit.package.rootLayer -- $<TARGET_FILE:lusdchecker> --arkit
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/arkit-bad-package.usdz)

  add_test(NAME lusdchecker_arkit_package_rules
    COMMAND lusdchecker --arkit
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/arkit-bad-package.usdz)
  set_tests_properties(lusdchecker_arkit_package_rules PROPERTIES
    PASS_REGULAR_EXPRESSION "arkit.package.rootLayer")

  # The same package is only a portability *warning* without --arkit.
  add_test(NAME lusdchecker_arkit_package_opt_in
    COMMAND lusdchecker --groups package
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/arkit-bad-package.usdz)
  set_tests_properties(lusdchecker_arkit_package_opt_in PROPERTIES
    PASS_REGULAR_EXPRESSION "package.entry.extension")

  # --- usdchecker parity rules ----------------------------------------------
  # Each fixture violates exactly one parity rule family; the test asserts the
  # rule id is reported (exit status ignored by PASS_REGULAR_EXPRESSION).
  function(lusdchecker_parity_rule_test name fixture rule_regex)
    add_test(NAME ${name}
      COMMAND lusdchecker ${CMAKE_CURRENT_SOURCE_DIR}/testdata/${fixture})
    set_tests_properties(${name} PROPERTIES
      PASS_REGULAR_EXPRESSION "${rule_regex}")
  endfunction()

  lusdchecker_parity_rule_test(lusdchecker_parity_stage_upaxis
    parity-stage-metadata.usda "geom.stage.upAxis")
  lusdchecker_parity_rule_test(lusdchecker_parity_stage_metersperunit
    parity-stage-metadata.usda "geom.stage.metersPerUnit")
  lusdchecker_parity_rule_test(lusdchecker_parity_defaultprim_missing
    parity-stage-metadata.usda "core.layer.defaultPrim.missing")
  lusdchecker_parity_rule_test(lusdchecker_parity_imageable_in_material
    parity-imageable-in-material.usda "shade.encapsulation.imageableInMaterial")
  lusdchecker_parity_rule_test(lusdchecker_parity_shader_type_mismatch
    parity-shader-type-mismatch.usda "shade.shader.typeMismatch")
  add_test(NAME lusdchecker_materialx_output_type
    COMMAND lusdchecker
            ${PROJECT_SOURCE_DIR}/tests/usda/lusdview-materialx-cold-promotion.usda)
  set_tests_properties(lusdchecker_materialx_output_type PROPERTIES
    PASS_REGULAR_EXPRESSION "shade.materialX.outputType")
  lusdchecker_parity_rule_test(lusdchecker_parity_unknown_shader_id
    parity-unknown-shader-id.usda "shade.shader.id")
  lusdchecker_parity_rule_test(lusdchecker_parity_subset_parent
    parity-geomsubset.usda "geom.subset.parent")
  lusdchecker_parity_rule_test(lusdchecker_parity_subset_familytype
    parity-geomsubset.usda "geom.subset.familyType")
  lusdchecker_parity_rule_test(lusdchecker_parity_subset_bind_family
    parity-geomsubset.usda "shade.subset.materialBindFamily")
  lusdchecker_parity_rule_test(lusdchecker_parity_unresolvable_dep
    parity-unresolvable-dep.usda "core.dependency.unresolvable")
  lusdchecker_parity_rule_test(lusdchecker_parity_skel_binding_rel
    parity-skel-binding.usda "geom.skel.binding.api")

  # shade.normalMap.* is always-on (not just --arkit), matching pxr's
  # NormalMapTextureValidator.
  lusdchecker_parity_rule_test(lusdchecker_parity_normalmap_always_on
    arkit-violations.usda "shade.normalMap.scaleBias")

  # --no-asset-checks gates only the defaultPrim presence rule (pxr
  # --noAssetChecks); stage metadata rules stay on.
  add_test(NAME lusdchecker_parity_no_asset_checks
    COMMAND lusdchecker --no-asset-checks
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/parity-stage-metadata.usda)
  set_tests_properties(lusdchecker_parity_no_asset_checks PROPERTIES
    PASS_REGULAR_EXPRESSION "geom.stage.upAxis"
    FAIL_REGULAR_EXPRESSION "core.layer.defaultPrim.missing")

  # --usdchecker-compat raises mapped rules to pxr severities: the same asset
  # flips from warnings-only PASS to FAIL.
  add_test(NAME lusdchecker_parity_compat_pass_without
    COMMAND lusdchecker
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/parity-stage-metadata.usda)
  add_test(NAME lusdchecker_parity_compat_fails_with
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/assert-check.py --exit 1 --rule geom.stage.upAxis -- $<TARGET_FILE:lusdchecker> --usdchecker-compat
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/parity-stage-metadata.usda)

  # Variant sweep: the defect hides in a NON-selected variant. --composed
  # enumerates all combinations and finds it; --skip-variants must not.
  add_test(NAME lusdchecker_parity_variant_sweep
    COMMAND lusdchecker --composed
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/parity-variant-error.usda)
  set_tests_properties(lusdchecker_parity_variant_sweep PROPERTIES
    PASS_REGULAR_EXPRESSION "shade.shader.typeMismatch")
  add_test(NAME lusdchecker_parity_variant_skip
    COMMAND lusdchecker --composed --skip-variants
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/parity-variant-error.usda)
  set_tests_properties(lusdchecker_parity_variant_skip PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED"
    FAIL_REGULAR_EXPRESSION "shade.shader.typeMismatch")
  add_test(NAME lusdchecker_parity_variant_explicit
    COMMAND lusdchecker --variants quality:bad
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/parity-variant-error.usda)
  set_tests_properties(lusdchecker_parity_variant_explicit PROPERTIES
    PASS_REGULAR_EXPRESSION "shade.shader.typeMismatch")

  add_test(NAME lusdchecker_parity_dump_rules
    COMMAND lusdchecker --dump-rules)
  set_tests_properties(lusdchecker_parity_dump_rules PROPERTIES
    PASS_REGULAR_EXPRESSION "\\[core:core.layer.defaultPrim.missing\\]")

  # --- sparse array edits (VtArrayEdit, usda 1.2 / crate 0.14) --------------
  # Composition EVALUATES edits like pxr's flatten: the fixture's edit
  # resolves to faceVertexIndices = [0, 1, 99], and index 99 is only
  # detectable if the edit was actually applied.
  add_test(NAME lusdchecker_array_edit_resolved
    COMMAND lusdchecker --composed
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/array-edit-resolve-invalid.usda)
  set_tests_properties(lusdchecker_array_edit_resolved PROPERTIES
    PASS_REGULAR_EXPRESSION "geom.mesh.topology.index")
  # Without --composed the layer keeps the authored edit unevaluated.
  add_test(NAME lusdchecker_array_edit_authored
    COMMAND lusdchecker
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/array-edit-resolve-invalid.usda)
  set_tests_properties(lusdchecker_array_edit_authored PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED"
    FAIL_REGULAR_EXPRESSION "geom.mesh.topology.index")
  add_test(NAME lusdchecker_array_edit_resolved_valid
    COMMAND lusdchecker --composed
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/array-edit-resolve-valid.usda)
  set_tests_properties(lusdchecker_array_edit_resolved_valid PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED - no issues found")
  # Crate rep round-trip: the same edit read from a core-written .usdc
  # (pxr-readable), decoded and resolved during composition.
  add_test(NAME lusdchecker_array_edit_usdc
    COMMAND lusdchecker --composed
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/array-edit-resolve-invalid.usdc)
  set_tests_properties(lusdchecker_array_edit_usdc PROPERTIES
    PASS_REGULAR_EXPRESSION "geom.mesh.topology.index")
  # Edits across a reference arc: WriteRef/insert/maxsize over the referenced
  # base, edit-over-edit stacking, from-end negative indices.
  add_test(NAME lusdchecker_array_edit_compose_arc
    COMMAND lusdchecker --composed
            ${PROJECT_SOURCE_DIR}/tests/usda/array-edit-compose-001.usda)
  set_tests_properties(lusdchecker_array_edit_compose_arc PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED")
  # core-parser leniency parity with pxr's usda parser: sparse array edits
  # (preserved as raw text), float->int literal coercion, quoted-string asset
  # paths. Each fixture previously failed to parse (exit 2).
  add_test(NAME lusdchecker_parse_array_edit
    COMMAND lusdchecker --groups core
            ${PROJECT_SOURCE_DIR}/tests/usda/array_edit_basic.usda)
  set_tests_properties(lusdchecker_parse_array_edit PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED")
  add_test(NAME lusdchecker_parse_int_coercion
    COMMAND lusdchecker --groups core
            ${PROJECT_SOURCE_DIR}/tests/usda/int-assign-float-001.usda)
  set_tests_properties(lusdchecker_parse_int_coercion PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED")
  add_test(NAME lusdchecker_parse_quoted_asset
    COMMAND lusdchecker --groups core
            ${PROJECT_SOURCE_DIR}/tests/usda/assetpath-array-001.usda)
  set_tests_properties(lusdchecker_parse_quoted_asset PROPERTIES
    PASS_REGULAR_EXPRESSION "Result: PASSED")

  add_test(NAME lusdchecker_parity_harness
    COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/test-checker-parity.py)

  # Differential parity harness vs pxr usdchecker over the fixture corpus.
  # Self-skips when pxr is not installed.
  add_test(NAME lusdchecker_vs_usdchecker
    COMMAND ${LIGHTUSD_BASH_CMD} ${PROJECT_SOURCE_DIR}/tests/run-lusdchecker-vs-usdchecker.sh)
  set_tests_properties(lusdchecker_vs_usdchecker PROPERTIES
    SKIP_REGULAR_EXPRESSION "^SKIP: reference usdchecker unavailable"
    ENVIRONMENT "LUSDCHECKER_PATH=$<TARGET_FILE:lusdchecker>")
endif()
