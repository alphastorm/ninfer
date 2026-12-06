ninfer_add_test(ninfer_media_decode_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_media_decode.cpp"
  LIBRARIES ninfer_media_decode)

ninfer_add_test(ninfer_prompt_input_test BOUNDED_HOST
  NEEDS_SOURCE_DIR
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_prompt_input.cpp"
  LIBRARIES ninfer_product_prompt_input)

ninfer_add_test(ninfer_pretty_logging_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_pretty_logging.cpp"
  LIBRARIES ninfer_product_logging)

ninfer_add_test(ninfer_perplexity_evaluation_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_perplexity_evaluation.cpp"
          ${PROJECT_SOURCE_DIR}/apps/perplexity/evaluation.cpp
          ${PROJECT_SOURCE_DIR}/apps/perplexity/options.cpp
          ${PROJECT_SOURCE_DIR}/apps/perplexity/report.cpp
  LIBRARIES ninfer_core ninfer_product_config ninfer::json)

target_include_directories(ninfer_perplexity_evaluation_test PRIVATE
  ${PROJECT_SOURCE_DIR}/apps/perplexity)

ninfer_add_test(ninfer_cli_options_test BOUNDED_HOST
  NEEDS_SOURCE_DIR
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_cli_options.cpp"
  LIBRARIES ninfer_product_config)

ninfer_add_test(ninfer_openai_schema_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_openai_schema.cpp"
  LIBRARIES ninfer_serve)

ninfer_add_test(ninfer_openai_responses_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_openai_responses.cpp"
  LIBRARIES ninfer_serve)

ninfer_add_test(ninfer_openai_responses_store_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_openai_responses_store.cpp"
  LIBRARIES ninfer_serve)

ninfer_add_test(ninfer_anthropic_schema_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_anthropic_schema.cpp"
  LIBRARIES ninfer_serve)

ninfer_add_test(ninfer_serve_options_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_serve_options.cpp"
  LIBRARIES ninfer_serve)

ninfer_add_test(ninfer_request_log_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_request_log.cpp"
  LIBRARIES ninfer_serve)

ninfer_add_test(ninfer_speculative_status_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_speculative_status.cpp"
          "${PROJECT_SOURCE_DIR}/src/serve/request_log.cpp"
  LIBRARIES ninfer_product_config ninfer_runtime_support)

ninfer_add_test(ninfer_metrics_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_metrics.cpp"
  LIBRARIES ninfer_serve)

ninfer_add_test(ninfer_http_error_handler_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_http_error_handler.cpp"
  LIBRARIES ninfer_serve)

ninfer_add_test(ninfer_http_transport_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_http_transport.cpp"
  LIBRARIES ninfer_serve)

foreach(harness IN ITEMS agent_protocol engine_cache_gate serve_restore_runner upstream_issue_repro)
  add_test(NAME ninfer_${harness}_test
    COMMAND ${Python3_EXECUTABLE} -B -m unittest discover
      -s "${PROJECT_SOURCE_DIR}/tests" -p "test_${harness}.py"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
  set_tests_properties(ninfer_${harness}_test PROPERTIES LABELS "host" TIMEOUT 10)
endforeach()

if(TARGET ninfer-serve)
  add_test(NAME ninfer_serve_restore_real_test
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/../test_serve_restore_real.py"
      --server $<TARGET_FILE:ninfer-serve> --config "${PROJECT_SOURCE_DIR}/examples/configs/rtx5090-qwen4-35b-a3b.toml")
  set_tests_properties(ninfer_serve_restore_real_test PROPERTIES
    SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real" TIMEOUT 1100)
  add_test(NAME ninfer_serve_shutdown_real_test
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_LIST_DIR}/../test_serve_shutdown_real.py"
      $<TARGET_FILE:ninfer-serve>)
  set_tests_properties(ninfer_serve_shutdown_real_test PROPERTIES
    SKIP_RETURN_CODE 77 RUN_SERIAL TRUE LABELS "gpu;real" TIMEOUT 150)
endif()

ninfer_add_test(ninfer_tool_streaming_test
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_tool_streaming.cpp"
  LIBRARIES ninfer_serve ninfer_model_execution ninfer::json)

include("${CMAKE_CURRENT_LIST_DIR}/DurableCheckpointTests.cmake")

# Use the real HTTP, Responses and durable-store adapters without pulling GPU
# operators into the host lane. Discard unrelated HTTP/Engine entry points.
set(checkpoint_http_sources serving_checkpoints.cpp http_server.cpp client_identity.cpp
  http_transport.cpp openai_common.cpp request_validation.cpp opaque_id.cpp
  anthropic_messages_response.cpp openai_responses_state.cpp)
list(TRANSFORM checkpoint_http_sources PREPEND "${PROJECT_SOURCE_DIR}/src/serve/")
ninfer_add_test(ninfer_serving_checkpoints_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_serving_checkpoints.cpp" ${checkpoint_http_sources}
  LIBRARIES ninfer_checkpoint_store ninfer_durable_test_responses ninfer_product_config
            ninfer_grammar ninfer::httplib)
target_compile_options(ninfer_serving_checkpoints_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(ninfer_serving_checkpoints_test PRIVATE "LINKER:--gc-sections")
foreach(case IN ITEMS tags order latest eviction restore delete routes receipts stop neutral)
  set(test ninfer_serving_checkpoint_${case}_test)
  add_test(NAME ${test} COMMAND ninfer_serving_checkpoints_test ${case})
  set_tests_properties(${test} PROPERTIES TIMEOUT 10)
  ninfer_bounded_host_test(${test} ninfer_serving_checkpoints_test)
endforeach()
