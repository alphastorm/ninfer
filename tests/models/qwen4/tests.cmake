add_executable(ninfer_ple_disk_table_test "${CMAKE_CURRENT_LIST_DIR}/ple/disk/test_table.cpp")
ninfer_test_includes(ninfer_ple_disk_table_test)
target_link_libraries(ninfer_ple_disk_table_test PRIVATE ninfer_model_loading)
add_test(NAME ninfer_ple_disk_table_test
  COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/ple/disk/test_table.py"
    $<TARGET_FILE:ninfer_ple_disk_table_test>)
set_tests_properties(ninfer_ple_disk_table_test PROPERTIES TIMEOUT 30)

add_executable(ninfer_ple_disk_prepare_test "${CMAKE_CURRENT_LIST_DIR}/ple/disk/test_prepare.cpp")
ninfer_test_includes(ninfer_ple_disk_prepare_test)
target_link_libraries(ninfer_ple_disk_prepare_test PRIVATE ninfer_model_execution)
ninfer_test_interpose(ninfer_ple_disk_prepare_test cudaEventRecord
  _ZN6ninfer24decode_nf4_row_validatedESt4spanIKSt4byteLm18446744073709551615EERKNS_10Nf4Bf16LutES0_ItLm18446744073709551615EE)
foreach(mode IN ITEMS host gpu resident)
  add_test(NAME ninfer_ple_disk_prepare_${mode}_test
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/ple/disk/test_prepare.py"
      $<TARGET_FILE:ninfer_ple_disk_prepare_test> --${mode})
  set_tests_properties(ninfer_ple_disk_prepare_${mode}_test PROPERTIES TIMEOUT 30)
endforeach()
set_tests_properties(ninfer_ple_disk_prepare_gpu_test PROPERTIES SKIP_RETURN_CODE 77)
set_tests_properties(ninfer_ple_disk_prepare_host_test ninfer_ple_disk_prepare_resident_test
  PROPERTIES ENVIRONMENT "CUDA_VISIBLE_DEVICES=")

ninfer_add_test(ninfer_ple_upload_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/ple/test_upload.cpp"
  LIBRARIES ninfer_model_execution)
set_tests_properties(ninfer_ple_upload_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
ninfer_add_test(ninfer_qwen4_loading_real_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_loading_real.cpp"
  LIBRARIES ninfer_model_execution)
set_tests_properties(ninfer_qwen4_loading_real_test PROPERTIES
  SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real")
ninfer_add_test(ninfer_qwen4_loading_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_loading.cpp"
  LIBRARIES ninfer_model_loading)
ninfer_add_test(ninfer_qwen4_state_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_state.cpp"
  LIBRARIES ninfer_model_execution)
set_tests_properties(ninfer_qwen4_state_test PROPERTIES SKIP_RETURN_CODE 77 LABELS "gpu")
add_test(NAME ninfer_qwen4_state_layout_test COMMAND ninfer_qwen4_state_test --host)
set_tests_properties(ninfer_qwen4_state_layout_test PROPERTIES ENVIRONMENT "CUDA_VISIBLE_DEVICES=")

ninfer_add_test(ninfer_qwen4_durable_metadata_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_durable_metadata.cpp"
  LIBRARIES ninfer_model_execution)
ninfer_add_test(ninfer_qwen4_durable_host_copy_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_durable_host_copy.cpp"
  LIBRARIES ninfer_model_control)
ninfer_add_test(ninfer_qwen4_durable_transfer_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_durable_transfer.cpp"
  LIBRARIES ninfer_model_execution)
ninfer_test_interpose(ninfer_qwen4_durable_transfer_test cudaGetDeviceCount cudaSetDevice
  cudaGetDevice cudaSetDeviceFlags cudaGetDeviceProperties_v2 cudaStreamCreateWithFlags
  cudaStreamIsCapturing cudaStreamGetDevice cudaStreamDestroy cudaMalloc cudaMallocHost
  cudaFree cudaFreeHost cudaMemcpyAsync cudaStreamSynchronize)
set_tests_properties(ninfer_qwen4_durable_metadata_test ninfer_qwen4_durable_host_copy_test ninfer_qwen4_durable_transfer_test
  PROPERTIES ENVIRONMENT "CUDA_VISIBLE_DEVICES=" TIMEOUT 30)

add_executable(ninfer_qwen4_durable_restart "${CMAKE_CURRENT_LIST_DIR}/test_durable_restart.cpp")
ninfer_test_includes(ninfer_qwen4_durable_restart)
target_link_libraries(ninfer_qwen4_durable_restart PRIVATE ninfer_model_execution ninfer_core)
foreach(backend IN ITEMS none mtp dflash2)
  add_test(NAME ninfer_qwen4_durable_restart_${backend}
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/run_durable_restart.py"
      $<TARGET_FILE:ninfer_qwen4_durable_restart> ${backend})
  set_tests_properties(ninfer_qwen4_durable_restart_${backend} PROPERTIES
    SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real")
endforeach()

add_executable(ninfer_qwen4_packed_prefill_test "${CMAKE_CURRENT_LIST_DIR}/test_packed_prefill.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/test_durable_admission.cpp")
ninfer_test_includes(ninfer_qwen4_packed_prefill_test)
target_link_libraries(ninfer_qwen4_packed_prefill_test PRIVATE ninfer_checkpoint_store ninfer_durable_test_responses)
target_sources(ninfer_qwen4_packed_prefill_test PRIVATE
  "${PROJECT_SOURCE_DIR}/src/runtime/platform/linux/io_uring_checkpoint_backend.cpp")
target_compile_definitions(ninfer_qwen4_packed_prefill_test PRIVATE NINFER_IO_URING_TESTING=1)
target_compile_definitions(ninfer_qwen4_packed_prefill_test PRIVATE NINFER_TEST_WRAP_OPENAT=1)
target_link_options(ninfer_qwen4_packed_prefill_test PRIVATE "LINKER:--wrap=write,--wrap=close,--wrap=fsync,--wrap=renameat,--wrap=openat,--wrap=renameat2")
if(NINFER_ENABLE_DISTRIBUTED)
  target_compile_definitions(ninfer_qwen4_packed_prefill_test PRIVATE NINFER_ENABLE_DISTRIBUTED=1)
  target_link_libraries(ninfer_qwen4_packed_prefill_test PRIVATE ninfer_model_execution ninfer_sha256 ninfer::json)
else()
  include("${CMAKE_CURRENT_LIST_DIR}/durable_host.cmake")
endif()
add_test(NAME ninfer_qwen4_packed_prefill_test
  COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/test_packed_prefill.py"
    $<TARGET_FILE:ninfer_qwen4_packed_prefill_test>)
set_tests_properties(ninfer_qwen4_packed_prefill_test PROPERTIES ENVIRONMENT "CUDA_VISIBLE_DEVICES=" TIMEOUT 30)
ninfer_bounded_host_test(ninfer_qwen4_packed_prefill_test ninfer_qwen4_packed_prefill_test)
foreach(case IN ITEMS capture draft-capture draft-terminal calibration-prefill calibration-decode)
  set(test ninfer_qwen4_numerical_${case}_test)
  add_test(NAME ${test} COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/test_packed_prefill.py"
    $<TARGET_FILE:ninfer_qwen4_packed_prefill_test> ${case})
  set_tests_properties(${test} PROPERTIES ENVIRONMENT "CUDA_VISIBLE_DEVICES=" TIMEOUT 30)
  ninfer_bounded_host_test(${test} ninfer_qwen4_packed_prefill_test)
endforeach()
add_test(NAME ninfer_qwen4_pin_fallback_test
  COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/test_packed_prefill.py"
    $<TARGET_FILE:ninfer_qwen4_packed_prefill_test> pin-fallback)
set_tests_properties(ninfer_qwen4_pin_fallback_test PROPERTIES ENVIRONMENT "CUDA_VISIBLE_DEVICES=" TIMEOUT 30)
ninfer_bounded_host_test(ninfer_qwen4_pin_fallback_test ninfer_qwen4_packed_prefill_test)
foreach(case IN ITEMS shared_tail_permit export_copy_progress export_copy_prefill export_copy_shared_release
                      export_copy_folded_release export_copy_cancelled export_compaction import_compaction import_cancel address_pin codec_cancel cancel_capture_retry
                      leased_root leased_growth release_then_compact superseded_writer_forks import_nonfinite_draft
                      dormant_cold_capture dormant_growth response_settlement settlement_expiry replacement_stored replacement_failed
                      native_settlement_geometries shared_tail_settlement settled_source_takeover
                      settled_pressure_refusal settled_takeover_younger_waiter settled_mixed_exact_proof
                      unrelated_settlement_alternative terminal_scan_beyond_capacity live_revocation_before_pending
                      admission_wake_geometries resident_pause_before_permission untagged_resident_replay unused_grant service_handoff
                      service_slot_reopens service_status_reopens service_invalidated_full service_restore_reopens
                      service_explicit_settles service_mixed_pending service_transient_pending service_transient_pending_denial
                      exhausted_read_settlement exhausted_scan_beyond_capacity service_wrong_tag_pending
                      spent_ready_handoff spent_publication_handoff spent_frozen_handoff
                      spent_queued_initial spent_queued_guard spent_queued_mixed)
  set(test ninfer_qwen4_durable_${case}_test)
  add_test(NAME ${test} COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/test_packed_prefill.py"
    $<TARGET_FILE:ninfer_qwen4_packed_prefill_test> ${case})
  set_tests_properties(${test} PROPERTIES ENVIRONMENT "CUDA_VISIBLE_DEVICES=" TIMEOUT 30)
  ninfer_bounded_host_test(${test} ninfer_qwen4_packed_prefill_test)
endforeach()

ninfer_add_test(ninfer_qwen4_reclaim_real_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_reclaim_real.cpp"
  LIBRARIES ninfer_model_execution ninfer_model_loading ninfer_core)
set_tests_properties(ninfer_qwen4_reclaim_real_test PROPERTIES
  SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real")

ninfer_add_test(ninfer_qwen4_score_state_real_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_score_state_real.cpp"
  LIBRARIES ninfer_model_execution)
set_tests_properties(ninfer_qwen4_score_state_real_test PROPERTIES
  SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real")

ninfer_add_test(ninfer_qwen4_dynamic_speculation_real_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_dynamic_speculation_real.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/dynamic_speculation/rounds.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/dynamic_speculation/history.cpp"
  LIBRARIES ninfer_engine ninfer_product_config ninfer_model_execution)
if(NINFER_ENABLE_DISTRIBUTED)
  target_compile_definitions(ninfer_qwen4_dynamic_speculation_real_test PRIVATE NINFER_ENABLE_DISTRIBUTED=1)
endif()
set_tests_properties(ninfer_qwen4_dynamic_speculation_real_test PROPERTIES
  SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real")

add_executable(ninfer_qwen4_exp_loading_test "${CMAKE_CURRENT_LIST_DIR}/test_family_loading.cpp")
ninfer_test_includes(ninfer_qwen4_exp_loading_test)
target_link_libraries(ninfer_qwen4_exp_loading_test PRIVATE ninfer_model_execution)
set(qwen4_family_tests exp exp-state)
if(NINFER_TARGET STREQUAL "rtx5090")
  list(APPEND qwen4_family_tests dense dense-gpu)
endif()
foreach(family IN ITEMS ${qwen4_family_tests})
  if(family STREQUAL "exp")
    set(family_test ninfer_qwen4_exp_loading_test)
  elseif(family STREQUAL "exp-state")
    set(family_test ninfer_qwen4_exp_state_test)
  else()
    set(family_test ninfer_${family}_qwen4_loading_test)
  endif()
  add_test(NAME ${family_test}
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/test_family_loading.py"
      $<TARGET_FILE:ninfer_qwen4_exp_loading_test> ${family})
endforeach()
set_tests_properties(ninfer_qwen4_exp_state_test PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu")
if(NINFER_TARGET STREQUAL "rtx5090")
  set_tests_properties(ninfer_dense-gpu_qwen4_loading_test PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu")
endif()

add_executable(ninfer_qwen4_graph_decision_real_test "${CMAKE_CURRENT_LIST_DIR}/test_graph_decision_real.cpp")
target_link_libraries(ninfer_qwen4_graph_decision_real_test PRIVATE ninfer_engine)
foreach(mode IN ITEMS ordinary mtp)
  add_test(NAME ninfer_qwen4_graph_decision_${mode}_real_test COMMAND ninfer_qwen4_graph_decision_real_test ${mode})
  set_tests_properties(ninfer_qwen4_graph_decision_${mode}_real_test PROPERTIES
    SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real")
endforeach()

ninfer_add_test(ninfer_qwen4_dflash2_real_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_dflash2_real.cpp"
  LIBRARIES ninfer_engine)
set_tests_properties(ninfer_qwen4_dflash2_real_test PROPERTIES
  SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real")

foreach(mode IN ITEMS none pinned)
  add_test(NAME ninfer_qwen4_greedy_replay_${mode}_test
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/test_greedy_replay.py"
      $<TARGET_FILE:ninfer_qwen4_dflash2_real_test> replay-${mode})
  set_tests_properties(ninfer_qwen4_greedy_replay_${mode}_test PROPERTIES
    SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real")
endforeach()
