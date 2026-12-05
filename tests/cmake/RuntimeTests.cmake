ninfer_add_test(ninfer_scheduler_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_scheduler.cpp"
  LIBRARIES ninfer_runtime_support)

ninfer_add_test(ninfer_idle_warm_window_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_idle_warm_window.cpp"
  LIBRARIES ninfer_runtime_support)

ninfer_add_test(ninfer_context_cost_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_context_cost.cpp"
  LIBRARIES ninfer_runtime_support ninfer::json)

ninfer_add_test(ninfer_placement_policy_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_placement_policy.cpp"
  LIBRARIES ninfer_runtime_support)

add_library(ninfer_resource_manager_test_support STATIC
  "${PROJECT_SOURCE_DIR}/src/models/common/context/prefix.cpp"
  "${PROJECT_SOURCE_DIR}/src/models/common/context/request_ledger.cpp")
ninfer_test_includes(ninfer_resource_manager_test_support)
target_link_libraries(ninfer_resource_manager_test_support PUBLIC ninfer_runtime_support)

ninfer_add_test(ninfer_resource_manager_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_resource_manager.cpp"
  LIBRARIES ninfer_resource_manager_test_support)

ninfer_add_test(ninfer_durable_engine_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_durable_engine.cpp"
  LIBRARIES ninfer_resource_manager_test_support)
foreach(case IN ITEMS stopped_boundary_refuses_commit busy_borrow_yields_to_compute
                      cancelled_pressure_releases_generation publication_deadline_releases_credit
                      bounded_pressure_loss rejected_proof_releases_quota_before_retry
                      shared_device_page_after_host_victim demand_sized_second_demotion settlement_geometries)
  set(test ninfer_durable_${case}_test)
  add_test(NAME ${test} COMMAND ninfer_durable_engine_test ${case})
  set_tests_properties(${test} PROPERTIES TIMEOUT 15)
  ninfer_bounded_host_test(${test} ninfer_durable_engine_test)
endforeach()

foreach(gate IN ITEMS contention pressure)
  add_executable(ninfer_durable_${gate}_real
    "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_durable_${gate}_real.cpp")
  ninfer_test_includes(ninfer_durable_${gate}_real)
  target_link_libraries(ninfer_durable_${gate}_real PRIVATE ninfer_engine ninfer_sha256 ninfer::json)
endforeach()
add_test(NAME ninfer_durable_contention_real_test
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_durable_contention.py"
          "$<TARGET_FILE:ninfer_durable_contention_real>")
set_tests_properties(ninfer_durable_contention_real_test PROPERTIES
  SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real")

ninfer_add_test(ninfer_context_capacity_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_context_capacity.cpp"
  LIBRARIES ninfer_runtime_support)
if(NINFER_ENABLE_DISTRIBUTED)
  target_compile_definitions(ninfer_context_capacity_test PRIVATE NINFER_ENABLE_DISTRIBUTED=1)
  target_link_libraries(ninfer_context_capacity_test PRIVATE ninfer_runtime_distributed)
endif()

ninfer_add_test(ninfer_sampling_defaults_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../runtime/test_sampling_defaults.cpp"
  LIBRARIES ninfer_engine ninfer_core)

ninfer_add_test(ninfer_grammar_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_grammar.cpp"
  LIBRARIES ninfer_grammar)

ninfer_add_test(ninfer_regex_choice_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../text/test_regex_choice.cpp"
  LIBRARIES ninfer_grammar ninfer::json)

add_test(NAME ninfer_regex_choice_oracle_test
  COMMAND ${CMAKE_COMMAND} -E env
    "NINFER_REGEX_PROBE=$<TARGET_FILE:ninfer_regex_choice_test>"
    ${Python3_EXECUTABLE} -B ${PROJECT_SOURCE_DIR}/tests/text/test_regex_choice.py)

ninfer_add_test(ninfer_json_schema_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../text/test_json_schema.cpp"
  LIBRARIES ninfer_grammar ninfer::json)

add_test(NAME ninfer_json_schema_oracle_test
  COMMAND ${CMAKE_COMMAND} -E env
    "NINFER_SCHEMA_PROBE=$<TARGET_FILE:ninfer_json_schema_test>"
    ${Python3_EXECUTABLE} -B ${PROJECT_SOURCE_DIR}/tests/text/test_json_schema.py)
