ninfer_add_test(ninfer_durable_file_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../io/test_durable_file.cpp"
  LIBRARIES ninfer_durable_io)
target_link_options(ninfer_durable_file_test PRIVATE
  "LINKER:--wrap=write,--wrap=close,--wrap=fsync,--wrap=renameat")

foreach(part IN ITEMS backend read_queue)
  ninfer_add_test(ninfer_io_uring_checkpoint_${part}_test
    SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_io_uring_checkpoint_${part}.cpp"
            "${PROJECT_SOURCE_DIR}/src/runtime/platform/linux/io_uring_checkpoint_backend.cpp"
    LIBRARIES ninfer_checkpoint_io)
  target_compile_definitions(ninfer_io_uring_checkpoint_${part}_test PRIVATE NINFER_IO_URING_TESTING=1)
  set_tests_properties(ninfer_io_uring_checkpoint_${part}_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 5)
endforeach()

add_library(ninfer_durable_test_responses STATIC "${PROJECT_SOURCE_DIR}/src/serve/openai_responses_store.cpp")
ninfer_test_includes(ninfer_durable_test_responses)
target_link_libraries(ninfer_durable_test_responses PRIVATE ninfer::json)

foreach(part IN ITEMS session_checkpoint_store session_checkpoint_export session_checkpoint_service
                      durable_responses automatic_checkpoint_queue checkpoint_policy)
  ninfer_add_test(ninfer_${part}_test
    SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_${part}.cpp"
    LIBRARIES ninfer_checkpoint_store ninfer_durable_test_responses)
  set_tests_properties(ninfer_${part}_test PROPERTIES TIMEOUT 8)
endforeach()
target_link_libraries(ninfer_session_checkpoint_service_test PRIVATE ninfer_resource_manager_test_support)
target_link_options(ninfer_session_checkpoint_service_test PRIVATE "LINKER:--wrap=_Znwm,--wrap=openat,--wrap=renameat2")
target_compile_definitions(ninfer_session_checkpoint_service_test PRIVATE NINFER_TEST_WRAP_OPENAT=1)
target_sources(ninfer_session_checkpoint_service_test PRIVATE
  "${PROJECT_SOURCE_DIR}/src/runtime/platform/linux/io_uring_checkpoint_backend.cpp")
target_compile_definitions(ninfer_session_checkpoint_service_test PRIVATE NINFER_IO_URING_TESTING=1)
foreach(case IN ITEMS reopened_gc_quota reopened_save_quota scratch_marker_sync_fit retained_marker_credit durable_marker_cleanup)
  set(test ninfer_checkpoint_store_${case}_test)
  add_test(NAME ${test} COMMAND ninfer_session_checkpoint_store_test ${case})
  set_tests_properties(${test} PROPERTIES TIMEOUT 8)
  ninfer_bounded_host_test(${test} ninfer_session_checkpoint_store_test)
endforeach()
add_test(NAME ninfer_checkpoint_pressure_reader_queue_retry_test COMMAND ninfer_session_checkpoint_service_test reader_queue_retry)
set_tests_properties(ninfer_checkpoint_pressure_reader_queue_retry_test PROPERTIES TIMEOUT 8)
ninfer_bounded_host_test(ninfer_checkpoint_pressure_reader_queue_retry_test ninfer_session_checkpoint_service_test)
foreach(case IN ITEMS pinned_quota explicit_coverage full_pin_blocked disabled abandoned
                      stop shutdown_report_durability busy_promotion full_volume_own_return full_volume_mixed_progress
                      model_saved model_quota model_capacity model_busy model_io
                      model_withdrawn_io model_withdrawn_capacity model_mixed_closure
                      model_retired_receipts model_delayed_turn model_receipt_failure
                      same_tag_import delivery_recovery http_only_advance terminal_revision
                      capacity_feedback settled_slot slot_revision proof_revision unwitnessed_proof_only
                      gc_refusal invalidate_full restore_confirmation explicit_handoff mixed_pinned_refusal orphan_retry partial_unlink
                      descriptor_pressure descriptor_mixed pre_pointer_scratch exact_tag_descriptor
                      reopened_scratch reopened_partial_scratch)
  set(test ninfer_checkpoint_pressure_${case}_test)
  add_test(NAME ${test} COMMAND ninfer_session_checkpoint_service_test ${case})
  set_tests_properties(${test} PROPERTIES TIMEOUT 8)
  ninfer_bounded_host_test(${test} ninfer_session_checkpoint_service_test)
endforeach()
ninfer_bounded_host_test(ninfer_automatic_checkpoint_queue_test ninfer_automatic_checkpoint_queue_test)
add_test(NAME ninfer_checkpoint_mutation_surface_test COMMAND ${Python3_EXECUTABLE} -B
  "${CMAKE_CURRENT_LIST_DIR}/../test_checkpoint_mutation_surface.py" $<TARGET_FILE:ninfer_session_checkpoint_service_test>)
set_tests_properties(ninfer_checkpoint_mutation_surface_test PROPERTIES TIMEOUT 30 ENVIRONMENT "TMPDIR=/dev/shm")
ninfer_bounded_host_test(ninfer_checkpoint_mutation_surface_test ninfer_session_checkpoint_service_test)
foreach(mode IN ITEMS multi_prefix multi_stress mutation_orders)
  set(test ninfer_checkpoint_explore_${mode}_test)
  add_test(NAME ${test} COMMAND ninfer_session_checkpoint_service_test ${mode})
  set_tests_properties(${test} PROPERTIES TIMEOUT 30 ENVIRONMENT "TMPDIR=/dev/shm")
  ninfer_bounded_host_test(${test} ninfer_session_checkpoint_service_test)
endforeach()
foreach(outcome RANGE 0 8)
  foreach(disk IN ITEMS empty covered)
    set(test ninfer_checkpoint_explore_${outcome}_${disk}_test)
    add_test(NAME ${test} COMMAND ninfer_session_checkpoint_service_test explore ${outcome} ${disk})
    # The state exploration tests generations/guards, not crash durability.
    set_tests_properties(${test} PROPERTIES TIMEOUT 30 ENVIRONMENT "TMPDIR=/dev/shm")
    ninfer_bounded_host_test(${test} ninfer_session_checkpoint_service_test)
  endforeach()
endforeach()
foreach(part IN ITEMS session_checkpoint_store session_checkpoint_service)
  ninfer_bounded_host_test(ninfer_${part}_test ninfer_${part}_test)
  target_link_options(ninfer_${part}_test PRIVATE
    "LINKER:--wrap=write,--wrap=close,--wrap=fsync,--wrap=renameat")
endforeach()
add_test(NAME ninfer_durable_contracts_test COMMAND ${Python3_EXECUTABLE} -B
  "${CMAKE_CURRENT_LIST_DIR}/../test_durable_contracts.py" $<TARGET_FILE:ninfer_session_checkpoint_export_test>)
