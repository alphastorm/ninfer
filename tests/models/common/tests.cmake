ninfer_add_test(ninfer_batch_execution_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_batch.cpp"
  LIBRARIES ninfer_model_control)

ninfer_add_test(ninfer_sequence_parallel_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_sequence_parallel.cpp"
  LIBRARIES ninfer_model_execution)

ninfer_add_test(ninfer_qwen_frontend_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/qwen/test_frontend.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/qwen/test_qwen4_frontend.cpp"
  NEEDS_SOURCE_DIR
  LIBRARIES ninfer_model_control ninfer_core ninfer::json)

ninfer_add_test(ninfer_qwen_tool_constraints_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/qwen/test_tool_constraints.cpp"
  LIBRARIES ninfer_model_control ninfer_grammar ninfer::json)

add_test(NAME ninfer_qwen_tool_schema_oracle_test
  COMMAND ${CMAKE_COMMAND} -E env
    "NINFER_TOOL_PROBE=$<TARGET_FILE:ninfer_qwen_tool_constraints_test>"
    ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/qwen/test_tool_schema.py")

ninfer_add_test(ninfer_qwen_visual_scatter_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/qwen/test_visual_scatter.cpp"
  LIBRARIES ninfer_model_execution ninfer_core)

ninfer_add_test(ninfer_context_store_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/context/test_store.cpp"
  LIBRARIES ninfer_model_execution ninfer_core)

ninfer_add_test(ninfer_kv_cache_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/context/test_kv_cache.cpp"
  LIBRARIES ninfer_model_execution ninfer_core)

ninfer_add_test(ninfer_kv_history_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/context/test_kv_history.cpp"
  LIBRARIES ninfer_model_execution ninfer_core)

ninfer_add_test(ninfer_recovery_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/context/test_recovery.cpp"
  LIBRARIES ninfer_model_control)

ninfer_add_test(ninfer_prefix_store_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/context/test_prefix.cpp"
  LIBRARIES ninfer_model_control)

ninfer_add_test(ninfer_durable_codec_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/context/test_durable_codec.cpp"
  LIBRARIES ninfer_model_control ninfer_core ninfer::json)

ninfer_add_test(ninfer_context_conversion_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/context/test_conversion.cpp"
  LIBRARIES ninfer_model_control)

ninfer_add_test(ninfer_tool_call_parser_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/qwen/test_tool_call_parser.cpp"
  LIBRARIES ninfer_model_control ninfer::json)

set_tests_properties(ninfer_context_store_test ninfer_kv_history_test ninfer_kv_cache_test
  ninfer_qwen_visual_scatter_test
  PROPERTIES SKIP_RETURN_CODE 77 LABELS "gpu")

ninfer_add_test(ninfer_vision_window_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_vision_window.cpp"
  LIBRARIES ninfer_model_control)

ninfer_add_test(ninfer_token_input_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_token_input.cpp"
  LIBRARIES ninfer_model_control)

ninfer_add_test(ninfer_speculative_round_plan_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_speculative_round_plan.cpp"
  LIBRARIES ninfer_model_control)
ninfer_add_test(ninfer_speculative_controller_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_speculative_controller.cpp" LIBRARIES ninfer::json)
# Same source and SONAME; only the effective compilation of these CPU-only DSOs differs.
foreach(opt IN ITEMS 0 2)
  add_library(ninfer_price_cpu_O${opt} SHARED "${PROJECT_SOURCE_DIR}/src/core/dtype.cpp")
  ninfer_internal_includes(ninfer_price_cpu_O${opt})
  target_compile_options(ninfer_price_cpu_O${opt} PRIVATE -O${opt})
  set_target_properties(ninfer_price_cpu_O${opt} PROPERTIES OUTPUT_NAME ninfer_price_cpu
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/price-image-O${opt}")
  add_dependencies(ninfer_speculative_controller_test ninfer_price_cpu_O${opt})
  target_compile_definitions(ninfer_speculative_controller_test PRIVATE
    PRICE_CPU_O${opt}="$<TARGET_FILE:ninfer_price_cpu_O${opt}>")
endforeach()
ninfer_add_test(ninfer_price_profile_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_price_profile.cpp"
          "${PROJECT_SOURCE_DIR}/src/distributed/wire.cpp"
          "${PROJECT_SOURCE_DIR}/src/models/common/batch.cpp"
          "${PROJECT_SOURCE_DIR}/src/models/common/speculative/round_plan.cpp"
  LIBRARIES ninfer_sha256 ninfer::json CUDA::cudart)
ninfer_add_test(ninfer_price_files_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_price_files.cpp" LIBRARIES ninfer_sha256)
target_link_options(ninfer_price_files_test PRIVATE "LINKER:--wrap=fstat" "LINKER:--wrap=ioctl" "LINKER:--wrap=fopen")
if(NINFER_ENABLE_DISTRIBUTED)
  target_link_libraries(ninfer_speculative_controller_test PRIVATE ninfer_model_control)
else()
  # Reuse the device-free build of the same controller and cost model.
  target_link_libraries(ninfer_speculative_controller_test PRIVATE ninfer_qwen4_checkpoint_host)
  target_link_options(ninfer_speculative_controller_test PRIVATE "LINKER:--gc-sections")
  ninfer_bounded_host_test(ninfer_speculative_controller_test ninfer_speculative_controller_test)
endif()
ninfer_add_test(ninfer_optional_context_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/context/test_optional.cpp"
  LIBRARIES ninfer_model_control)

ninfer_add_test(ninfer_decode_graph_suite_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/test_decode_graph_suite.cu"
  LIBRARIES ninfer_model_execution ninfer_core)
set_tests_properties(ninfer_decode_graph_suite_test PROPERTIES SKIP_RETURN_CODE 77 LABELS "gpu")
